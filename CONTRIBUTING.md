# Contributing

Thanks for helping. This project handles people's data, so the rules below are strict. Keep changes small.

## Build and run

```sh
scripts/build-engine.sh
scripts/build-app-local.sh
open build/NoTFSBarrier.app
```

Read [ARCHITECTURE.md](ARCHITECTURE.md) first if you change the engine, the helper or the app.

## Before you open a pull request

Run the tests that your change touches, and say which ones you ran. See [TESTING.md](TESTING.md).

- Engine, vendor or patch changes: `scripts/test-engine.sh` and `scripts/fuzz-engine.sh`.
- Helper or server changes: also `/usr/bin/python3 Tools/webdav-test/selftest.py`.
- App changes: also `build/NoTFSBarrier.app/Contents/MacOS/NoTFSBarrier --selftest`.
- Bug fixes in parsing or safety code need a test that fails without the fix.
- Shell scripts: `bash -n scripts/*.sh Tools/webdav-test/nbctl.sh`.

If you cannot run a check, say which and why.

## Safety rules a change must not break

1. **Never auto-repair, replay or force.** Do not pass `NTFS_MNT_RECOVER` or `NTFS_MNT_IGNORE_HIBERFILE`. Do not clear a dirty flag, reset a journal or ignore hibernation. Unsafe volumes open read-only or are refused, and the reason is shown.
2. **Never report success that did not happen.** A function returns success only when the work was done. Where the contract allows deferred work (see `Engine/ntfsbridge.h`), the failure must still be reported later and latch the volume.
3. **Tests use image files only.** No test, benchmark or script may open a device under `/dev`. No test may need `sudo`.
4. **Nothing runs as root.** Keep the checks that refuse root.
5. **No new runtime dependencies.** The helper is Python 3 standard library only. The engine is libntfs-3g only.
6. **No network.** The only socket is the server on `127.0.0.1`. No telemetry, no update checks.
7. **Keep the vendor policy.** Do not edit the ntfs-3g tarball or the files extracted from it. Changes go in `Vendor/patches/` with a checksum in `Vendor/SHA256SUMS`. See [Vendor/README.md](Vendor/README.md). Patches should be small, and bugs should go upstream too.
8. **Keep the read-only first order.** Inspect first. Write only after the checks pass.

## Documentation

Do not document something that is not in the code. If you change behavior, update the README, the architecture notes and the tests together.

## Sign-off and licence

No sign-off line (DCO) is required. By contributing, you agree that your contribution is licensed under GPL-2.0-or-later, the same as the project. See [LICENSE](LICENSE) and [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## Security problems

Do not open a public issue. See [SECURITY.md](SECURITY.md).
