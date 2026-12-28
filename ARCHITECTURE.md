# Architecture

This document is for contributors. It describes how NoTFSBarrier is built and why. For use, see [README.md](README.md).

## Components

| Part | Where | Language | Role |
|---|---|---|---|
| libntfs-3g | `Vendor/` (tarball), built into `build/engine` | C | The NTFS implementation. Pinned, checksummed, one patch. Linked statically. |
| Engine bridge | `Engine/ntfsbridge.h`, `Engine/ntfsbridge.c` | C | A small API on top of libntfs-3g. Safety policy lives here. |
| Menu bar app | `App/` | Swift (SwiftUI) | The user interface. Runs the helper through `nbctl.sh`. |
| Session helper | `Tools/webdav-test/nbctl.sh` | bash | Starts, mounts and stops one session. Reads macOS disk information. |
| WebDAV server | `Tools/webdav-test/ntfs_webdav.py` | Python 3 stdlib + ctypes | Serves the drive on `127.0.0.1`. Loads the engine as a dylib. |
| FSKit extension | `FSExtension/` | Swift | Native driver. Builds, never run. |
| Tests and tools | `Tests/engine/`, `scripts/`, `Tools/webdav-test/selftest.py` | C, bash, Python | See [TESTING.md](TESTING.md). |

The directory `Tools/webdav-test/` has "test" in its name for historical reasons. In compatibility mode it is the production path.

## Data flow

```mermaid
flowchart TD
    subgraph compat[Compatibility mode - works today]
        A[Finder] --> B[macOS WebDAV client<br/>mount_webdav]
        B -- HTTP on 127.0.0.1 + session password --> C[ntfs_webdav.py<br/>Python, runs as you]
        C -- ctypes --> D[libntfsbridge.dylib<br/>engine bridge + libntfs-3g]
        D -- pread / pwrite / sync callbacks --> C
        C --> E[device file descriptor<br/>from /usr/libexec/authopen]
        F[NoTFSBarrier.app<br/>menu bar] -- runs --> G[nbctl.sh]
        G -- starts, mounts, stops --> C
        G -- mount_webdav --> B
    end
    subgraph native[Native mode - builds, never run]
        H[Finder] --> I[FSKit]
        I --> J[FSExtension<br/>sandboxed, Swift]
        J -- C API --> K[ntfsbridge + libntfs-3g<br/>static]
        K --> L[FSBlockDeviceResource]
    end
```

In both modes the same engine bridge (`Engine/ntfsbridge.c`) sits between libntfs-3g and the caller. The caller supplies the block device through callbacks. The bridge never opens a path or file descriptor itself, and the library is built with its own device I/O removed (`--disable-device-default-io-ops`).

### Compatibility mode, step by step

