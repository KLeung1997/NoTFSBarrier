// SPDX-License-Identifier: GPL-2.0-or-later
import SwiftUI
import FSKit

/// Reports whether the file system extension is known to FSKit. Read-only; nothing here changes system state.
@MainActor
final class ExtensionStatus: ObservableObject {
    @Published var text = "Checking..."

    func refresh() async {
        // The extension's bundle id is this app's id + ".FS" (see Info.plist / pbxproj).
        guard let appID = Bundle.main.bundleIdentifier else { text = "Cannot tell: app has no bundle identifier."; return }
        do {
            let all = try await FSClient.shared.installedExtensions
            if let m = all.first(where: { $0.bundleIdentifier == appID + ".FS" }) {
                text = m.isEnabled ? "Installed and enabled." : "Installed but NOT enabled. Enable it in System Settings."
            } else {
                text = "Not installed (or not yet registered with the system)."
            }
        } catch {
            text = "Cannot tell: \(error.localizedDescription)"
        }
    }
}

func openExtensionSettings() {
    // FSClient has no "open settings" method in SDK 26.0, so use the documented System Settings URL.
    if let url = URL(string: "x-apple.systempreferences:com.apple.LoginItems-Settings.extension") {
        NSWorkspace.shared.open(url)
    }
}

struct StatusView: View {
    @ObservedObject var status: ExtensionStatus
    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("NoTFSBarrier").font(.title2).bold()
            Text("NTFS volumes are mounted by a file system extension. Enable it in System Settings > General > Login Items & Extensions > File System Extensions.")
                .fixedSize(horizontal: false, vertical: true)
            Button("Open System Settings") { openExtensionSettings() }
            Divider()
            Text("Extension status: \(status.text)")
            Button("Refresh") { Task { await status.refresh() } }
        }
        .padding()
        .frame(width: 420)
        .task { await status.refresh() }
    }
}
