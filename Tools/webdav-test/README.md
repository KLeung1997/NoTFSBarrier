# NoTFSBarrier WebDAV helper (compatibility mode)

This folder holds the backend of the NoTFSBarrier menu bar app (see the top-level `README.md`). The menu bar app is the normal way to use it. The rest of this page is for developers who want to run the pieces by hand. The older name "test harness" survives in some file headers.

**What it is:** a tiny loopback WebDAV server (`ntfs_webdav.py`, Python 3 stdlib + ctypes) that serves an
NTFS image through the real C engine (`Engine/ntfsbridge.c` + libntfs-3g), so you can poke the engine from
Finder / the shell without FSKit, a kext, an entitlement or admin rights. macOS mounts it with `mount_webdav`.

**What it is not:** the native FSKit driver. It does not exercise the extension, the Swift layer, FSKit item/volume semantics,
automount, ejecting, unplug handling, or real device I/O. Everything goes through WebDAV/webdavfs, so
caching, locking and performance are not representative. It tests the engine only.

## Run
    scripts/test-mount.sh                 # builds engine + dylib, makes build/webdav/test.img (512 MiB), mounts, opens Finder
    scripts/test-mount.sh path/to.img     # your own image (regular file)   [--ro] [--port N]
Ctrl-C unmounts, stops the server cleanly (nb_sync + nb_unmount) and runs `ntfsfix -n` on the image.
If `mount_webdav` fails: Finder > Go > Connect to Server... > `http://127.0.0.1:8765/` > Connect as Guest.

Server alone: `/usr/bin/python3 Tools/webdav-test/ntfs_webdav.py IMAGE [--port 8765] [--ro] [--verbose]`.
`--verbose` logs request lines (including file names); without it no names are logged.
If the engine mounts the volume read-only (dirty flag, unclean journal, hibernation), the reason is printed and
every modifying request gets 403.

## Verify
    /usr/bin/python3 Tools/webdav-test/selftest.py     # protocol + security test on a fresh image, then ntfsfix + independent engine re-read
    # NB_SELFTEST_OUT=/abs/dir NB_SELFTEST_LIB=/abs/libntfsbridge.dylib: use your own scratch dir/engine copy (default build/webdav)
    # nbctl.sh honours NBCTL_WORKDIR_FOR_TEST=/abs/dir (image sessions only, refused for devices) instead of build/webdav
    build/engine/bin/ntfsfix -n build/webdav/test.img  # read-only consistency check (must say "processed successfully")