1. `NoTFSBarrier.app` asks `nbctl.sh list` for drives. The helper uses `diskutil ... -plist` and lists NTFS partitions only (not whole disks, not the boot volume), plus a disposable test image.
2. For a mount, the app runs `nbctl.sh start <id> ro|rw`. For read/write on a drive that macOS has mounted, the helper first runs `diskutil unmount` on that mount (no force). If that fails, nothing has changed.
3. `nbctl.sh` creates a random session password in a mode 0600 file, picks a free loopback port and starts `ntfs_webdav.py` detached. The server asks `/usr/libexec/authopen` for the raw device descriptor (see [below](#how-the-device-is-opened-without-root)), mounts the volume through the engine, and prints a `READY` line. If the engine had to open read-only, it also prints `READ-ONLY: <reason>`.
4. `nbctl.sh mount` runs `mount_private.py`, which starts `mount_webdav -S -i http://127.0.0.1:PORT/ <mountpoint>` and answers its password prompt over a private pseudo-terminal. The mount point is under `build/webdav/mnt/`. Finder opens it.
5. The server writes `safe`, `busy` or `error` to a status file after each change. The app polls `nbctl.sh status` once a second while a drive is open.
6. `nbctl.sh stop` unmounts the share, creates the stop file, waits for the server to shut down cleanly (flush, clear the in-use marker, unmount the volume), and then asks macOS to re-mount its own read-only mount if it had been unmounted.

State for the one allowed session is in `build/webdav/run/` (mode 0700): a state file, the session password (`token`), the server log, the stop and exit files, the status file. It is removed when the session is closed.

## The engine contract

The contract is in `Engine/ntfsbridge.h`. Read it first. The main rules:

- **Return values.** Every function returns 0 or a positive `errno` value. A success is never reported unless libntfs-3g completed the operation. The one documented exception is deferred metadata (below).
- **References with sequence numbers.** Items are addressed by the full NTFS MFT reference: record number in the low 48 bits and sequence number in the high 16. If the record has been freed and reused, the call fails with `ESTALE` or `ENOENT`. It never acts on another file. `nb_remove` and `nb_rename` take the reference the caller believes the name has, and fail with `ESTALE` if the name now points at something else.
- **Read-only first.** `nb_mount` always inspects the volume read-only first. It allows read/write only if the caller wants it, the device is writable, the dirty flag is clear, the journal is clean and the volume is not hibernated. Otherwise it mounts read-only and reports `nb_ro_reason`. Corrupt or unrecognized volumes fail.
- **Never repair.** The bridge never passes `NTFS_MNT_RECOVER` or `NTFS_MNT_IGNORE_HIBERFILE`. It never replays, resets or clears anything on the volume, except the in-use marker it set itself.
- **Failure latch.** After a device write or sync failure, or a device read failure on a read/write volume (for example an unplugged drive), the volume is latched. From then on every modifying call fails with `EIO` and the cache is dropped. Reads are still attempted. `nb_has_failed()` reports the state. `nb_unmount` leaves the in-use marker set when the latch is set.
- **Deferred metadata.** `nb_write` hands file data to the device, but keeps the file open so its MFT record and directory entry (size, times) are written later: at the next call other than read/getattr/volume info, at `nb_sync`, or at `nb_unmount`. If the deferred write fails, the call that triggered it returns `EIO` without doing its own work and the latch is set. `nb_flush_metadata` writes the deferred metadata without flushing the device cache. The server calls it when a file is written, to keep the window small in which an unplug loses the last file's size and directory entry.
- **In-use marker and quiesce.** After a successful read/write mount, the bridge sets the NTFS dirty flag. A clean `nb_unmount` clears it. `nb_quiesce` brings the volume to a state where the device can be removed: it writes deferred metadata, flushes the library, asks the device to flush its cache, clears the marker durably and flushes again. The next modifying call sets the marker durably again, before it changes anything else. If it cannot set the marker, it returns `EIO`, does nothing, and sets the latch. The marker is never cleared once the latch is set. `nb_is_quiescent` tells whether the volume can be removed now.
- **Block cache.** libntfs-3g has no block cache. The bridge has a bounded, write-through cache of device blocks, a fixed 16 MiB per mounted volume, with read-ahead for sequential scans. It serves only reads. Every write goes to the device and brings overlapping cached blocks into line. A failure or a mount transition drops it. It can be compiled out with `-DNB_NO_CACHE`. The test suite checks that cache on and cache off leave identical device bytes.
- **Write size.** `nb_write` hands the library up to 8 MiB at a time (`NB_WRITE_CHUNK`). Each piece costs one bitmap and one file record write besides the data, so larger pieces mean fewer disk seeks. The order of writes is the same for any size. The library records a file's new size before its data, so if the drive is removed in the middle of a copy, up to one piece of the unfinished file can hold stale bytes.
- **Names.** Names are UTF-8, passed through unchanged. The bridge does not normalize Unicode (the Python server tries the name as given, then NFC). Lookup prefers an exact match and then falls back to the case-insensitive `$UpCase` match. Creation fails with `EEXIST` if any case-insensitive match exists, and with `EINVAL` for names Windows cannot use. NTFS metadata files are never returned.
- **Not supported by the bridge.** Writing to compressed files (`ENOTSUP`). Reading or writing encrypted files (`EACCES`).
- **Rename** is built from link and unlink. It is not atomic across a crash: an interruption can leave a `.nbtmp-xxxxxxxx` name or an extra hard link, but not a lost file.

All volume contents are untrusted input.

## Threading and locking

- **libntfs-3g has no locking.** The caller must serialize every call for a volume, and `nb_probe` and `nb_mount` globally.
- **WebDAV server.** `ThreadingHTTPServer` runs one thread per connection, with at most 32 connections. Every engine call is made under one `RLock` in the `Session` object. A second lock (`act_lock`) protects the in-flight counter, the last-activity time and the status value. An idle thread calls `nb_quiesce` (under the engine lock) when no request has been in flight for 5 seconds. It never declares the volume safe when a WebDAV lock is outstanding (a client has a file open for writing), or when a device cache flush could not be performed.
- **FSKit extension.** A global dispatch queue serializes mount and unmount. Each volume has its own serial queue. All engine calls for a volume run on it.
- **App.** Helper processes run off the main actor. Overlapping ejects share one result.

## Mount decision table

`nb_mount(want_rw)` inspects read-only first. The first matching row wins.

| Condition | Outcome | Reason shown |
|---|---|---|
| Not NTFS, or unrecognized (`nb_probe`: `ENOTSUP`, `EINVAL`) | Not mounted | Not NTFS |
| Looks like NTFS but is corrupt (`EIO`) | Not mounted | Corrupt volume |
| Caller asked for read-only | Read-only | `NB_RO_REQUESTED` |
| Device not writable | Read-only | `NB_RO_DEVICE` |
| Volume dirty flag set | Read-only | `NB_RO_DIRTY_FLAG` |
| `$LogFile` not clean | Read-only | `NB_RO_UNCLEAN_JOURNAL` |
| Hibernated, Fast Startup metadata, or the hibernation check itself fails | Read-only | `NB_RO_HIBERNATED` |
| Setting the in-use marker fails | Read-only | (mounted read-only instead) |
| None of the above | Read/write, marker set | none |

A read-only mount performs no writes to the device.

The app adds two checks in front of this. The drive must be an NTFS partition that macOS lists (not a whole disk or the boot volume), and the user must have accepted the write warning for this volume UUID.

## How the device is opened without root

No part of the project runs as root. Every script and the server refuse to run as root.

The server starts `/usr/libexec/authopen` as the normal user. Apple's tool shows the macOS authorization dialog. If the user agrees, `authopen` opens `/dev/rdiskNsM` and passes the open file descriptor back over a Unix socket (`SCM_RIGHTS`). The server checks that it received exactly one descriptor, that it refers to a block or character device, and that its device number is the same as the one for the requested path. Only paths of the form `/dev/diskNsM` or `/dev/rdiskNsM` are accepted. The server waits at most 300 seconds for an answer.

The descriptor is then wrapped in the `pread`, `pwrite` and `sync` callbacks that the engine calls. Sync uses `F_FULLFSYNC` and `DKIOCSYNCHRONIZE`. If a flush cannot be performed, the volume is never reported as safe to unplug.

The FSKit extension uses `FSBlockDeviceResource` instead. It never opens a device itself.

## Directory layout

```
App/                  menu bar app (SwiftUI); Backend.swift talks to nbctl.sh
Config/               xcconfig files (Local.xcconfig is git-ignored)
Engine/               ntfsbridge.h (the contract), ntfsbridge.c
FSExtension/          FSKit extension (native driver; never run)
Tests/engine/         C test, fuzz, benchmark and equivalence programs
Tools/webdav-test/    ntfs_webdav.py, nbctl.sh, selftest.py, old AppleScript applet
Vendor/               pinned ntfs-3g tarball, SHA256SUMS, patches/
scripts/              build, test, fuzz and benchmark scripts
build/                all build output, logs, test images and session state (git-ignored)
```

`build/engine` holds the built library, headers and test tools (`mkntfs`, `ntfsfix`, `ntfsinfo`, `ntfsresize`). The `ntfsprogs` tools are used only by tests.

The app finds the helper scripts through the key `NBHarnessRoot` in its `Info.plist`. `scripts/build-app-local.sh` writes the absolute path of `Tools/webdav-test` there. This is why the app must stay next to the checkout.

## The dependency policy

libntfs-3g is vendored as a pinned tarball with a SHA-256 checksum. The tarball is never edited. Patches in `Vendor/patches/` are applied to a fresh extraction at build time, with no fuzz. Each patch has its own checksum in `Vendor/SHA256SUMS`. The build stops if any checksum fails or if a patch is not listed. See [Vendor/README.md](Vendor/README.md).
