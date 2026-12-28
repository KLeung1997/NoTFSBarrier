// SPDX-License-Identifier: GPL-2.0-or-later
import SwiftUI
import AppKit

/// The one session the harness allows.
struct ActiveSession: Equatable {
    enum Phase: Equatable { case opening, mounted, ejecting, stale }
    var driveID: String
    var name: String
    var phase: Phase
    var granted: String = ""        // rw | ro (once known)
    var requested: String = ""
    var reason: String = ""         // why the engine refused rw
    var mountpoint: String = ""
    var slow = false                // opening for > 10 s
    var safe = "unknown"            // safe | busy | error | unknown (rw only; from the helper's status)
    var space: Space?
}

struct RowMessage: Equatable {
    var text: String
    var details: String = ""
    var canRetryEject = false
}

struct PendingConsent: Equatable { var drive: Drive; var uuid: String? }

@MainActor
final class AppModel: ObservableObject {
    static let shared = AppModel(backend: Backend.locate())

    @Published var drives: [Drive] = []
    @Published var uuids: [String: String] = [:]          // drive id -> VolumeUUID
    @Published var active: ActiveSession?
    @Published var messages: [String: RowMessage] = [:]   // by drive id
    @Published var notice: RowMessage?                    // panel-level (unclean shutdown etc.)
    @Published var pendingConsent: PendingConsent?
    @Published var showTestImage = false
    @Published var listError: RowMessage?
    @Published var loaded = false

    let backend: Backend?
    var consent = ConsentStore()
    private(set) var panelVisible = false
    private var pollTask: Task<Void, Never>?
    private var observers: [NSObjectProtocol] = []
    private var inFlight = 0                              // helper start/stop commands this instance is running
    private var ejectTask: Task<StopOutcome, Never>?      // one eject at a time; later callers share its result
    private static let changedText = "The connected drives changed. Check the list and try again."

    init(backend: Backend?) { self.backend = backend }

    // MARK: derived

    var iconName: String {
        guard let a = active else { return "externaldrive" }
        switch a.phase {
        case .opening, .ejecting: return "arrow.triangle.2.circlepath"
        case .stale: return "externaldrive.badge.exclamationmark"
        case .mounted:   // the checkmark means "safe to unplug now"; a plain filled drive means writing is pending
            if a.granted != "rw" { return "externaldrive.fill.badge.minus" }
            return a.safe == "safe" ? "externaldrive.fill.badge.checkmark" : "externaldrive.fill"
        }
    }
    var iconLabel: String {
        guard let a = active else { return "NoTFSBarrier, no drive open" }
        switch a.phase {
        case .opening: return "NoTFSBarrier, opening \(a.name)"
        case .ejecting: return "NoTFSBarrier, ejecting \(a.name)"
        case .stale: return "NoTFSBarrier, a drive needs to be ejected"
        case .mounted: return "NoTFSBarrier, \(a.name) open, \(a.granted == "rw" ? (a.safe == "safe" ? "idle, safe to unplug" : "in use, do not unplug") : "read-only")"
        }
    }

    /// Drives to show; the open session is always shown even if its drive vanished from the list.
    var visibleRows: [Drive] {
        var rows = drives.filter { showTestImage || !$0.isImage || active?.driveID == $0.id }
        if let a = active, !rows.contains(where: { $0.id == a.driveID }) {
            rows.append(Drive(id: a.driveID, kind: a.driveID == "image" ? "image" : "device", name: a.name, size: "", node: "-"))
        }
        return rows
    }

    // MARK: lifecycle