## Pointing it at a real dedicated test drive (your own risk)
Only use a drive that holds nothing you care about; this is experimental write code.
1. `diskutil unmount /Volumes/<name>` (Apple's read-only NTFS mount), find the device with `diskutil list`.
2. As your NORMAL user (never sudo; the server refuses to run as root with a device):
   `/usr/bin/python3 Tools/webdav-test/ntfs_webdav.py --allow-device --rw /dev/rdiskNsM`
   The server runs `/usr/libexec/authopen` to get the device descriptor, so macOS shows its authorization dialog
   (you have 300 s to answer). Without `--rw` the device is opened read-only; without `--allow-device` non-regular files
   are refused. If you get `Operation not permitted`, allow your terminal app (or NoTFSBarrier Test) under System Settings >
   Privacy & Security > Full Disk Access (or Removable Volumes), then restart it.
3. Mount as above (`mount_webdav -S http://127.0.0.1:8765/ <folder>`), then Ctrl-C the server to unmount cleanly.
Never run it on a disk you cannot afford to lose; never unplug while mounted (the volume will be left dirty).

## Older click-to-use applet (superseded)
The menu bar app (`scripts/build-app-local.sh`, see the top-level `README.md`) replaces this AppleScript applet. The applet still works and drives the same `nbctl.sh`. Its messages and the Full Disk Access name refer to "NoTFSBarrier Test".

    scripts/build-test-app.sh      # optional; prints build/NoTFSBarrier Test.app
Then double-click **NoTFSBarrier Test.app**: pick the safe test image or an attached NTFS drive, choose Read-only (default)
or Read & Write, and use Eject when done. Nothing runs as root and there is no password prompt: for a drive, macOS shows its own
authorization dialog ("NoTFSBarrier Test wants to open the drive", answer within 5 minutes) and the server receives the device
from Apple's `authopen`. If macOS reports `Operation not permitted`, allow "NoTFSBarrier Test" under System Settings > Privacy &
Security > Full Disk Access (or Removable Volumes if listed), then quit and reopen the app. Read & Write on a real drive shows
two warnings first and temporarily unmounts macOS's own read-only mount (restored on Eject). Quitting the app asks to eject first.
All logic lives in `Tools/webdav-test/nbctl.sh` (`list | start <id> ro|rw | mount | stop | status`, state in
`build/webdav/run/`; every subcommand refuses root; `NBCTL_DRY_RUN=1 nbctl.sh start disk7s2 rw` prints what a device start would run).
The server also takes `--token-file F` (only `/TOKEN/...` is served; mounts use `http://127.0.0.1:PORT/TOKEN/`) and
`--stop-file F` (clean shutdown when F appears). F must be a regular file you own with mode 0600, not a symlink; it is read once
and nbctl creates it (`build/webdav/run/token`, umask 077) so the token is never on a command line, in `ps` or in a log.
The server refuses to run as root, for any target.

## Security limits (read before pointing this at a real drive)
- **The token is in the mount table.** `mount_webdav` is given `http://127.0.0.1:PORT/TOKEN/`, so the token is visible in the
  output of `mount` / `ps` for the mount helper. This cannot be fixed without HTTP authentication (which the mount would have
  to prompt for). Any program running as you can read the mount table and reach the volume while a session is open; keep
  sessions short and do not run untrusted software meanwhile.
- Requests without the token get 404 and the connection is closed without reading a body. At most 32 concurrent connections
  (the 33rd gets 503 and is closed). A NEW connection must send its request within 10 s; a kept-alive connection may idle 120 s
  (macOS sends a keep-alive PROPFIND about every 60 s); a stalled request body or response write is dropped after 60 s.
- Strict framing: Content-Length must be digits only, chunk sizes 1-16 hex digits, Content-Length together with
  Transfer-Encoding is 400, LOCK/PROPFIND/PROPPATCH (every non-PUT) bodies are capped at 1 MiB in both modes (413), and
  bodies containing `<!DOCTYPE`, `<!ENTITY`, a NUL or a UTF-16 BOM are rejected (400). A `%00` in a path is 400.
- Names containing characters XML 1.0 cannot carry are listed with U+FFFD in `displayname`; the `href` is the percent-encoded
  real name, so such a file can still be fetched and deleted through it.
- **`mount_webdav -S` is still used** (see `nbctl.sh`): it makes Finder/`df` show 0 capacity, and macOS unmounts the volume at
  once if the server is slow to answer. Without `-S` the capacity is real, but on this Mac (macOS 26) the FIRST filesystem
  access after the mount stalls for a fixed ~90 s (measured 6 times, also with the unmodified server, with and without the
  helper process, a pty, or the sandbox), so `-S` stays.

## Behaviour notes
PROPPATCH is accepted (207) and stores nothing, so Finder copies keep working. COPY returns 501. LOCK is a fake
in-memory exclusive lock (needed so macOS mounts read/write); LOCK on a missing path creates an empty file.

## Performance and diagnostics
- **Stats:** the server prints one `STATS ...` line every 10 s while there is activity and a `STATS total` line at shutdown
  (`--stats-interval N`, 0 disables; `kill -USR1 <pid>` prints one now). Per HTTP method, per engine call and per device
  callback (pread/pwrite/sync: count/seconds/KiB/non-sequential count), plus cache hits. No file names. Under `nbctl.sh` it
  lands in `build/webdav/run/server.log`.
- **Caches:** a 5 s path/attribute/listing cache (this process is the only writer; every create/remove/rename/write
  invalidates what it touches, mutating handlers always resolve their target name fresh). `--no-cache` turns it off.
- **`--sim-hdd`:** benchmark only, image files only (refused with `--allow-device` or a `/dev` path): sleeps 8 ms per
  non-sequential device I/O, bytes/150 MB/s, 20 ms per sync. `--lib PATH` (alias `--dylib`) picks the engine dylib.
- `scripts/bench-webdav.sh` runs cp/ls/find/read/rm workloads through a real WebDAV mount of its own image with `--sim-hdd`.
- **Safe to unplug:** `--idle-quiesce N` (default 5 s, 0 disables) calls `nb_quiesce` after N s with no request in flight: everything is flushed and synced, then the in-use marker is cleared. The next write sets it again. `--status-file F` gets `safe|busy|error` on every change (also printed as `STATUS ...`); `nbctl.sh status` shows it as `safe=`. Only the server side is covered: macOS's own WebDAV client cache is not known to be flushed, so Eject is still the safe way out.
- Durability: `nb_sync` runs once, at clean shutdown (plus the engine's own flushes in nb_mount/nb_unmount).
