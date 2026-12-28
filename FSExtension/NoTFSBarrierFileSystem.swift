// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import FSKit
import os

final class NoTFSBarrierFileSystem: FSUnaryFileSystem, FSUnaryFileSystemOperations, FSManageableResourceMaintenanceOperations {

    private let lock = NSLock()
    private var volume: NTFSVolume?                     // guarded by lock
    private var loading = false                         // guarded by lock: a loadResource is in flight
    private var lastResource: FSBlockDeviceResource?    // guarded by lock; the check task has no resource parameter

    private func withLock<T>(_ body: () -> T) -> T { lock.lock(); defer { lock.unlock() }; return body() }

    /// UUID derived deterministically from the NTFS serial: "NTFSBR" tag + serial. Never random, so the same disk keeps its identity.
    private func containerUUID(serial: UInt64) -> UUID {
        var b: [UInt8] = [0x4E, 0x54, 0x46, 0x53, 0x42, 0x52, 0x00, 0x01]
        for shift in stride(from: 56, through: 0, by: -8) { b.append(UInt8((serial >> UInt64(shift)) & 0xFF)) }
        return UUID(uuid: (b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]))
    }

    private func fsError(_ code: FSError.Code) -> Error {
        NSError(domain: FSKitErrorDomain, code: Int(code.rawValue))
    }

    private func mapMountError(_ rc: Int32) -> Error {
        switch rc {
        case EIO: return fsError(.resourceDamaged)
        case ENOTSUP, EINVAL: return fsError(.resourceUnrecognized)
        default: return posixError(rc)
        }
    }

    // MARK: probe

    func probeResource(resource: FSResource) async throws -> FSProbeResult {
        guard let bd = resource as? FSBlockDeviceResource else { return .notRecognized }
        withLock { lastResource = bd }
        let adapter: BlockDeviceAdapter
        do { adapter = try BlockDeviceAdapter(resource: bd, writable: false) }   // probe never writes
        catch { return .notRecognized }
        let (rc, info): (Int32, nb_volume_info) = await withCheckedContinuation { cont in
            nbGlobalQueue.async {
                var dev = adapter.makeDevice()
                var info = nb_volume_info()
                let rc = nb_probe(&dev, &info)
                adapter.releaseContext()
                cont.resume(returning: (rc, info))
            }
        }
        switch rc {
        case 0:
            return .usable(name: info.labelString, containerID: FSContainerIdentifier(uuid: containerUUID(serial: info.serial)))
        case ENOTSUP, EINVAL:
            return .notRecognized
        case EIO:   // looks like NTFS but is corrupt (or the read failed): recognized, never usable
            return .recognized(name: "", containerID: FSContainerIdentifier(uuid: UUID()))
        default:
            throw posixError(rc)
        }
    }

    // MARK: load / unload

    func loadResource(resource: FSResource, options: FSTaskOptions) async throws -> FSVolume {
        guard let bd = resource as? FSBlockDeviceResource else { throw fsError(.resourceUnrecognized) }
        // Atomic check-and-set: two concurrent loads must never both reach nb_mount.
        let busy: Bool = withLock {
            if volume != nil || loading { return true }
            loading = true
            return false
        }
        if busy { throw posixError(EBUSY) }
        defer { withLock { loading = false } }
        // Remember --rdonly; -f ("force") is deliberately ignored: this module never forces anything.
        let rdonly = options.taskOptions.contains("--rdonly")
        let wantRW = !rdonly && bd.isWritable
        withLock { lastResource = bd }

        let adapter = try BlockDeviceAdapter(resource: bd, writable: true)
        let (rc, handle, info): (Int32, OpaquePointer?, nb_volume_info) = await withCheckedContinuation { cont in
            nbGlobalQueue.async {
                var dev = adapter.makeDevice()
                var out: OpaquePointer?
                var info = nb_volume_info()
                let rc = nb_mount(&dev, wantRW, &out, &info)
                if rc != 0 { adapter.releaseContext() }   // engine keeps no reference on failure
                cont.resume(returning: (rc, out, info))
            }
        }
        guard rc == 0, let h = handle else {
            nbLog.error("nb_mount failed: errno \(rc, privacy: .public)")
            throw mapMountError(rc != 0 ? rc : EIO)
        }
        if info.ro_reason != NB_RO_NONE {
            nbLog.notice("mounted read-only, reason code \(info.ro_reason.rawValue, privacy: .public)")
        }
        let uuid = containerUUID(serial: info.serial)
        let label = info.labelString
        let vol = NTFSVolume(volumeID: FSVolume.Identifier(uuid: uuid),
                             name: FSFileName(string: label.isEmpty ? "NTFS" : label),
                             handle: h, adapter: adapter,
                             readOnly: info.ro_reason != NB_RO_NONE, rootRef: nb_root(h))
        withLock { volume = vol }
        containerStatus = .ready
        return vol
    }

    func unloadResource(resource: FSResource, options: FSTaskOptions) async throws {
        guard let vol = withLock({ volume }) else { containerStatus = .notReady(status: posixError(ENOTCONN)); return }
        // Safe here: FSKit has already unmounted and deactivated the volume (all items reclaimed, no further
        // I/O), and shutdown() runs on the global engine queue then the volume queue, so nothing overlaps.
        let rc = await vol.shutdown()
        withLock { volume = nil; lastResource = nil }
        containerStatus = .notReady(status: posixError(ENOTCONN))
        if rc != 0 { throw posixError(rc) }
    }

    // MARK: maintenance

    /// Read-only verification: passes iff the engine can probe the volume. NEVER repairs, whatever -y says.
    func startCheck(task: FSTask, options: FSTaskOptions) throws -> Progress {
        let (res, busy) = withLock { (lastResource, volume != nil || loading) }
        guard let bd = res else { throw posixError(ENXIO) }     // no resource seen: refuse rather than claim a pass
        if busy { throw posixError(EBUSY) }
        let progress = Progress(totalUnitCount: 1)
        nbGlobalQueue.async {
            task.logMessage("NoTFSBarrier: read-only verification; no repair is ever performed.")
            var result: Error?
            do {
                let adapter = try BlockDeviceAdapter(resource: bd, writable: false)
                var dev = adapter.makeDevice()
                var info = nb_volume_info()
                let rc = nb_probe(&dev, &info)
                adapter.releaseContext()
                if rc != 0 { result = self.mapMountError(rc) }
            } catch {
                result = error
            }
            progress.completedUnitCount = 1
            task.didComplete(error: result)     // exactly once, on every path
        }
        return progress
    }

    func startFormat(task: FSTask, options: FSTaskOptions) throws -> Progress {
        throw posixError(ENOTSUP)
    }
}
