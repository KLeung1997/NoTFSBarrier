// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

/// Headless checks: `NoTFSBarrier --selftest`. Uses only the safe test image in a scratch workdir under build/.
@MainActor
enum SelfTest {
    static var failures = 0
    static func check(_ name: String, _ ok: @autoclosure () -> Bool, _ note: String = "") {
        let r = ok()
        if !r { failures += 1 }
        print("\(r ? "PASS" : "FAIL")  \(name)\(r || note.isEmpty ? "" : "  [\(note)]")")
    }

    static func run() async -> Bool {
        parsing()
        consent()
        guard let be = Backend.locate() else { check("harness located (Info.plist NBHarnessRoot)", false); return false }
        check("harness located (Info.plist NBHarnessRoot)", true)
        let root = be.script.deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let work = root.appendingPathComponent("build/selftest-work").path
        try? FileManager.default.removeItem(atPath: work)
        defer { try? FileManager.default.removeItem(atPath: work) }
        let backend = Backend(script: be.script, extraEnv: ["NBCTL_WORKDIR_FOR_TEST": work, "NBCTL_NO_OPEN": "1"])
        await flows(backend, work: work)
        print(failures == 0 ? "ALL CHECKS PASSED" : "\(failures) CHECK(S) FAILED")
        return failures == 0
    }

    // MARK: pure parsing

    static func parsing() {
        let kv = Parse.kv("mode=ro\nrequested=rw\nreason=\nlabel=My Drive\nweird=a=b\n\nnoequals\n")
        check("kv: empty value is empty string", kv["reason"] == "")
        check("kv: value with spaces and '='", kv["label"] == "My Drive" && kv["weird"] == "a=b")
        check("kv: line without '=' ignored", kv["noequals"] == nil && kv.count == 5)
        check("start: granted rw, empty reason", Parse.start("mode=rw\nrequested=rw\nreason=\nlabel=NTFSBRIDGE\n") == StartInfo(mode: "rw", requested: "rw", reason: "", label: "NTFSBRIDGE"))
        check("start: refused rw has reason", Parse.start("mode=ro\nrequested=rw\nreason=volume is dirty\nlabel=X\n")?.reason == "volume is dirty")
        check("start: garbage -> nil", Parse.start("hello") == nil)
        let l = Parse.drives("image\timage\tNoTFSBarrier safe test image\t512.0 MB\t-\ndisk7s2\tdevice\tMy Passport\t2.0 TB\t/dev/disk7s2\nbad line\ndisk8s1\tdevice\t\t1.0 GB\t/dev/disk8s1\n")
        check("list: 3 valid rows, bad line skipped", l.count == 3 && l[1].name == "My Passport" && l[0].isImage)
        check("list: empty name becomes Untitled", l[2].name == "Untitled")
        check("list: empty output", Parse.drives("").isEmpty)
        check("status: none", Parse.status("state=none\n") == nil)
        let s = Parse.status("state=stale\nkind=device\nid=disk7s2\nlabel=\nmode=rw\nmounted=0\nmountpoint=/x/y\n")
        check("status: stale, empty label", s?.state == "stale" && s?.label == "" && s?.mounted == false && s?.id == "disk7s2")
        check("status: safe field parsed, unknown when absent or odd",
              Parse.status("state=running\nsafe=safe\n")?.safe == "safe" && Parse.status("state=running\nsafe=busy\n")?.safe == "busy"
              && Parse.status("state=running\n")?.safe == "unknown" && Parse.status("state=running\nsafe=yes\n")?.safe == "unknown")
        check("status: running mounted", Parse.status("state=running\nkind=image\nid=image\nlabel=NTFSBRIDGE\nmode=ro\nmounted=1\nmountpoint=/m\n")?.mounted == true)
        let sp = Parse.status("state=running\nfree=250\ntotal=1000\n")?.space
        check("status: free space parsed", sp?.free == 250 && sp?.total == 1000 && sp?.used == 0.75)
        check("status: absent or impossible free space is unknown", Parse.status("state=running\nfree=\ntotal=\n")?.space == nil
              && Parse.status("state=running\nfree=9\ntotal=5\n")?.space == nil && Parse.status("state=running\nfree=0\ntotal=0\n")?.space == nil)
        check("read-only advice: each refusal has a next step", Parse.readOnlyAdvice("the volume is hibernated or has Windows Fast Startup metadata")?.contains("Restart") == true
              && Parse.readOnlyAdvice("the volume's dirty flag is set")?.contains("chkdsk") == true
              && Parse.readOnlyAdvice("the NTFS journal is not clean (unsafe removal)")?.contains("chkdsk") == true && Parse.readOnlyAdvice("read-only was requested") == nil)
        check("stop: none", Parse.stop(code: 0, out: "result=none\n", err: "") == .none)
        check("stop: clean", Parse.stop(code: 0, out: "result=stopped\nengine=ok\nremount=na\nverdict=ok\nkind=image\n", err: "") == .stopped(engineOK: true, remountFailed: false, problems: false))
        check("stop: engine failed", Parse.stop(code: 0, out: "result=stopped\nengine=failed\nremount=failed\nverdict=problems\nkind=image\n", err: "") == .stopped(engineOK: false, remountFailed: true, problems: true))
        check("stop: busy (exit 2)", Parse.stop(code: 2, out: "result=busy\n", err: "Files on the drive are still open.") == .busy)
        check("stop: shutting down (exit 3)", Parse.stop(code: 3, out: "result=timeout\n", err: "x") == .stillShuttingDown)
        check("stop: other failure", Parse.stop(code: 1, out: "", err: "boom") == .failed("boom"))
        check("start error: authorization cancelled", Parse.startError("The server failed to start:\n\nAuthorization was cancelled or denied, so the drive was not opened.").summary.contains("Permission was not given"))
        check("start error: privacy protection", Parse.startError("macOS privacy protection blocked access to the drive, even through authopen.").summary.contains("Full Disk Access"))
        check("start error: keeps raw details", Parse.startError("raw text").details == "raw text")
    }

