// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

// Everything that talks to the compatibility harness (Tools/webdav-test/nbctl.sh) lives here.
// When the FSKit extension can be used, this one type is what gets replaced.

struct Drive: Identifiable, Equatable {
    let id: String        // "image" or "disk7s2"
    let kind: String      // "image" | "device"
    let name: String
    let size: String
    let node: String      // "/dev/disk7s2" or "-"
    var isImage: Bool { kind == "image" }
}

struct SessionInfo: Equatable {
    var state: String     // starting | running | stale
    var kind: String
    var id: String
    var label: String
    var mode: String      // rw | ro
    var mounted: Bool
    var mountpoint: String
    var safe = "unknown"  // safe | busy | error | unknown: safe = nothing pending and the volume is marked clean
    var space: Space?     // nil if the helper did not say
}

/// Free and total bytes of the open volume, as of the last moment it was idle.
struct Space: Equatable {
    var free: Int64
    var total: Int64
    init?(free: String?, total: String?) {
        guard let f = Int64(free ?? ""), let t = Int64(total ?? ""), t > 0, f >= 0, f <= t else { return nil }
        self.free = f; self.total = t
    }
    var used: Double { Double(total - free) / Double(total) }
    var text: String { "\(free.formatted(.byteCount(style: .file))) free of \(total.formatted(.byteCount(style: .file)))" }
}

struct StartInfo: Equatable {
    var mode: String       // granted
    var requested: String
    var reason: String     // empty unless the engine refused read/write
    var label: String
}

enum StopOutcome: Equatable {
    case stopped(engineOK: Bool, remountFailed: Bool, problems: Bool)
    case none
    case busy                       // exit 2: files still open
    case stillShuttingDown          // exit 3
    case failed(String)
}

struct BackendError: Error, Equatable {
    var summary: String   // plain language
    var details: String   // raw helper output
}

enum Parse {
    /// key=value lines. Splits on the FIRST "="; an empty value ("reason=") is "" (an old applet bug choked on it).
    static func kv(_ text: String) -> [String: String] {
        var d: [String: String] = [:]
        for line in text.split(separator: "\n", omittingEmptySubsequences: true) {
            guard let eq = line.firstIndex(of: "=") else { continue }
            let k = String(line[..<eq])
            guard !k.isEmpty, !k.contains(" ") else { continue }
            if d[k] == nil { d[k] = String(line[line.index(after: eq)...]) }
        }
        return d
    }

    /// id<TAB>kind<TAB>name<TAB>size<TAB>node; malformed lines are skipped.
    static func drives(_ text: String) -> [Drive] {
        text.split(separator: "\n").compactMap { line in
            let f = line.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
            guard f.count == 5, !f[0].isEmpty, f[1] == "image" || f[1] == "device" else { return nil }
            return Drive(id: f[0], kind: f[1], name: f[2].isEmpty ? "Untitled" : f[2], size: f[3], node: f[4])
        }
    }

    /// nil for state=none (or unparseable).
    static func status(_ text: String) -> SessionInfo? {
        let d = kv(text)
        guard let st = d["state"], st != "none" else { return nil }
        return SessionInfo(state: st, kind: d["kind"] ?? "", id: d["id"] ?? "", label: d["label"] ?? "",
                           mode: d["mode"] ?? "", mounted: d["mounted"] == "1", mountpoint: d["mountpoint"] ?? "",
                           safe: ["safe", "busy", "error"].contains(d["safe"] ?? "") ? d["safe"]! : "unknown",
                           space: Space(free: d["free"], total: d["total"]))
    }

    /// What the person can do about a refused read/write mount, from the engine's reason. nil = nothing specific to add.
    static func readOnlyAdvice(_ reason: String) -> String? {
        if reason.contains("hibernated") {
            return "Connect the drive to the Windows PC, choose Restart (not Shut down), then use Safely Remove. Turning off Fast Startup stops this happening again."
        }
        if reason.contains("dirty flag") || reason.contains("journal") {
            return "Connect the drive to a Windows PC and run chkdsk X: /f (X is the drive letter), then use Safely Remove."
        }
        if reason.contains("not writable") { return "Check whether the drive has a write-protect switch, then mount it again." }
        return nil
    }

    static func start(_ text: String) -> StartInfo? {
        let d = kv(text)
        guard let m = d["mode"], m == "rw" || m == "ro" else { return nil }
        return StartInfo(mode: m, requested: d["requested"] ?? "", reason: d["reason"] ?? "", label: d["label"] ?? "")
    }

    /// exit code + stdout of `stop`.
    static func stop(code: Int32, out: String, err: String) -> StopOutcome {
        let d = kv(out)
        if code == 2 || d["result"] == "busy" { return .busy }
        if code == 3 || d["result"] == "timeout" { return .stillShuttingDown }
        if code == 0, d["result"] == "none" { return .none }
        if code == 0, d["result"] == "stopped" {
            return .stopped(engineOK: d["engine"] != "failed", remountFailed: d["remount"] == "failed", problems: d["verdict"] == "problems")
        }
        return .failed(err.isEmpty ? out : err)
    }

    /// Plain-language reading of a failed `start`.
    static func startError(_ raw: String) -> BackendError {
        if raw.contains("Authorization was cancelled or denied") {
            return BackendError(summary: "Permission was not given, so the drive was not opened. Try again and choose Allow.", details: raw)
        }
        if raw.contains("privacy protection blocked") {
            return BackendError(summary: "macOS privacy protection blocked access to the drive. Open System Settings > Privacy & Security > Full Disk Access, allow NoTFSBarrier, then quit and reopen it.", details: raw)
        }
        if raw.contains("Only one session at a time") {
            return BackendError(summary: "Another drive is already open. Eject it first.", details: raw)
        }
        if raw.contains("Could not unmount macOS's own mount") {
            return BackendError(summary: "macOS could not release the drive, probably because files on it are open. Close them and try again.", details: raw)
        }
        return BackendError(summary: "The drive could not be opened.", details: raw)
    }
}

