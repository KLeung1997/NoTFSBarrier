// SPDX-License-Identifier: GPL-2.0-or-later
import SwiftUI
import AppKit

@main
enum Entry {
    static func main() {
        if CommandLine.arguments.contains("--selftest") {
            Task { @MainActor in exit(await SelfTest.run() ? 0 : 1) }
            dispatchMain()
        }
        NoTFSBarrierApp.main()
    }
}

struct NoTFSBarrierApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) private var delegate
    @StateObject private var model = AppModel.shared

    var body: some Scene {
        MenuBarExtra {
            PanelView(model: model)
        } label: {
            Image(systemName: model.iconName).accessibilityLabel(model.iconLabel)
        }
        .menuBarExtraStyle(.window)

        // The FSKit-extension guidance (needs the paid Apple Developer Program); opened from the panel's "..." menu.
        Window("NoTFSBarrier", id: "main") { StatusView(status: ExtensionStatus()) }
            .windowResizability(.contentSize)
            .defaultLaunchBehavior(.suppressed)

        Window("Licence and legal notices", id: "legal") { LegalView() }
            .windowResizability(.contentSize)
            .defaultLaunchBehavior(.suppressed)
    }
}

/// The notices GPL-2.0 asks an interactive program to show (copyright, no warranty, where the licence and source are).
struct LegalView: View {
    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Text("NoTFSBarrier").font(.title2).bold()
            Text("Copyright © 2026 the NoTFSBarrier authors. Contains libntfs-3g, copyright the ntfs-3g authors and contributors.")
            Text("NoTFSBarrier comes with ABSOLUTELY NO WARRANTY, to the extent permitted by law. Back up your drive first.").fontWeight(.semibold)
            Text("This is free software: you may use, change and redistribute it under the GNU General Public License, version 2 or any later version.")
            Text("NoTFSBarrier is an independent project. It is not affiliated with, endorsed by or sponsored by Microsoft, Tuxera or Apple. NTFS and Windows are trademarks of Microsoft; macOS and Finder are trademarks of Apple. Names are used only to describe compatibility.")
            Link("Source code and full licence", destination: URL(string: "https://github.com/KLeung1997/NoTFSBarrier")!)
        }
        .fixedSize(horizontal: false, vertical: true)
        .padding()
        .frame(width: 420)
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    func applicationDidFinishLaunching(_ notification: Notification) {
        Task { @MainActor in AppModel.shared.start() }
    }

    /// Quit and logout must eject first; only terminate when the drive is safely closed (or the user insists).
    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        let m = AppModel.shared
        guard let a = m.active else { return .terminateNow }
        Task { @MainActor in
            var ok = false
            if a.phase == .opening {
                ok = Self.confirmQuitAnyway("“\(a.name)” is still opening.", "If you quit now, the drive stays open in the background. Start NoTFSBarrier again and choose Eject to close it.")
            } else {
                let r = await m.eject()
                switch r {
                case .stopped, .none: ok = true
                case .busy: ok = Self.confirmQuitAnyway("Files on “\(a.name)” are still open.", "Close them and quit again. If you quit anyway, the drive stays open until you start NoTFSBarrier again and eject it.")
                default: ok = Self.confirmQuitAnyway("“\(a.name)” could not be ejected.", "If you quit anyway, the drive stays open until you start NoTFSBarrier again and eject it.")
                }
            }
            NSApp.reply(toApplicationShouldTerminate: ok)
        }
        return .terminateLater
    }

    @MainActor static func confirmQuitAnyway(_ title: String, _ info: String) -> Bool {
        NSApp.activate(ignoringOtherApps: true)
        let al = NSAlert()
        al.alertStyle = .warning
        al.messageText = title; al.informativeText = info
        al.addButton(withTitle: "Cancel")        // first button = default
        al.addButton(withTitle: "Quit Anyway")
        return al.runModal() == .alertSecondButtonReturn
    }
}
