// SPDX-License-Identifier: GPL-2.0-or-later
import SwiftUI
import AppKit

struct PanelView: View {
    @ObservedObject var model: AppModel
    @Environment(\.openWindow) private var openWindow
    @State private var showInfo = false

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            header
            Divider()
            if let p = model.pendingConsent {
                ConsentView(pending: p, model: model)
            } else if model.backend == nil {
                Text("NoTFSBarrier can't find its helper files, so it can't open drives. Rebuild the app with scripts/build-app-local.sh.")
                    .fixedSize(horizontal: false, vertical: true)
            } else {
                content
            }
            Divider()
            footer
        }
        .padding(12)
        .frame(width: 360)
        .onAppear { model.setPanelVisible(true) }
        .onDisappear { model.setPanelVisible(false) }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didBecomeKeyNotification)) { n in
            if (n.object as? NSWindow)?.className.contains("MenuBarExtra") == true { model.setPanelVisible(true) }
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didResignKeyNotification)) { n in
            if (n.object as? NSWindow)?.className.contains("MenuBarExtra") == true { model.setPanelVisible(false) }
        }
    }

    private var header: some View {
        HStack(alignment: .firstTextBaseline) {
            VStack(alignment: .leading, spacing: 2) {
                Text("NoTFSBarrier").font(.headline)
                Text("Compatibility mode").font(.caption).foregroundStyle(.secondary)
            }
            Button { showInfo.toggle() } label: { Image(systemName: "info.circle") }
                .buttonStyle(.borderless)
                .accessibilityLabel("About compatibility mode")
                .popover(isPresented: $showInfo) {
                    Text("This mode uses NoTFSBarrier's built-in NTFS engine through a local connection on this Mac. It is slower than a native driver.")
                        .padding().frame(width: 260).fixedSize(horizontal: false, vertical: true)
                }
            Spacer()
        }
    }

    @ViewBuilder private var content: some View {
        if let n = model.notice {
            VStack(alignment: .leading, spacing: 6) {
                Label(n.text, systemImage: "exclamationmark.triangle.fill").fixedSize(horizontal: false, vertical: true)
                Button("Dismiss") { model.notice = nil }
            }
            .padding(8).background(.quaternary, in: RoundedRectangle(cornerRadius: 8))
        }
        if let e = model.listError {
            ErrorText(message: e)
        }
        let rows = model.visibleRows
        if rows.isEmpty {
            Text(model.loaded ? "No NTFS drives found. Plug one in and it will appear here." : "Looking for NTFS drives…")
                .foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
        } else {
            ForEach(rows) { d in
                DriveRow(model: model, drive: d)
                if d.id != rows.last?.id { Divider() }
            }
        }
    }

    private var footer: some View {
        HStack {
            Menu {
                Toggle("Show test image", isOn: $model.showTestImage)
                Button("Licence and legal notices") { openWindow(id: "legal"); NSApp.activate(ignoringOtherApps: true) }
                Button("Native driver (requires Apple Developer Program)…") {
                    openWindow(id: "main"); NSApp.activate(ignoringOtherApps: true)
                }
            } label: { Image(systemName: "ellipsis.circle") }
                .menuStyle(.borderlessButton).menuIndicator(.hidden).fixedSize()
                .accessibilityLabel("More options")
            Spacer()
            Button("Quit") { NSApp.terminate(nil) }
                .accessibilityLabel("Quit NoTFSBarrier")
        }
    }
}

struct ErrorText: View {
    let message: RowMessage
    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            Label(message.text, systemImage: "exclamationmark.triangle.fill").fixedSize(horizontal: false, vertical: true)
            if message.text.contains("Full Disk Access") {
                Button("Open Full Disk Access Settings") {
                    if let u = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_AllFiles") { NSWorkspace.shared.open(u) }
                }
            }
            if !message.details.isEmpty {
                DisclosureGroup("Details") {
                    Text(message.details).font(.caption.monospaced()).textSelection(.enabled)
                        .frame(maxWidth: .infinity, alignment: .leading)
                }
            }
        }
    }
}

struct DriveRow: View {
    @ObservedObject var model: AppModel
    let drive: Drive

    private var mine: ActiveSession? { model.active?.driveID == drive.id ? model.active : nil }
    private var otherBusy: Bool { model.active != nil && mine == nil }

    /// Short headline, optional explanation, and a symbol: the state is never carried by colour alone.
    private struct Status { var title: String; var detail: String?; var symbol: String?; var tint: Color = .secondary }