struct Backend {
    let script: URL
    var extraEnv: [String: String] = [:]

    /// Info.plist `NBHarnessRoot` (the folder holding nbctl.sh), else Resources/harness.
    static func locate(bundle: Bundle = .main) -> Backend? {
        var dirs: [URL] = []
        if let p = bundle.object(forInfoDictionaryKey: "NBHarnessRoot") as? String, !p.isEmpty { dirs.append(URL(fileURLWithPath: p)) }
        if let r = bundle.resourceURL { dirs.append(r.appendingPathComponent("harness")) }
        for d in dirs {
            let s = d.appendingPathComponent("nbctl.sh")
            if FileManager.default.isExecutableFile(atPath: s.path) { return Backend(script: s) }
        }
        return nil
    }

    // MARK: process plumbing (never on the main actor)

    static func run(_ exe: String, _ args: [String], env: [String: String] = [:]) async -> (code: Int32, out: String, err: String) {
        await withCheckedContinuation { cont in
            DispatchQueue.global(qos: .userInitiated).async {
                let p = Process()
                p.executableURL = URL(fileURLWithPath: exe)
                p.arguments = args
                // test and shell-startup knobs must not leak in from the app's own environment
                let base = ProcessInfo.processInfo.environment.filter { !$0.key.hasPrefix("NBCTL_") && $0.key != "BASH_ENV" && $0.key != "ENV" }
                p.environment = base.merging(env) { _, new in new }
                let o = Pipe(), e = Pipe()
                p.standardOutput = o; p.standardError = e; p.standardInput = FileHandle.nullDevice
                do { try p.run() } catch {
                    cont.resume(returning: (127, "", "could not run \(exe): \(error.localizedDescription)")); return
                }
                var eData = Data()
                let g = DispatchGroup()
                g.enter()
                DispatchQueue.global().async { eData = e.fileHandleForReading.readDataToEndOfFile(); g.leave() }
                let oData = o.fileHandleForReading.readDataToEndOfFile()
                g.wait(); p.waitUntilExit()
                cont.resume(returning: (p.terminationStatus, String(decoding: oData, as: UTF8.self), String(decoding: eData, as: UTF8.self)))
            }
        }
    }

    func nbctl(_ args: [String], env: [String: String] = [:]) async -> (code: Int32, out: String, err: String) {
        await Backend.run("/bin/bash", [script.path] + args, env: extraEnv.merging(env) { _, new in new })
    }

    private func fail(_ summary: String, _ r: (code: Int32, out: String, err: String)) -> BackendError {
        BackendError(summary: summary, details: [r.err, r.out].map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }.filter { !$0.isEmpty }.joined(separator: "\n"))
    }

    // MARK: operations

    func list() async throws -> [Drive] {
        let r = await nbctl(["list"])
        guard r.code == 0 else { throw fail("Could not look for drives.", r) }
        return Parse.drives(r.out)
    }

    func status() async throws -> SessionInfo? {
        let r = await nbctl(["status"])
        guard r.code == 0 else { throw fail("Could not check the current drive session.", r) }
        return Parse.status(r.out)
    }

    /// Blocks through the macOS authorization dialog; can take minutes.
    func start(id: String, mode: String) async throws -> StartInfo {
        let r = await nbctl(["start", id, mode])
        guard r.code == 0 else { throw Parse.startError(r.err + r.out) }
        guard let s = Parse.start(r.out) else { throw fail("The drive opened but the helper's answer was not understood.", r) }
        return s
    }

    /// Mounts the running session; opens Finder unless NBCTL_NO_OPEN is set. Idempotent. Returns the mount point.
    func mount() async throws -> String {
        let r = await nbctl(["mount"])
        guard r.code == 0 else { throw fail("The drive could not be shown in Finder.", r) }
        return Parse.kv(r.out)["mountpoint"] ?? ""
    }

    func stop() async -> StopOutcome {
        let r = await nbctl(["stop"])
        return Parse.stop(code: r.code, out: r.out, err: r.err)
    }

    /// VolumeUUID via `diskutil info -plist` (read-only). nil if absent: such a drive is never remembered.
    static func volumeUUID(node: String) async -> String? {
        guard node.hasPrefix("/dev/disk") else { return nil }
        let r = await run("/usr/sbin/diskutil", ["info", "-plist", node])
        guard r.code == 0, let plist = try? PropertyListSerialization.propertyList(from: Data(r.out.utf8), format: nil) as? [String: Any],
              let u = plist["VolumeUUID"] as? String, !u.isEmpty else { return nil }
        return u
    }
}

/// Remembered "writing enabled" consent, keyed by volume UUID only.
struct ConsentStore {
    var defaults: UserDefaults = .standard
    static let key = "rwConsentVolumeUUIDs"
    private var set: [String] { defaults.stringArray(forKey: Self.key) ?? [] }
    func isAccepted(_ uuid: String?) -> Bool { uuid.map { set.contains($0) } ?? false }
    func accept(_ uuid: String?) { if let u = uuid, !set.contains(u) { defaults.set(set + [u], forKey: Self.key) } }
    func forget(_ uuid: String?) { if let u = uuid { defaults.set(set.filter { $0 != u }, forKey: Self.key) } }
}
