// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import FSKit
import os

let nbLog = Logger(subsystem: Bundle.main.bundleIdentifier ?? "NoTFSBarrierFS", category: "fs")

/// Every nb_probe / nb_mount / nb_unmount runs here (the header requires them to be globally serialized).
let nbGlobalQueue = DispatchQueue(label: "ntfsbridge.engine.global")

func posixError(_ code: Int32) -> Error { fs_errorForPOSIXError(code) }

/// Positive errno carried by `error` if it is a POSIX error, otherwise EIO.
func errnoValue(_ error: Error) -> Int32 {
    let e = error as NSError
    if e.domain == NSPOSIXErrorDomain, e.code > 0, e.code <= Int(Int32.max) { return Int32(e.code) }
    return EIO
}

/// Implements the engine's `nb_device` over an FSBlockDeviceResource.
///
/// Lifetime: `makeDevice()` hands the engine a +1 retained pointer to this object as `ctx`.
/// The caller MUST balance it with `releaseContext()` after nb_unmount returned (or after a
/// failed nb_mount / finished nb_probe). The engine copies the nb_device struct, so the struct
/// itself need not outlive the call, but `ctx` must outlive the nb_volume.
final class BlockDeviceAdapter: @unchecked Sendable {
    let resource: FSBlockDeviceResource
    let sectorSize: UInt32
    let sizeBytes: UInt64
    let writable: Bool
    private var retained: Unmanaged<BlockDeviceAdapter>?

    init(resource: FSBlockDeviceResource, writable: Bool) throws {
        // FSKit's header (FSResource.h) asks for I/O addressed in physical sectors
        // (`physicalBlockSize`), so the engine's sector size is the physical one whenever that is
        // safe: a power of two >= the logical block size AND the device size is an exact multiple of
        // it. Otherwise (e.g. an odd-sized partition on a 512e disk) fall back to the logical
        // `blockSize`: the engine never touches bytes beyond a whole number of sectors, so rounding
        // the size down to 4K sectors would cut off the partition's last sector, where NTFS keeps its
        // backup boot sector, while the logical block size still mounts and keeps it.
        let logical = resource.blockSize
        let (size, overflow) = logical.multipliedReportingOverflow(by: resource.blockCount)
        guard !overflow, size > 0, size <= UInt64(Int64.max),
              logical >= 512, logical <= UInt64(UInt32.max), logical & (logical - 1) == 0,
              size % logical == 0 else {
            throw posixError(EINVAL)
        }
        let phys = resource.physicalBlockSize
        let sector: UInt64 = (phys >= logical && phys <= UInt64(1 << 20) && phys & (phys - 1) == 0 && size % phys == 0)
            ? phys : logical
        self.resource = resource
        self.sectorSize = UInt32(sector)
        self.sizeBytes = size
        self.writable = writable && resource.isWritable
    }

    func makeDevice() -> nb_device {
        let u = Unmanaged.passRetained(self)
        retained = u
        return nb_device(ctx: u.toOpaque(), pread: Self.preadCB, pwrite: Self.pwriteCB, sync: Self.syncCB,
                         size_bytes: sizeBytes, sector_size: sectorSize, writable: writable)
    }

    func releaseContext() {
        retained?.release()
        retained = nil
    }

    private func checkRange(_ offset: UInt64, _ len: Int) -> Int32 {
        let s = UInt64(sectorSize)
        guard len > 0, offset % s == 0, UInt64(len) % s == 0,
              offset <= sizeBytes, UInt64(len) <= sizeBytes - offset else { return EINVAL }
        return 0
    }

    fileprivate func read(_ buf: UnsafeMutableRawPointer, _ offset: UInt64, _ len: Int) -> Int32 {
        let bad = checkRange(offset, len)
        if bad != 0 { return bad }
        var done = 0
        while done < len {
            do {
                let n = try resource.read(into: UnsafeMutableRawBufferPointer(start: buf + done, count: len - done),
                                          startingAt: off_t(offset) + off_t(done), length: len - done)
                if n <= 0 || n > len - done { return EIO }   // zero-length transfer would loop forever
                done += n
            } catch {
                return errnoValue(error)
            }
        }
        return 0
    }

    fileprivate func write(_ buf: UnsafeRawPointer, _ offset: UInt64, _ len: Int) -> Int32 {
        if !writable { return EROFS }
        let bad = checkRange(offset, len)
        if bad != 0 { return bad }
        var done = 0
        while done < len {
            do {
                let n = try resource.write(from: UnsafeRawBufferPointer(start: buf + done, count: len - done),
                                           startingAt: off_t(offset) + off_t(done), length: len - done)
                if n <= 0 || n > len - done { return EIO }
                done += n
            } catch {
                return errnoValue(error)
            }
        }
        return 0
    }

    private static let preadCB: @convention(c) (UnsafeMutableRawPointer?, UnsafeMutableRawPointer?, UInt64, Int) -> Int32 = { ctx, buf, off, len in
        guard let ctx, let buf else { return EINVAL }
        return Unmanaged<BlockDeviceAdapter>.fromOpaque(ctx).takeUnretainedValue().read(buf, off, len)
    }

    private static let pwriteCB: @convention(c) (UnsafeMutableRawPointer?, UnsafeRawPointer?, UInt64, Int) -> Int32 = { ctx, buf, off, len in
        guard let ctx, let buf else { return EINVAL }
        return Unmanaged<BlockDeviceAdapter>.fromOpaque(ctx).takeUnretainedValue().write(buf, off, len)
    }

    private let flushLock = NSLock()
    private var flushWarned = false

    /// Calls the resource's metadataFlush(), the only flush FSKit exposes. Our writes do not go
    /// through the buffer cache, so an unsupported or failing flush must not fence the volume: it
    /// is logged once (not per call) and the sync still reports success.
    fileprivate func flushDevice() -> Int32 {
        do {
            try resource.metadataFlush()
        } catch {
            flushLock.lock()
            let first = !flushWarned
            flushWarned = true
            flushLock.unlock()
            if first { nbLog.error("metadataFlush failed (logged once): errno \(errnoValue(error), privacy: .public)") }
        }
        return 0
    }

    // KNOWN LIMITATION: metadataFlush is a buffer-cache flush; FSKit offers no explicit
    // device-cache flush (F_FULLFSYNC equivalent). It may or may not reach the drive's write
    // cache, so a power loss right after a "synced" write can still lose that write. The in-use
    // (dirty) flag set at mount covers the unclean-shutdown case, but the guarantee is best effort.
    private static let syncCB: @convention(c) (UnsafeMutableRawPointer?) -> Int32 = { ctx in
        guard let ctx else { return EINVAL }
        return Unmanaged<BlockDeviceAdapter>.fromOpaque(ctx).takeUnretainedValue().flushDevice()
    }
}

extension nb_volume_info {
    var labelString: String {
        var l = label
        return withUnsafeBytes(of: &l) { buf in
            let end = buf.firstIndex(of: 0) ?? buf.count
            return String(decoding: buf[..<end], as: UTF8.self)
        }
    }
}