    private var status: Status {
        guard let a = mine else { return Status(title: "Not mounted") }
        switch a.phase {
        case .opening:
            return a.slow ? Status(title: "Opening drive…", detail: "This can take a few minutes for large drives.")
                : Status(title: "Waiting for macOS permission…")
        case .ejecting: return Status(title: "Ejecting…", detail: "Don't unplug yet.")
        case .stale:
            return Status(title: "Not closed properly last time", detail: "Eject to clean up.", symbol: "exclamationmark.triangle.fill", tint: .orange)
        case .mounted:
            if a.granted == "rw" {
                switch a.safe {
                case "safe": return Status(title: "Idle: everything received is saved", detail: "Safe to unplug once your copies in Finder have finished.", symbol: "checkmark.circle.fill", tint: .green)
                case "busy": return Status(title: "In use: don't unplug", symbol: "arrow.up.arrow.down.circle.fill", tint: .orange)
                case "error": return Status(title: "Saving failed: don't unplug", detail: "Use Eject to close the drive.", symbol: "xmark.octagon.fill", tint: .red)
                default: return Status(title: "Read & Write")
                }
            }
            if a.requested == "rw" {
                let why = a.reason.isEmpty ? nil : "Writing was refused: \(a.reason)."
                return Status(title: "Read-only", detail: [why, Parse.readOnlyAdvice(a.reason)].compactMap { $0 }.joined(separator: "\n"), symbol: "lock.fill")
            }
            return Status(title: "Read-only", symbol: "lock.fill")
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack(alignment: .firstTextBaseline) {
                Image(systemName: "externaldrive").accessibilityHidden(true)
                VStack(alignment: .leading, spacing: 1) {
                    Text(drive.name).font(.body.weight(.semibold))
                    if !drive.size.isEmpty { Text(drive.size).font(.caption).foregroundStyle(.secondary) }
                }
                Spacer()
                menu
            }
            let st = status
            HStack(alignment: .firstTextBaseline, spacing: 6) {
                if mine?.phase == .opening || mine?.phase == .ejecting { ProgressView().controlSize(.small) }
                if let sym = st.symbol { Image(systemName: sym).foregroundStyle(st.tint) }
                VStack(alignment: .leading, spacing: 2) {
                    Text(st.title).font(.callout)
                    if let d = st.detail, !d.isEmpty { Text(d).font(.caption).foregroundStyle(.secondary) }
                }
                .fixedSize(horizontal: false, vertical: true)
            }
            .accessibilityElement(children: .ignore)
            .accessibilityLabel("\(drive.name): \(st.title). \(st.detail ?? "")")
            if mine?.phase == .mounted, let sp = mine?.space {
                VStack(alignment: .leading, spacing: 2) {
                    ProgressView(value: sp.used).tint(sp.used > 0.9 ? .orange : .accentColor)
                    Text(sp.text).font(.caption).foregroundStyle(.secondary)
                }
                .accessibilityElement(children: .ignore)
                .accessibilityLabel(sp.text)
                .help("Updated when the drive is idle. Finder shows zero for this drive because of how it is connected.")
            }
            if let m = model.messages[drive.id] {
                ErrorText(message: m)
                if m.canRetryEject { Button("Retry") { Task { await model.eject() } } }
            }
            HStack {
                primary
                if mine?.phase == .mounted { Button("Eject") { Task { await model.eject() } }.accessibilityLabel("Eject \(drive.name)") }
            }
        }
        .padding(.vertical, 2)
    }

    @ViewBuilder private var primary: some View {
        let busyPhase = mine?.phase == .opening || mine?.phase == .ejecting
        switch mine?.phase {
        case .mounted:
            Button("Open") { Task { await model.open(drive) } }
                .buttonStyle(.borderedProminent).accessibilityLabel("Open \(drive.name) in Finder")
        case .stale:
            Button("Eject") { Task { await model.eject() } }
                .buttonStyle(.borderedProminent).accessibilityLabel("Eject \(drive.name)")
        default:
            Button("Mount") { Task { await model.requestMount(drive, readOnly: false) } }
                .buttonStyle(.borderedProminent)
                .disabled(otherBusy || busyPhase)
                .help(otherBusy ? "Eject \(model.active?.name ?? "the other drive") first" : "")
                .accessibilityLabel("Mount \(drive.name)")
                .accessibilityHint(otherBusy ? "Eject \(model.active?.name ?? "the other drive") first" : "")
        }
    }

    private var menu: some View {
        Menu {
            Button("Mount Read-only") { Task { await model.requestMount(drive, readOnly: true) } }
                .disabled(model.active != nil)
            Button("Forget write permission for this drive") { model.forgetConsent(drive) }
                .disabled(!model.hasConsent(drive))
        } label: { Image(systemName: "ellipsis.circle") }
            .menuStyle(.borderlessButton).menuIndicator(.hidden).fixedSize()
            .accessibilityLabel("More options for \(drive.name)")
    }
}

struct ConsentView: View {
    let pending: PendingConsent
    @ObservedObject var model: AppModel

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Label("Enable writing on “\(pending.drive.name)” (\(pending.drive.size))?", systemImage: "exclamationmark.triangle.fill")
                .font(.headline).fixedSize(horizontal: false, vertical: true)
            Text("This is experimental software. Writing to a physical drive has not been widely tested.")
            VStack(alignment: .leading, spacing: 4) {
                Text("• If the drive is unplugged, the Mac sleeps or crashes, or a write is interrupted, the drive can be left damaged. The Mac has no repair tool for this; you would need Windows (chkdsk).")
                Text("• While writing is on, the drive is marked “in use”. If you don't eject it here first, it opens read-only next time and Windows will ask to scan it.")
                Text("• macOS adds hidden files such as .DS_Store to the drive.")
            }
            Text("Only continue if everything on this drive is backed up somewhere else.").fontWeight(.semibold)
            Text(pending.uuid == nil ? "This drive has no unique ID, so you will be asked every time." : "You will only be asked once for this drive.")
                .font(.caption).foregroundStyle(.secondary)
            HStack {
                Button("Cancel") { model.cancelConsent() }.keyboardShortcut(.defaultAction)
                Button("Enable writing on this drive") { Task { await model.acceptConsent() } }
            }
        }
        .fixedSize(horizontal: false, vertical: true)
    }
}
