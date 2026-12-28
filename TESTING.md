# Testing

This document is for contributors and for anyone who wants to check a build before using it.

## The rule

Automated tests only ever use disposable image files. They never open anything under `/dev`, never need `sudo`, and never touch a drive. Images are made with `mkntfs` (built by `scripts/build-engine.sh`) and live under `build/`. A test, script or change that would open a real device is not acceptable. Real-drive testing is manual, and the author does it with a spare drive (see the [checklist](#manual-checklist-for-a-real-drive)).

All commands are run from the repository root. The build output, images and logs go to `build/`, which is git-ignored.

## Requirements

The same as for building the app (see [README.md](README.md)): Xcode (clang), `/usr/bin/python3`, and the engine built by `scripts/build-engine.sh`. Each script builds the engine first if needed.

## Suites

| Suite | Command | Covers |
|---|---|---|
| Engine tests | `scripts/test-engine.sh` | The engine bridge and libntfs-3g, through the C API, on images. |
| Fuzzing | `scripts/fuzz-engine.sh [iterations] [base-seed]` | Mutated images through probe, mount, read and write. |
| WebDAV server self-test | `/usr/bin/python3 Tools/webdav-test/selftest.py` | Protocol, security limits, idle/safe status, shutdown. |
| App self-test | `build/NoTFSBarrier.app/Contents/MacOS/NoTFSBarrier --selftest` | The app's parsing and state handling against a real helper session on the test image. |
| Engine benchmark | `scripts/bench-engine.sh [variant] [workload]` | Device round trips with a modelled disk. |
| WebDAV benchmark | `scripts/bench-webdav.sh` | cp, ls, find and rm through a real macOS WebDAV mount of an image. |
| Mount demo | `scripts/test-mount.sh [image]` | Mounts an image in Finder through the server. A manual aid, not a pass/fail test. |

### Engine tests: `scripts/test-engine.sh`

```sh
scripts/test-engine.sh
NB_SKIP_LARGE=1 scripts/test-engine.sh
NB_ONLY=rename scripts/test-engine.sh
```

- It builds the bridge and the tests with UBSan and, where the host allows it, AddressSanitizer. On a host where AddressSanitizer hangs (the script checks with a small probe program; the author saw this with Xcode 26 and macOS 26), it prints a note and uses UBSan together with Guard Malloc instead. libntfs-3g itself is not sanitized. Only the bridge and the tests are.
- `NB_SKIP_LARGE=1` skips the test of a file larger than 4 GiB (it uses a 6 GiB sparse image).
- `NB_ONLY=<text>` runs only the scenarios whose name contains the text, for example `NB_ONLY=hibernation`.
- Every scenario runs twice, with a sector size of 512 and of 4096.
- The suite covers: probing and mounting, rejecting non-NTFS data, create/write/read with checksums, random overwrite and truncate, sparse files, Unicode and forbidden names, case handling (including names that differ only by case), a 20,000-entry directory, rename, stale references, disk full, failure injection, remount cycles, metadata files hidden, hard links, flags and times, the in-use marker, hibernation checks, unsafe states opening read-only with zero device writes, a crafted index loop, the block cache against a model, deferred metadata, and quiesce.
- After the scenarios, it runs the same workload with the cache compiled in and compiled out. The device bytes must be identical. Then `ntfsfix -n` and `ntfsresize -i -f` check the result images.
- Expected output ends with a `SUMMARY:` line. On the author's machine, with `NB_SKIP_LARGE=1`: 52 scenario runs, 0 failed, 2 skipped, 47,835 checks, 0 failures, in about 1 minute. The full run was not timed for this document.
- Disk space: about 1.3 GB of image files stay in `build/test-images` after a run with `NB_SKIP_LARGE=1`. The full run adds a 6 GiB sparse image. Its real disk use was not measured. Delete `build/test-images` to reclaim space.

### Fuzzing: `scripts/fuzz-engine.sh`

```sh
scripts/fuzz-engine.sh              # 300 iterations, seed 1
scripts/fuzz-engine.sh 1000 1       # more iterations
scripts/fuzz-engine.sh 1 1234       # re-run one seed
FUZZ_OP=indx-loop scripts/fuzz-engine.sh
```

- Fuzzing is not part of `test-engine.sh`.
- Each iteration mutates an image (random bytes and structured changes) and runs probe, a read-only mount, a read/write mount and file operations. Each iteration has a hang limit (20 seconds by default, `FUZZ_ALARM=<s>`).
- `FUZZ_OP=<name>` forces one structured mutation. The names are `indx-loop`, `indx-flags`, `indx-entry`, `indx-hdr`, `index-root`, `attr`, `runlist`, `attrlist`, `mftrec` and `indx-ref`.
- `FUZZ_NOFORK=1` runs in one process, for use in a debugger.
- A failing seed keeps its mutated image and log under `build/fuzz/`.
- It uses the same sanitizer choice as `test-engine.sh`.
- `NB_FUZZ_LIB=<path to libntfs-3g.a>` links another library build, for negative controls.
- The last line is `FUZZ SUMMARY: N iterations, 0 failures, ...`. 30 iterations took about 5 seconds here. 300 iterations were not timed for this document.

### WebDAV server self-test

```sh
/usr/bin/python3 Tools/webdav-test/selftest.py
```

It makes a fresh image under `build/webdav`, starts the server on a loopback port (8790 by default, `--port N` to change), and exercises every WebDAV method, the security limits (password, framing, limits, XML rejection), the idle-safe status and clean shutdown. It then runs `ntfsfix -n` and re-reads the image through the engine to compare the tree and checksums. The output ends with `ALL PASSED`. It took about 50 seconds here, with 281 checks.

Optional environment: `NB_SELFTEST_OUT=/abs/dir` (scratch folder) and `NB_SELFTEST_LIB=/abs/libntfsbridge.dylib`. Use these if a real session is open, so the test does not share `build/webdav`. It needs `build/webdav/libntfsbridge.dylib` and does not build it. On a fresh checkout, run `Tools/webdav-test/nbctl.sh list` once first. That builds the engine library and a test image, and mounts nothing.

### App self-test

```sh
build/NoTFSBarrier.app/Contents/MacOS/NoTFSBarrier --selftest
```

It runs headless. It checks the parsers and the consent store. It then runs read/write, read-only, busy-eject, adopt-session and stale-session flows against the helper, using only the safe test image in `build/selftest-work`. It mounts that image through macOS's WebDAV client, so a mount may appear briefly. The output ends with `ALL CHECKS PASSED` or a count of failures. Build the app first with `scripts/build-app-local.sh`. Do not run it while a real drive is open, because only one session is allowed at a time. It was not run for this document, so its runtime is not stated. It may leave small `ntfsbridge.selftest.*.plist` files in `~/Library/Preferences`. You can delete them.

### Benchmarks

```sh
scripts/bench-engine.sh                  # variant "after" (the bridge as it is)
scripts/bench-engine.sh before           # same source with the caches compiled out
scripts/bench-engine.sh /path/to/other-ntfsbridge.c
scripts/bench-webdav.sh [--only abc] [--keep] [--port N]
```

- `bench-engine.sh` uses simulated latency (an 8 ms seek, 150 MB/s, 20 ms per sync). Nothing sleeps. Environment: `NB_BENCH_SECTOR`, `NB_BENCH_SEEK_MS`, `NB_BENCH_BIG_GIB` (default 256, a sparse image), `NB_BENCH_TRACE`. Everything stays under `build/bench`.
- `bench-webdav.sh` uses its own image (2 GiB sparse, plus about 300 MiB of source data), port 18765 and mount point under `build/perf`. It mounts through `mount_webdav`. It never touches `build/webdav` or a device. Its numbers are for comparing changes, not for predicting real-drive speed.
- Neither benchmark was timed for this document.

### Mount demo: `scripts/test-mount.sh`

```sh
scripts/test-mount.sh                  # makes build/webdav/test.img (512 MiB), mounts it, opens Finder
scripts/test-mount.sh path/to.img --ro
```

Ctrl-C unmounts and shuts the server down, then runs `ntfsfix -n` on the image. This script starts the server without a password. Use it with images only. See [Tools/webdav-test/README.md](Tools/webdav-test/README.md).

## Manual checklist for a real drive

Use a spare drive first. Back up anything on it. Do this on the build you plan to rely on. The automated tests do not cover real hardware.

1. Prepare an NTFS drive on Windows. Do a full shutdown of the PC (Fast Startup off). Safely Remove the drive.
2. Plug it into the Mac. Open `build/NoTFSBarrier.app`. Check that the drive is listed with the right name and size.
3. **Mount Read-only.** Check that the drive opens in Finder, and that a write is refused. Eject.
4. **Mount** (read/write). Read the warning. Allow it. Answer the macOS authorization dialog. Check that the status line becomes read/write.
5. Copy a file of about 1 GiB to the drive, and a folder with many small files. After each copy, check the checksum of the files on the Mac side (`shasum -a 256`).
6. Rename, move and delete files and folders. Create a folder with a long name and a name with non-ASCII characters.
7. Wait about 10 seconds with no activity. Check that the status line says it is idle and safe to unplug. Start another copy. Check that the status line goes to "In use".
8. **Eject.** Check that macOS re-mounts its own read-only mount, and that the files are there.
9. Unplug and plug in to Windows. Check that Windows does not ask to scan the drive. Run `chkdsk` (read-only check, without `/f`) if you want certainty. Check the files and their checksums.
10. Test a drive that Windows left with Fast Startup on. Check that it opens read-only with the reason "the volume is hibernated or has Windows Fast Startup metadata".
11. Test a dirty drive (on a spare drive, unplug it from Windows without Safely Remove while it is not busy). Check that it opens read-only with a dirty-flag reason.
12. Try to eject while a file is open. Check that eject says files are still open, and that the drive stays safe.
13. Try Cancel in the authorization dialog. Check the message.
14. Try a second drive while the first is open. Check that the app says only one drive can be open.
15. Unplug the drive while idle and then while copying. Compare the app's message with what Windows `chkdsk` reports. Only do this on a drive you can afford to lose.

## Known gaps

- **The FSKit extension has never been run.** None of its code path is tested on a real Mac. No automated test covers `FSExtension/`. It is only compiled.
- **A real cable pull has not been tested.** Unplug is tested by simulation (failure injection in the engine tests, and the idle/quiesce logic). The behavior of real drives and bridge chips is not known. Drive write caches differ.
- **macOS's WebDAV client cache.** The tests cannot show whether its cache has been flushed when the status turns to idle.
- **macOS versions.** Only macOS 26 on Apple silicon has been used. The deployment target is 15.4. Nothing between has been tested.
- **AddressSanitizer.** On the author's host it hangs, so the engine tests and fuzzing run with UBSan and Guard Malloc instead. Guard Malloc is slower and catches fewer bug types. On a host where AddressSanitizer works, the scripts use it. libntfs-3g is never sanitized.
- **Fuzzing is bounded.** It does not prove the parser is safe.
- **The app's drive list and authorization flow** are not covered by automatic tests with a real device, because tests may not open devices. The `--selftest` uses the image path.
- **Whole-disk (partitionless) NTFS, BitLocker, and large drives** have not been tested.
