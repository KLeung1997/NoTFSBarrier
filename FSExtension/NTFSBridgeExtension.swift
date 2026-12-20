import FSKit

@main
struct NTFSBridgeExtension: UnaryFileSystemExtension {
    let fileSystem = NTFSBridgeFileSystem()
}
