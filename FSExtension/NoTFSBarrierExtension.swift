// SPDX-License-Identifier: GPL-2.0-or-later
import FSKit

@main
struct NoTFSBarrierExtension: UnaryFileSystemExtension {
    let fileSystem = NoTFSBarrierFileSystem()
}
