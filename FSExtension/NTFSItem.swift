// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import FSKit

struct DirEntry {
    let name: Data
    let ref: nb_ref
    let type: nb_type
}

/// An FSItem addressed by its full MFT reference. All mutable state is touched only on the owning volume's queue.
final class NTFSItem: FSItem, @unchecked Sendable {
    let ref: nb_ref
    let isDirectory: Bool
    let isReparse: Bool
    /// Set when the name was removed and no other name keeps the record alive.
    var unlinked = false
    /// Set by openItem(.write), cleared when the write mode is dropped (closeItem): the close then asks the
    /// engine to write out the deferred metadata of the last file written (nb_flush_metadata).
    var openedForWrite = false
    // Directory enumeration snapshots keyed by verifier, oldest first, at most 4
    // (see NTFSVolume.enumerateDirectory).
    var snapshots: [(verifier: UInt64, entries: [DirEntry])] = []

    init(ref: nb_ref, type: nb_type) {
        self.ref = ref
        self.isDirectory = (type == NB_DIR)
        self.isReparse = (type == NB_REPARSE)
        super.init()
    }

    var itemType: FSItem.ItemType { isDirectory ? .directory : .file }
}

let mftRecordMask: UInt64 = 0x0000_FFFF_FFFF_FFFF

/// The root is FSItem.Identifier.rootDirectory (2). Every other item uses its FULL nb_ref (record number
/// plus sequence number), so a recycled MFT record never reuses a file ID. Non-root records are always
/// >= 16, so the value can never collide with the reserved identifiers 0..2.
func fsItemID(_ ref: nb_ref) -> FSItem.Identifier {
    if (ref & mftRecordMask) == UInt64(NB_ROOT_RECORD) { return .rootDirectory }
    return FSItem.Identifier(rawValue: ref) ?? .invalid
}
