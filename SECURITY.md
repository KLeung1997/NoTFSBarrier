# Security

NoTFSBarrier is experimental software. It reads and writes disk structures that other people control. Read this page before you use it on a drive you do not trust.

## Reporting a vulnerability

Please use GitHub's private vulnerability reporting for this repository. Open the repository's **Security** tab and choose **Report a vulnerability**. Do not open a public issue for a security problem.

Include what you did, what you expected and what happened. If a crafted disk image triggers the problem, say how to make it. Do not attach images that contain private data.

This is a small project with no support commitment, so there is no promised response time.

If the problem is in libntfs-3g itself, it should also be reported to the ntfs-3g project (Tuxera). See [Vendor/README.md](Vendor/README.md) for the patch we carry.

## Threat model

What the project defends against:

- **Untrusted disk contents.** A drive or image may be crafted to crash, hang or corrupt the parser, or to trick it into writing in the wrong place.
- **Other users on the same Mac.** They should not reach a mounted volume, the session token or the device. See residual risks for the limits.
- **Other programs running as the same user.** The project reduces what they can do, but cannot stop them completely (see residual risks).
- **The network.** There should be none.

What is out of scope:

- An attacker with root, or with physical access to an unlocked Mac.
- Malware that already runs as you and wants your files. It does not need NoTFSBarrier.
- Flaws in macOS, Apple's WebDAV client or `authopen`.
- Data loss from unplugging a drive. This is a safety problem, not a security one. See [README.md](README.md).

## What is defended, and how

- **Pinned and checksummed dependency.** libntfs-3g comes from a tarball in `Vendor/`. `scripts/build-engine.sh` checks it against `Vendor/SHA256SUMS` and stops on a mismatch. Upstream publishes a checksum, not a signature. Patches are checksummed too, and a patch not listed in `SHA256SUMS` stops the build. Patches apply with no fuzz.
- **One reviewed patch.** `0001-bound-index-descent-in-lookup-by-name.patch` fixes an endless loop in libntfs-3g. A crafted directory index block that names itself or a cycle of blocks as its child made every name lookup spin at 100% CPU. The patch counts the tree levels (limit 32, as `index.c` does) and rejects a child that points at its own block. The test `crafted index loop` and the fuzz mutation `indx-loop` cover it. We have not yet reported the bug upstream.
- **Fuzzing.** `scripts/fuzz-engine.sh` mutates NTFS images deterministically. Random byte changes are mixed with structured changes: index loops, index flags, entry and header fields, index root, attributes, runlists, attribute lists, MFT records and index references. A run mounts, reads and (where allowed) writes each mutated image under UBSan, and under AddressSanitizer or Guard Malloc where available. It has found no failures in the runs the author did. Fuzzing finds bugs. It does not prove there are none.
- **Engine safety rules.** The engine never repairs, force-mounts, replays a journal or ignores hibernation. Volumes in an unsafe state are opened read-only or refused. Names and references from the volume are validated. A stale reference returns an error instead of touching another file. Windows-reserved names are rejected.
- **Loopback only.** The server binds to `127.0.0.1` on a random port. The app makes no other network connections. There is no telemetry and no update check.
- **Session password.** Each session has a random password (24 random bytes). Every request must carry it as HTTP Basic credentials. A request without it gets 401, the connection is closed without reading a body, and the drive's idle or busy status does not change. The comparison takes constant time. The password is stored in a mode 0600 file inside a mode 0700 directory, and is handed to the server as a file name, not as an argument. The server refuses a file that is a symlink, not a regular file, not owned by the user, or not mode 0600. For the mount, `mount_private.py` types it into `mount_webdav -i` over a private pseudo-terminal, so it is not in the mount table, the process list or the logs. The app self-test checks this.
- **Request framing limits.** At most 32 concurrent connections (the 33rd gets 503). A new connection must send its request within 10 seconds. A kept-alive connection may idle for 120 seconds. A stalled body or response is dropped after 60 seconds. `Content-Length` must be digits only. Chunk sizes are 1 to 16 hex digits. `Content-Length` together with `Transfer-Encoding` is rejected (400). Non-PUT bodies are limited to 1 MiB (413). XML bodies that contain `<!DOCTYPE`, `<!ENTITY`, a NUL byte or a UTF-16 byte order mark are rejected. A `%00` in a path is rejected. File names are not logged unless `--verbose` is given.
- **No root.** No part of the project runs as root. The scripts and the server refuse to run as root. The device is opened through Apple's `authopen` with the user's consent, and the received descriptor is checked (one descriptor, a device, the right device number). Only `diskNsM` partitions are accepted. The boot volume and whole disks are refused.
- **Per-drive consent.** The app asks for write permission once per drive and remembers it by volume UUID. It checks the UUID again just before mounting, so a different drive that took the same `diskNsM` number does not inherit the permission.
- **No unwanted writes.** A read-only mount performs no writes to the device. Automated tests use image files only.

## Residual risks

Please read these.

- **Programs running as you can reach the drive during a session.** They can open the mounted volume like any other folder, and they can read the password file. No password can prevent that. Keep sessions short and do not run untrusted software while a drive is open.
- **libntfs-3g is a large C parser of untrusted input.** It runs inside your user session, in the same process as the Python server's engine library. In compatibility mode it is not sandboxed. A memory-safety bug triggered by a crafted drive could run code as you. Several such bugs have been fixed upstream in recent years, and more may exist. Do not mount drives from sources you do not trust, and prefer a read-only mount for them.
- **The FSKit extension is sandboxed, but has never run.** Its security properties are untested.
- **Cloned drives share a volume UUID.** The write permission is remembered by UUID. A bit-for-bit copy of a drive that you have allowed writing on is treated as allowed.
- **Other user accounts on the same Mac.** Other users can see that a session exists and can connect to its port, but need the password, which is not visible to them. They can still use up the 32 connections and make the drive unresponsive. An administrator can read everything. This has been checked by looking for the password in the mount table and process list, not by an attack from a second account.
- **`scripts/test-mount.sh` runs without a password.** It is a developer script for disposable images. Do not use it with a drive.
- **Crash or unplug can corrupt data.** See the safety notes in [README.md](README.md). This is not a security boundary, but treat the contents of a drive as at risk.
- **The checksum on the ntfs-3g tarball** matches the value upstream publishes. No signature is available, so the checksum protects against accidental changes and a changed file in this repository, not against a compromised upstream.
- **Ad-hoc signing.** The local app is not notarized and not signed by a developer certificate. You are running code you built yourself. Review the source you build.
- **Not independently audited.** No third-party security audit has been done.