    func start() {
        guard backend != nil else { return }
        let nc = NSWorkspace.shared.notificationCenter
        for n in [NSWorkspace.didMountNotification, NSWorkspace.didUnmountNotification, NSWorkspace.didRenameVolumeNotification] {
            observers.append(nc.addObserver(forName: n, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor in self?.refreshSoon() }
            })
        }
        Task { await refresh() }
        // Light watch while a drive is open: keeps "safe to unplug" current and notices a pulled drive.
        Task { [weak self] in
            while true {
                try? await Task.sleep(nanoseconds: 1_000_000_000)
                guard let self, self.active != nil, self.inFlight == 0 else { continue }
                await self.syncSession()
                await self.checkRemoved()
            }
        }
    }

    /// The open drive's device node is gone: it was unplugged. Close the session and say honestly how it went.
    private func checkRemoved() async {
        guard let b = backend, let a = active, a.phase == .mounted, a.driveID != "image", inFlight == 0,
              !FileManager.default.fileExists(atPath: "/dev/\(a.driveID)") else { return }
        // ask again now: the server says "busy" before any write starts, so this is never optimistic
        let info = (try? await b.status()) ?? nil
        let safe = a.granted != "rw" || info?.safe == "safe"
        guard active == a || active?.driveID == a.driveID, inFlight == 0 else { return }
        let r = await eject()
        switch r {
        case .stopped, .none:
            notice = RowMessage(text: safe ? "\"\(a.name)\" was unplugged while idle: the drive is consistent. A copy still running in Finder at that moment was not saved."
                : "\"\(a.name)\" was unplugged while in use. Files being copied may be incomplete, and the drive may open read-only until Windows' chkdsk has checked it.")
        default: break   // could not close the session: the row keeps its message and Retry
        }
    }

    func setPanelVisible(_ v: Bool) {
        guard v != panelVisible else { return }
        panelVisible = v
        pollTask?.cancel(); pollTask = nil
        if !v { pendingConsent = nil }   // a question about a drive must not outlive the panel that asked it
        guard v else { return }
        if NSEvent.modifierFlags.contains(.option) { showTestImage = true }
        Task { await refresh() }
        pollTask = Task { [weak self] in
            while !Task.isCancelled {
                try? await Task.sleep(nanoseconds: 5_000_000_000)
                if Task.isCancelled { return }
                await self?.refresh()
            }
        }
    }

    private var refreshPending = false
    private func refreshSoon() {
        guard !refreshPending else { return }
        refreshPending = true
        Task { try? await Task.sleep(nanoseconds: 700_000_000); refreshPending = false; await refresh() }
    }

    // MARK: reading state

    func refresh() async {
        guard let b = backend else { return }
        do {
            let list = try await b.list()
            var u: [String: String] = [:]
            for d in list where !d.isImage { if let id = await Backend.volumeUUID(node: d.node) { u[d.id] = id } }
            if list != drives { drives = list; pendingConsent = nil }
            if u != uuids { uuids = u }
            listError = nil
        } catch let e as BackendError {
            listError = RowMessage(text: e.summary, details: e.details)
        } catch {}
        await syncSession()
        loaded = true
    }

    /// Make `active` match what the helper says, unless this instance is in the middle of a start or stop.
    /// Picks up a session left by a previous run, and notices one that ended or died on its own.
    func syncSession() async {
        guard let b = backend, inFlight == 0 else { return }
        let s: SessionInfo?
        do { s = try await b.status() } catch { return }
        guard inFlight == 0 else { return }
        guard let s else {
            if let a = active {
                active = nil
                messages[a.driveID] = RowMessage(text: "\"\(a.name)\" is no longer open. If it was unplugged without Eject, it may open read-only next time.")
            }
            return
        }
        let phase: ActiveSession.Phase = s.state == "stale" ? .stale : (s.state == "starting" ? .opening : .mounted)
        var a = (active?.driveID == s.id ? active : nil)
            ?? ActiveSession(driveID: s.id, name: s.label, phase: phase, granted: s.mode, requested: s.mode)
        a.phase = phase
        if !s.mode.isEmpty { a.granted = s.mode }
        if !s.mountpoint.isEmpty { a.mountpoint = s.mountpoint }
        a.safe = s.safe
        a.space = s.space
        if a != active { active = a }
    }

    func adoptExisting() async { await syncSession() }

    // MARK: mount

    func requestMount(_ d: Drive, readOnly: Bool) async {
        guard active == nil, backend != nil else { return }
        messages[d.id] = nil
        var uuid: String?
        if !d.isImage {
            // diskNsM numbers are reused: the row must still be the drive it was built from
            uuid = await Backend.volumeUUID(node: d.node)
            guard active == nil else { return }
            guard uuid == uuids[d.id], drives.contains(d) else { return await driveChanged(d) }
            if !readOnly && !consent.isAccepted(uuid) { pendingConsent = PendingConsent(drive: d, uuid: uuid); return }
        }
        await mount(d, readOnly: readOnly)
    }

    func acceptConsent() async {
        guard let p = pendingConsent else { return }
        pendingConsent = nil
        let now = await Backend.volumeUUID(node: p.drive.node)
        guard active == nil else { return }
        guard now == p.uuid, drives.contains(p.drive) else { return await driveChanged(p.drive) }
        consent.accept(p.uuid)
        await mount(p.drive, readOnly: false)
    }

    private func driveChanged(_ d: Drive) async {
        await refresh()
        messages[d.id] = RowMessage(text: Self.changedText)
        if !drives.contains(where: { $0.id == d.id }) { notice = RowMessage(text: Self.changedText) }
    }

    func cancelConsent() { pendingConsent = nil }

    func forgetConsent(_ d: Drive) { consent.forget(uuids[d.id]); objectWillChange.send() }
    func hasConsent(_ d: Drive) -> Bool { consent.isAccepted(uuids[d.id]) }

    func mount(_ d: Drive, readOnly: Bool) async {
        guard let b = backend, active == nil else { return }
        let want = readOnly ? "ro" : "rw"
        active = ActiveSession(driveID: d.id, name: d.name, phase: .opening, requested: want)
        inFlight += 1
        let slow = Task { [weak self] in
            try? await Task.sleep(nanoseconds: 10_000_000_000)
            if !Task.isCancelled { self?.active?.slow = true }
        }
        do {
            let s = try await b.start(id: d.id, mode: want)
            active?.granted = s.mode; active?.reason = s.reason
            do {
                let mp = try await b.mount()
                active?.mountpoint = mp; active?.phase = .mounted
            } catch let e as BackendError {
                _ = await eject()
                if active != nil {   // could not close: Eject stays available
                    active?.phase = .mounted
                    messages[d.id] = RowMessage(text: e.summary + " The drive is still open: eject it.", details: e.details, canRetryEject: true)
                }
                else { messages[d.id] = RowMessage(text: e.summary + " The drive was closed again.", details: e.details) }
            }
        } catch let e as BackendError {
            active = nil
            messages[d.id] = RowMessage(text: e.summary, details: e.details)
        } catch { active = nil }
        slow.cancel()
        inFlight -= 1
        await syncSession()   // e.g. "only one session": show the one that exists so it can be ejected
    }

    func open(_ d: Drive) async {
        guard let b = backend, let a = active, a.driveID == d.id else { return }
        do { active?.mountpoint = try await b.mount(); active?.phase = .mounted }
        catch let e as BackendError { messages[d.id] = RowMessage(text: e.summary, details: e.details) } catch {}
    }

    // MARK: eject

    @discardableResult
    func eject() async -> StopOutcome {
        if let t = ejectTask { return await t.value }   // two overlapping stops would misreport the shutdown
        let t = Task { await self.doEject() }
        ejectTask = t
        let r = await t.value
        ejectTask = nil
        return r
    }

    private func doEject() async -> StopOutcome {
        guard let b = backend else { return .none }
        inFlight += 1
        let id = active?.driveID ?? "", prev = active?.phase ?? .mounted, name = active?.name ?? "the drive"
        active?.phase = .ejecting
        messages[id] = nil
        let r = await b.stop()
        inFlight -= 1
        switch r {
        case .none:
            active = nil
        case .stopped(let engineOK, let remountFailed, let problems):
            active = nil
            var t: [String] = []
            if !engineOK { t.append("\"\(name)\" was not shut down cleanly. It will open read-only next time, and Windows may ask to scan it.") }
            if remountFailed { t.append("macOS could not re-open the drive. Unplug and reconnect it, or use Disk Utility > Mount.") }
            if problems { t.append("The consistency check reported problems. Run Windows' chkdsk on this drive.") }
            if !t.isEmpty { notice = RowMessage(text: t.joined(separator: "\n")) }
        case .busy:
            active?.phase = prev == .ejecting ? .mounted : prev
            messages[id] = RowMessage(text: "Some files on \"\(name)\" are still open. Close any apps and Finder windows using it, then try again.", canRetryEject: true)
        case .stillShuttingDown:
            active?.phase = prev == .ejecting ? .mounted : prev
            messages[id] = RowMessage(text: "\"\(name)\" is still shutting down. Wait a moment, then try again.", canRetryEject: true)
        case .failed(let raw):
            active?.phase = prev == .ejecting ? .mounted : prev
            messages[id] = RowMessage(text: "Could not eject \"\(name)\".", details: raw, canRetryEject: true)
        }
        await refresh()
        return r
    }
}
