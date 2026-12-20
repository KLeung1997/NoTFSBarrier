import FSKit

@main
struct NoTFSBarrierExtension: UnaryFileSystemExtension {
    let fileSystem = NoTFSBarrierFileSystem()
}
