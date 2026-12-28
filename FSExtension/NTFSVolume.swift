// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import FSKit
import os

final class NTFSVolume: FSVolume, FSVolume.Operations, FSVolume.PathConfOperations,
                        FSVolume.OpenCloseOperations, FSVolume.ReadWriteOperations, @unchecked Sendable {

    // All state below is accessed only on `queue` (libntfs-3g has no locking).
    private let queue = DispatchQueue(label: "ntfsbridge.volume")
    private var handle: OpaquePointer?              // nb_volume*; nil once unmounted
    private var adapter: BlockDeviceAdapter?
    private var items: [nb_ref: NTFSItem] = [:]
    private var nextVerifier: UInt64 = 1
    private let rootRef: nb_ref
    /// Immutable after init: true when the engine mounted read-only (any reason, incl. --rdonly).
    let readOnly: Bool
    private let ownerUID = getuid()
    private let ownerGID = getgid()
    private var openUnlinkEmulation = true

    init(volumeID: FSVolume.Identifier, name: FSFileName, handle: OpaquePointer, adapter: BlockDeviceAdapter,
         readOnly: Bool, rootRef: nb_ref) {
        self.handle = handle
        self.adapter = adapter
        self.readOnly = readOnly
        self.rootRef = rootRef
        super.init(volumeID: volumeID, volumeName: name)
    }

    // MARK: engine plumbing

    private func run<T>(_ body: @escaping (OpaquePointer) throws -> T) async throws -> T {
        try await withCheckedThrowingContinuation { (cont: CheckedContinuation<T, Error>) in
            queue.async {
                guard let h = self.handle else { cont.resume(throwing: posixError(ENXIO)); return }
                do { cont.resume(returning: try body(h)) } catch { cont.resume(throwing: error) }
            }
        }
    }

    private func check(_ rc: Int32) throws {
        if rc != 0 { throw posixError(rc) }
    }

    private func requireWritable() throws {
        if readOnly { throw posixError(EROFS) }
    }

    private func requireNTFS(_ item: FSItem) throws -> NTFSItem {
        guard let i = item as? NTFSItem else { throw posixError(EINVAL) }
        return i
    }

    /// Unmount the engine. Called from unloadResource only; safe because FSKit has already
    /// unmounted/deactivated the volume and reclaimed all items, and the volume queue serializes
    /// against any straggler operation (which then sees handle == nil and gets ENXIO).
    func shutdown() async -> Int32 {
        await withCheckedContinuation { (cont: CheckedContinuation<Int32, Never>) in
            nbGlobalQueue.async {
                let rc: Int32 = self.queue.sync {
                    guard let h = self.handle else { return 0 }
                    let rc = nb_unmount(h)      // handle invalid afterwards, even on error
                    self.handle = nil
                    self.items.removeAll()
                    self.adapter?.releaseContext()   // only now may the device ctx die
                    self.adapter = nil
                    return rc
                }
                cont.resume(returning: rc)
            }
        }
    }

    // MARK: names

    /// NFC form of a name when it is valid UTF-8 (Windows convention); raw bytes otherwise.
    private func nfcData(_ name: FSFileName) -> Data {
        guard let s = name.string else { return name.data }
        return Data(s.precomposedStringWithCanonicalMapping.utf8)
    }

    private func withCString(_ data: Data, _ body: (UnsafePointer<CChar>) -> Int32) -> Int32 {
        if data.isEmpty || data.contains(0) { return EINVAL }
        var bytes = data.map { CChar(bitPattern: $0) }
        bytes.append(0)
        return bytes.withUnsafeBufferPointer { p in
            guard let base = p.baseAddress else { return EINVAL }
            return body(base)
        }
    }

    /// Calls `call` with the name as given; on ENOENT retries once with the NFC form if it differs bytewise.
    /// Returns the rc and the byte form that was used last.
    private func withNameRetry(_ name: FSFileName, _ call: (UnsafePointer<CChar>) -> Int32) -> (Int32, Data) {
        var used = name.data
        var rc = withCString(used, call)
        if rc == ENOENT, let s = name.string {
            let nfc = Data(s.precomposedStringWithCanonicalMapping.utf8)   // compare bytes: Swift String == is canonical-equivalence
            if nfc != name.data {
                rc = withCString(nfc, call)
                used = nfc
            }
        }
        return (rc, used)
    }

    // MARK: attributes

    private func itemFor(_ attr: nb_attr) -> NTFSItem {
        if let i = items[attr.ref] { return i }
        let i = NTFSItem(ref: attr.ref, type: attr.type)
        items[attr.ref] = i
        return i
    }

    private func fetch(_ h: OpaquePointer, _ ref: nb_ref) throws -> nb_attr {
        var a = nb_attr()
        try check(nb_getattr(h, ref, &a))
        return a
    }

    private func parentID(_ a: nb_attr) -> FSItem.Identifier? {
        if (a.ref & mftRecordMask) == UInt64(NB_ROOT_RECORD) { return .parentOfRoot }
        if a.parent == 0 { return nil }
        return fsItemID(a.parent)
    }

    private func makeAttributes(_ a: nb_attr) -> FSItem.Attributes {
        let r = FSItem.Attributes()
        let isDir = (a.type == NB_DIR)
        let isReparse = (a.type == NB_REPARSE)
        // The READONLY attribute removes write permission from FILES only: Windows ignores it on
        // directories (and sets it on customised folders).
        let ro = readOnly || (!isDir && (a.ntfs_flags & UInt32(NB_FLAG_READONLY)) != 0)
        r.type = isDir ? .directory : .file          // reparse points are NOT presented as symlinks
        // ponytail: type bits included in mode; confirm on a real mount that FSKit/the kernel accepts them.
        r.mode = isDir ? UInt32(S_IFDIR) | (ro ? 0o555 : 0o755) : UInt32(S_IFREG) | (ro ? 0o444 : 0o644)
        r.uid = ownerUID                              // FSVolumeAlwaysIgnoreOwnership: value is cosmetic
        r.gid = ownerGID
        r.linkCount = isDir ? max(a.nlink, 1) : 1
        r.flags = (a.ntfs_flags & UInt32(NB_FLAG_HIDDEN)) != 0 ? UInt32(UF_HIDDEN) : 0
        r.size = (isDir || isReparse) ? 0 : a.size
        r.allocSize = (isDir || isReparse) ? 0 : a.alloc_size
        r.fileID = fsItemID(a.ref)
        if let p = parentID(a) { r.parentID = p }
        r.birthTime = a.btime
        r.modifyTime = a.mtime
        r.changeTime = a.ctime
        r.accessTime = a.atime
        return r
    }

    func attributes(_ desiredAttributes: FSItem.GetAttributesRequest, of item: FSItem) async throws -> FSItem.Attributes {
        let it = try requireNTFS(item)
        return try await run { h in self.makeAttributes(try self.fetch(h, it.ref)) }
    }

    func setAttributes(_ newAttributes: FSItem.SetAttributesRequest, on item: FSItem) async throws -> FSItem.Attributes {
        let it = try requireNTFS(item)
        try requireWritable()
        return try await run { h in
            var consumed: FSItem.Attribute = []
            // Only size and times are applied. mode/uid/gid/flags are NOT applied and NOT marked
            // consumed (FSItem.h: unsupported attributes are not an error; FSKit detects them).
            if newAttributes.isValid(.size), !it.isDirectory {
                if it.isReparse { throw posixError(ENOTSUP) }
                try self.check(nb_truncate(h, it.ref, newAttributes.size))
                consumed.insert(.size)
            }
            var b: timespec? = newAttributes.isValid(.birthTime) ? newAttributes.birthTime : nil
            var m: timespec? = newAttributes.isValid(.modifyTime) ? newAttributes.modifyTime : nil
            var a: timespec? = newAttributes.isValid(.accessTime) ? newAttributes.accessTime : nil
            if b != nil || m != nil || a != nil {
                let rc = Self.withOptPtr(&b) { bp in Self.withOptPtr(&m) { mp in Self.withOptPtr(&a) { ap in
                    nb_set_times(h, it.ref, bp, mp, ap) } } }
                try self.check(rc)
                if b != nil { consumed.insert(.birthTime) }
                if m != nil { consumed.insert(.modifyTime) }
                if a != nil { consumed.insert(.accessTime) }
            }
            newAttributes.consumedAttributes = consumed
            return self.makeAttributes(try self.fetch(h, it.ref))
        }
    }

    private static func withOptPtr<R>(_ v: inout timespec?, _ body: (UnsafePointer<timespec>?) -> R) -> R {
        guard var x = v else { return body(nil) }
        return withUnsafePointer(to: &x) { body($0) }
    }

    // MARK: lookup / lifecycle

    func lookupItem(named name: FSFileName, inDirectory directory: FSItem) async throws -> (FSItem, FSFileName) {
        let dir = try requireNTFS(directory)
        return try await run { h in
            var attr = nb_attr()
            var stored = [CChar](repeating: 0, count: Int(NB_NAME_MAX))
            let (rc, _) = self.withNameRetry(name) { nb_lookup(h, dir.ref, $0, &attr, &stored) }
            try self.check(rc)
            // The on-disk spelling, not the query bytes (the lookup may have matched case-insensitively).
            stored[stored.count - 1] = 0
            let spelled = Data(bytes: stored, count: strlen(stored))
            return (self.itemFor(attr), FSFileName(data: spelled))
        }
    }

    func reclaimItem(_ item: FSItem) async throws {
        guard let it = item as? NTFSItem else { return }
        // Not via run{}: reclaim must also work after unmount (handle == nil).
        await withCheckedContinuation { (c: CheckedContinuation<Void, Never>) in
            queue.async {
                if self.items[it.ref] === it { self.items[it.ref] = nil }
                it.snapshots.removeAll()
                c.resume()
            }
        }
    }

    func activate(options: FSTaskOptions) async throws -> FSItem {
        let root = rootRef
        return try await run { h in
            let a = try self.fetch(h, root)
            guard a.type == NB_DIR else { throw posixError(EIO) }
            return self.itemFor(a)
        }
    }

    func deactivate(options: FSDeactivateOptions = []) async throws {
        // No I/O (header). The engine unmount happens in unloadResource.
        await withCheckedContinuation { (c: CheckedContinuation<Void, Never>) in
            queue.async { self.items.removeAll(); c.resume() }
        }
    }

    func mount(options: FSTaskOptions) async throws {}

    func unmount() async {
        // Header: flush all state. FSKit has already stopped issuing I/O; engine unmount is deferred to unloadResource.
        do { try await run { h in try self.check(nb_sync(h)) } }
        catch { nbLog.error("sync during unmount failed: errno \(errnoValue(error))") }
    }

    func synchronize(flags: FSSyncFlags) async throws {
        try await run { h in try self.check(nb_sync(h)) }
    }

    // MARK: create / remove / rename

    func createItem(named name: FSFileName, type: FSItem.ItemType, inDirectory directory: FSItem,
                    attributes newAttributes: FSItem.SetAttributesRequest) async throws -> (FSItem, FSFileName) {
        let dir = try requireNTFS(directory)
        try requireWritable()
        guard type == .file || type == .directory else { throw posixError(ENOTSUP) }
        let stored = nfcData(name)
        return try await run { h in
            var attr = nb_attr()
            try self.check(self.withCString(stored) { nb_create(h, dir.ref, $0, type == .directory, &attr) })
            return (self.itemFor(attr), FSFileName(data: stored))
        }
    }

    func removeItem(_ item: FSItem, named name: FSFileName, fromDirectory directory: FSItem) async throws {
        let it = try requireNTFS(item)
        let dir = try requireNTFS(directory)
        try requireWritable()
        try await run { h in
            let (rc, _) = self.withNameRetry(name) { nb_remove(h, dir.ref, $0, it.ref) }
            try self.check(rc)
            // A remaining hard link keeps the record (and our FSItem) alive; otherwise forget it now so a
            // recycled MFT record can never resolve to this stale object.
            var a = nb_attr()
            if nb_getattr(h, it.ref, &a) != 0 {
                it.unlinked = true
                if self.items[it.ref] === it { self.items[it.ref] = nil }
            }
        }
    }

    func renameItem(_ item: FSItem, inDirectory sourceDirectory: FSItem, named sourceName: FSFileName,
                    to destinationName: FSFileName, inDirectory destinationDirectory: FSItem,
                    overItem: FSItem?) async throws -> FSFileName {
        let it = try requireNTFS(item)
        let src = try requireNTFS(sourceDirectory)
        let dst = try requireNTFS(destinationDirectory)
        let over = overItem as? NTFSItem
        if overItem != nil && over == nil { throw posixError(EINVAL) }
        try requireWritable()
        let dstName = nfcData(destinationName)
        // A case-only rename can hand us the item itself as overItem: that is not a replacement.
        let replace = over != nil && over !== it
        return try await run { h in
            let (rc, _) = self.withNameRetry(sourceName) { s in
                self.withCString(dstName) { d in nb_rename(h, src.ref, s, it.ref, dst.ref, d, replace) }
            }
            try self.check(rc)
            if replace, let o = over {
                o.unlinked = true
                if self.items[o.ref] === o { self.items[o.ref] = nil }
            }
            return FSFileName(data: dstName)
        }
    }

    // MARK: enumeration

    private final class Collector {
        var entries: [DirEntry] = []
        var failed: Int32 = 0
    }

    func enumerateDirectory(_ directory: FSItem, startingAt cookie: FSDirectoryCookie, verifier: FSDirectoryVerifier,
                            attributes: FSItem.GetAttributesRequest?, packer: FSDirectoryEntryPacker) async throws -> FSDirectoryVerifier {
        let dir = try requireNTFS(directory)
        guard dir.isDirectory else { throw posixError(ENOTDIR) }
        let wantAttrs = attributes != nil
        return try await run { h in
            // Initial cookie: take a fresh full snapshot with a fresh nonzero verifier and keep it in the
            // directory's small cache (newest last, at most 4, oldest dropped), so two concurrent listings
            // of one directory do not invalidate each other. Later cookies look their snapshot up by the
            // verifier they were handed; an unknown verifier means it was evicted. Snapshots are NOT
            // invalidated by create/remove/rename (the verifier contract covers that).
            // ponytail: snapshots live until evicted or the directory item is reclaimed (memory ~ dir size x 4).
            let verifierUsed: UInt64
            let snap: [DirEntry]
            if cookie == FSDirectoryCookie.initial {
                let col = Collector()
                let cb: nb_dirent_cb = { ctx, name, ref, type in
                    guard let ctx, let name else { return EINVAL }
                    let c = Unmanaged<Collector>.fromOpaque(ctx).takeUnretainedValue()
                    c.entries.append(DirEntry(name: Data(bytes: name, count: strlen(name)), ref: ref, type: type))
                    return 0
                }
                let rc = withExtendedLifetime(col) { nb_readdir(h, dir.ref, cb, Unmanaged.passUnretained(col).toOpaque()) }
                try self.check(rc)
                verifierUsed = self.nextVerifier
                self.nextVerifier &+= 1
                if self.nextVerifier == 0 { self.nextVerifier = 1 }
                snap = col.entries
                dir.snapshots.append((verifier: verifierUsed, entries: snap))
                if dir.snapshots.count > 4 { dir.snapshots.removeFirst(dir.snapshots.count - 4) }
            } else {
                guard verifier.rawValue != 0,
                      let found = dir.snapshots.first(where: { $0.verifier == verifier.rawValue }) else {
                    throw NSError(domain: FSKitErrorDomain, code: Int(FSError.Code.invalidDirectoryCookie.rawValue))
                }
                verifierUsed = found.verifier
                snap = found.entries
            }
            let result = FSDirectoryVerifier(rawValue: verifierUsed)

            // Without attributes, "." and ".." come first (virtual indexes 0 and 1); with attributes they are not packed.
            let prefix = wantAttrs ? 0 : 2
            let total = prefix + snap.count
            guard cookie.rawValue <= UInt64(total) else {
                throw NSError(domain: FSKitErrorDomain, code: Int(FSError.Code.invalidDirectoryCookie.rawValue))
            }
            var i = Int(cookie.rawValue)
            while i < total {
                let next = FSDirectoryCookie(rawValue: UInt64(i + 1))
                let ok: Bool
                if i < prefix {
                    let me = try self.fetch(h, dir.ref)
                    let id: FSItem.Identifier = i == 0 ? fsItemID(me.ref) : (self.parentID(me) == .parentOfRoot ? fsItemID(me.ref) : (self.parentID(me) ?? .rootDirectory))
                    ok = packer.packEntry(name: FSFileName(string: i == 0 ? "." : ".."), itemType: .directory,
                                          itemID: id, nextCookie: next, attributes: nil)
                } else {
                    let e = snap[i - prefix]
                    var attrs: FSItem.Attributes? = nil
                    if wantAttrs {
                        var a = nb_attr()
                        let rc = nb_getattr(h, e.ref, &a)
                        if rc != 0 {
                            // Entry vanished or is unreadable: skip it rather than fail the whole listing.
                            nbLog.error("enumerate: getattr failed errno \(rc, privacy: .public)")
                            i += 1
                            continue
                        }
                        attrs = self.makeAttributes(a)
                    }
                    ok = packer.packEntry(name: FSFileName(data: e.name),
                                          itemType: e.type == NB_DIR ? .directory : .file,
                                          itemID: fsItemID(e.ref), nextCookie: next, attributes: attrs)
                }
                if !ok { break }
                i += 1
            }
            return result
        }
    }

    // MARK: data

    func read(from item: FSItem, at offset: off_t, length: Int, into buffer: FSMutableFileDataBuffer) async throws -> Int {
        let it = try requireNTFS(item)
        if it.isDirectory { throw posixError(EISDIR) }
        if it.isReparse { throw posixError(ENOTSUP) }
        guard offset >= 0, length >= 0 else { throw posixError(EINVAL) }
        let want = min(length, buffer.length)
        if want == 0 { return 0 }
        return try await run { h in
            var total = 0
            var failure: Int32 = 0
            buffer.withUnsafeMutableBytes { raw in
                guard let base = raw.baseAddress else { failure = EINVAL; return }
                let cap = min(want, raw.count)
                while total < cap {
                    var done = 0
                    let rc = nb_read(h, it.ref, UInt64(offset) + UInt64(total), base + total, cap - total, &done)
                    if rc != 0 { failure = rc; return }
                    if done == 0 || done > cap - total { return }   // EOF (or contract violation: stop, never overrun)
                    total += done
                }
            }
            // Bytes already delivered are reported without an error; the caller sees the error on its next read.
            if failure != 0 && total == 0 { throw posixError(failure) }
            return total
        }
    }

    func write(contents: Data, to item: FSItem, at offset: off_t) async throws -> Int {
        let it = try requireNTFS(item)
        if it.isDirectory { throw posixError(EISDIR) }
        if it.isReparse { throw posixError(ENOTSUP) }
        try requireWritable()
        guard offset >= 0 else { throw posixError(EINVAL) }
        if contents.isEmpty { return 0 }
        return try await run { h in
            var total = 0
            var failure: Int32 = 0
            contents.withUnsafeBytes { raw in
                guard let base = raw.baseAddress else { failure = EINVAL; return }
                while total < raw.count {
                    var done = 0
                    let rc = nb_write(h, it.ref, UInt64(offset) + UInt64(total), base + total, raw.count - total, &done)
                    if rc != 0 { failure = rc; return }
                    if done == 0 || done > raw.count - total { failure = EIO; return }
                    total += done
                }
            }
            if failure != 0 && total == 0 { throw posixError(failure) }
            return total      // short count with partial progress is a legal reply; the caller retries and sees the error
        }
    }

    // MARK: open / close (nothing to track: the engine is addressed by ref)

    func openItem(_ item: FSItem, modes: FSVolume.OpenModes) async throws {
        if readOnly && modes.contains(.write) { throw posixError(EROFS) }
        if modes.contains(.write), let i = item as? NTFSItem { try await run { _ in i.openedForWrite = true } }
    }

    /// `modes` are the modes KEPT after this close. When the write mode is dropped from an item that was opened for
    /// writing, the engine writes out the deferred size/times/directory entry of the last file written, so a file that
    /// was just closed is not left in memory only while the volume sits idle (nb_flush_metadata: no device sync).
    /// A failure surfaces as the error of the close.
    // ponytail: nb_quiesce (idle -> marker clear, safe to unplug) is only wired up in the WebDAV harness; call it from an
    // idle timer here once the extension can be run on a real mount.
    func closeItem(_ item: FSItem, modes: FSVolume.OpenModes) async throws {
        guard !readOnly, !modes.contains(.write), let i = item as? NTFSItem else { return }
        try await run { h in
            guard i.openedForWrite else { return }
            i.openedForWrite = false
            try self.check(nb_flush_metadata(h))
        }
    }

    // MARK: symlinks / links (unsupported)

    func readSymbolicLink(_ item: FSItem) async throws -> FSFileName { throw posixError(ENOTSUP) }

    func createSymbolicLink(named name: FSFileName, inDirectory directory: FSItem, attributes newAttributes: FSItem.SetAttributesRequest,
                            linkContents contents: FSFileName) async throws -> (FSItem, FSFileName) {
        throw posixError(ENOTSUP)
    }

    func createLink(to item: FSItem, named name: FSFileName, inDirectory directory: FSItem) async throws -> FSFileName {
        throw posixError(ENOTSUP)
    }

    // MARK: volume properties

    var supportedVolumeCapabilities: FSVolume.SupportedCapabilities {
        let c = FSVolume.SupportedCapabilities()
        c.caseFormat = .insensitiveCasePreserving
        c.supportsPersistentObjectIDs = true
        c.supports64BitObjectIDs = true
        c.supports2TBFiles = true
        c.supportsSparseFiles = false
        c.supportsHiddenFiles = true
        c.supportsHardLinks = false
        c.supportsSymbolicLinks = false
        c.doesNotSupportSettingFilePermissions = true
        c.doesNotSupportImmutableFiles = true
        return c
    }

    var volumeStatistics: FSStatFSResult {
        let r = FSStatFSResult(fileSystemTypeName: "ntfsbridge")
        queue.sync {
            guard let h = handle else { return }
            var info = nb_volume_info()
            let rc = nb_volume_get_info(h, &info)
            guard rc == 0 else { nbLog.error("statfs: nb_volume_get_info errno \(rc, privacy: .public)"); return }
            let bs = info.cluster_size == 0 ? 4096 : UInt64(info.cluster_size)
            let used = info.total_bytes >= info.free_bytes ? info.total_bytes - info.free_bytes : 0
            r.blockSize = Int(bs)
            r.ioSize = Int(bs)
            r.totalBytes = info.total_bytes
            r.freeBytes = info.free_bytes
            r.availableBytes = info.free_bytes
            r.usedBytes = used
            r.totalBlocks = info.total_bytes / bs
            r.freeBlocks = info.free_bytes / bs
            r.availableBlocks = info.free_bytes / bs
            r.usedBlocks = used / bs
        }
        return r
    }

    // FSKit reads this after loadResource. macOS 26+ only.
    @available(macOS 26.0, *)
    var enableOpenUnlinkEmulation: Bool {
        get { openUnlinkEmulation }
        set { openUnlinkEmulation = newValue }
    }

    // PathConfOperations
    var maximumLinkCount: Int { 1 }
    var maximumNameLength: Int { 255 }
    var restrictsOwnershipChanges: Bool { true }
    var truncatesLongNames: Bool { false }
    var maximumFileSize: UInt64 { UInt64(Int64.max) }
}