    static func consent() {
        let name = "ntfsbridge.selftest.\(ProcessInfo.processInfo.processIdentifier)"
        let d = UserDefaults(suiteName: name)!
        defer { d.removePersistentDomain(forName: name) }
        let c = ConsentStore(defaults: d)
        check("consent: unknown uuid not accepted", !c.isAccepted("AAA"))
        c.accept("AAA"); c.accept("AAA")
        check("consent: accepted and remembered once", c.isAccepted("AAA") && d.stringArray(forKey: ConsentStore.key) == ["AAA"])
        check("consent: other uuid unaffected", !c.isAccepted("BBB"))
        c.accept(nil)
        check("consent: nil uuid never remembered", !c.isAccepted(nil) && d.stringArray(forKey: ConsentStore.key) == ["AAA"])
        c.forget("AAA")
        check("consent: forget", !c.isAccepted("AAA"))
    }

    // MARK: against the safe test image

    static func writeRead(_ dir: String) -> Bool {
        let p = dir + "/selftest.txt"
        do { try "hello".write(toFile: p, atomically: false, encoding: .utf8); return try String(contentsOfFile: p, encoding: .utf8) == "hello" } catch { return false }
    }

    static func flows(_ be: Backend, work: String) async {
        let model = AppModel(backend: be)
        let defName = "ntfsbridge.selftest.flows.\(ProcessInfo.processInfo.processIdentifier)"
        model.consent = ConsentStore(defaults: UserDefaults(suiteName: defName)!)
        defer { UserDefaults(suiteName: defName)!.removePersistentDomain(forName: defName) }

        await model.refresh()
        check("list: backend lists the test image", model.drives.contains { $0.isImage }, "\(model.drives)")
        check("list: image hidden by default", !model.visibleRows.contains { $0.isImage })
        model.showTestImage = true
        check("list: image shown when toggle on", model.visibleRows.contains { $0.isImage })
        guard let img = model.drives.first(where: { $0.isImage }) else { return }

        // rw
        await model.mount(img, readOnly: false)
        check("rw: mounted read & write", model.active?.phase == .mounted && model.active?.granted == "rw", "\(String(describing: model.active))")
        let mp = model.active?.mountpoint ?? ""
        check("rw: write a file and read it back", !mp.isEmpty && writeRead(mp))
        let secret = ((try? String(contentsOfFile: work + "/run/token", encoding: .utf8)) ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        let mounts = await Backend.run("/sbin/mount", []).out, procs = await Backend.run("/bin/ps", ["axww", "-o", "command="]).out
        check("rw: session secret is not in the mount table or process list", secret.count >= 16 && mounts.contains(mp)
              && !mounts.contains(secret) && !procs.contains(secret))
        for _ in 0..<40 where model.active?.safe != "safe" { try? await Task.sleep(nanoseconds: 500_000_000); await model.syncSession() }
        check("rw: free space reported", (model.active?.space?.free ?? 0) > 0, "\(String(describing: model.active?.space))")
        check("rw: idle -> safe to unplug", model.active?.safe == "safe", "\(String(describing: model.active?.safe))")
        let r1 = await model.eject()
        check("rw: eject -> stopped, engine clean", r1 == .stopped(engineOK: true, remountFailed: false, problems: false), "\(r1)")
        let st1 = (try? await be.status()) ?? nil
        check("rw: model idle and helper status none", model.active == nil && st1 == nil)

        // ro
        await model.mount(img, readOnly: true)
        check("ro: mounted read-only", model.active?.granted == "ro" && model.active?.phase == .mounted, "\(String(describing: model.active))")
        let mp2 = model.active?.mountpoint ?? ""
        check("ro: write refused", !mp2.isEmpty && !writeRead(mp2))
        let r2 = await model.eject()
        check("ro: eject -> stopped", { if case .stopped = r2 { return true }; return false }(), "\(r2)")

        // busy
        await model.mount(img, readOnly: false)
        let mp3 = model.active?.mountpoint ?? ""
        let fh = FileHandle(forWritingAtPath: { FileManager.default.createFile(atPath: mp3 + "/held.txt", contents: Data()); return mp3 + "/held.txt" }())
        check("busy: file held open", fh != nil)
        let r3 = await model.eject()
        check("busy: eject reports busy and stays mounted", r3 == .busy && model.active?.phase == .mounted && model.messages["image"]?.canRetryEject == true, "\(r3)")
        try? fh?.close()
        let r4 = await model.eject()
        check("busy: retry after close succeeds", { if case .stopped = r4 { return true }; return false }(), "\(r4)")
        check("busy: idle afterwards", model.active == nil)

        // adopt an existing mounted session
        let started = try? await be.start(id: "image", mode: "rw")
        _ = try? await be.mount()
        check("adopt: session started outside the model", started?.mode == "rw")
        let m2 = AppModel(backend: be)
        await m2.adoptExisting()
        check("adopt: mounted rw session adopted", m2.active?.phase == .mounted && m2.active?.granted == "rw" && m2.active?.driveID == "image", "\(String(describing: m2.active))")
        _ = await m2.eject()
        check("adopt: eject adopted session", m2.active == nil)

        // adopt a stale session (server killed)
        _ = try? await be.start(id: "image", mode: "rw")
        _ = await Backend.run("/usr/bin/pkill", ["-9", "-f", work + "/run/token"])
        try? await Task.sleep(nanoseconds: 1_000_000_000)
        let m3 = AppModel(backend: be)
        await m3.adoptExisting()
        check("adopt: stale session adopted as stale", m3.active?.phase == .stale, "\(String(describing: m3.active))")
        let r5 = await m3.eject()
        check("adopt: stale cleaned up by eject", m3.active == nil && { if case .stopped = r5 { return true }; return false }(), "\(r5)")
        let st2 = (try? await be.status()) ?? nil
        check("final: helper status none", st2 == nil)
    }
}
