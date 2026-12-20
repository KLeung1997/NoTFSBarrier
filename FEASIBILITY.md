# NoTFSBarrier feasibility report (Phase 0)

Date: 2026-12-18. Development machine: macOS 26.7.3, Apple Silicon, Xcode 26.0 (SDK 26.0).

> **Status note (added later).** This is the original Phase 0 report. What was built since: the engine, tests and a working "compatibility mode" (menu bar app, loopback WebDAV server, macOS's built-in WebDAV client; see `README.md`). The native FSKit extension in section 8 builds but has never been run, because of the signing blocker in section 9. Statements about "this machine" describe the author's development Mac at the date above.

**Verdict: feasible with supported Apple APIs, with four constraints that cannot be engineered away.**
An FSKit app extension embedding libntfs-3g can provide NTFS read/write through Finder with no macFUSE, no kernel extension, no Homebrew and no Rosetta. The constraints are:

1. **Signing needs a paid Apple Developer Program membership.** The FSKit entitlement must be authorised by a provisioning profile; ad-hoc builds do not load.
2. **The user must enable the extension once in System Settings.** There is no programmatic activation.
3. **The project must be GPL.** libntfs-3g is GPL-2.0-or-later, not LGPL.
4. **Automatic read/write mounting is realistic on macOS 26 and later only.** On macOS 15.x Apple's built-in read-only NTFS driver wins automount.

Evidence labels: **[V]** verified by running code on this machine, **[H]** read in local SDK headers or system files, **[A]** stated by Apple (documentation or Apple staff on the developer forums), **[D]** reported by other developers or projects, **[U]** unverified.

## 1. FSKit

| Question | Finding |
|---|---|
| Availability | FSKit is macOS 15.4+. Almost the entire API, including block device I/O and all volume operations, is 15.4; four minor symbols need macOS 26. [H] |
| Only supported shape | `FSUnaryFileSystem` (one resource, one volume). That fits an NTFS partition. [A] |
| Block device access | `FSBlockDeviceResource` gives the extension read, write and flush calls plus `isWritable`, `blockSize`, `blockCount`, `physicalBlockSize`. The extension never opens `/dev/rdisk*` itself. I/O must be sector-aligned. [H][A] |
| Runs without the app open | Yes. "FSKit app extensions can and should run independently of their container app." [A] |
| Sandbox | Apple's own modules and every third-party module found are sandboxed. Treat as required. [H][D] |
| Read-only requests | Documented as a `--rdonly` load option, but Apple acknowledges it was not delivered reliably before macOS 26.5. The module must enforce read-only itself by refusing writes. [H][A] |
| Concurrency | Not documented. Assume volume calls arrive concurrently. [H] |
| `fsync` | On macOS 27.0 to 27.2 Apple acknowledges `synchronize` is not called for `fsync`/`F_FULLFSYNC`. Durability relies on flushing at unmount and on write-through device I/O. [A] |
| Kernel-offloaded I/O | Exists, but needs on-disk extent maps the engine does not expose, and does not suit compressed, sparse or resident NTFS data. Not used. [H][D] |
| API churn | macOS 27 deprecates the `Operations` protocols in favour of `Handler` protocols. This SDK (26.0) only has `Operations`; supporting 27's new protocols later means a second volume class. [A] |

## 2. Entitlements, signing, distribution

- `com.apple.developer.fskit.fsmodule` on the extension. No special Apple approval is needed, but it is a restricted entitlement that requires a provisioning profile. [A]
- Apple's capability table lists "FSKit Module" for both Apple Developer Program and Developer ID, and not for free accounts. [A]
- Ad-hoc signed builds show the app but macOS will not load the driver. [D]
- This machine has two **Apple Development** identities and **no Developer ID Application or Developer ID Installer identity**. [V] So:
  - a development-signed build can be made and run here, provided the account is a paid membership (not yet confirmed);
  - a notarized `NoTFSBarrier.pkg` needs both Developer ID certificates. That step is documented, not bypassed.
- No end-to-end public report of a Developer ID + notarized FSKit app was found, although Apple's table says it is supported. [U]

## 3. Activation

- The user enables the module in System Settings > General > Login Items & Extensions > File System Extensions. [A]
- There is no supported programmatic enable; Apple cites privacy and security. The app can only deep-link to the pane. [A]
- Enablement appears to be per user. [U]
- Known bugs: after an app update the module sometimes needs re-registering (Apple says a fix is coming); one project documents a Settings toggle that fails. [D]

## 4. Probing, automount and precedence over Apple's NTFS driver

- Modules declare the media they claim in `FSMediaTypes` with an `FSProbeOrder`. Apple's `ntfs.fs` claims `Windows_NTFS` at 1000, the GPT basic-data GUID at 2000 and partitionless media at 4000. [H]
- DiskArbitration only automounts through a module that implements the check operation. [A]
- A probe must return `usable`; `usableButLimited` blocks automount. [D]
- **macOS 15.x:** kernel filesystems are probed before FSKit modules, so Apple's read-only driver always wins. Manual `mount -F` on physical disks failed with permission errors for other developers. Apple called a special case for NTFS "worth considering"; no fix was confirmed. [A][D]
- **macOS 26+:** two shipping projects (xntfs, ntfstool) report that once the module is enabled, NTFS drives automount read/write through it with no mount command. [D] Not yet verified on this machine.
- A volume already mounted by Apple's driver stays read-only until it is remounted or re-plugged. [D]
- **Local complication:** NTFSTool Pro is installed here and its FSKit module claims the same media at probe order 100/200. Two third-party NTFS modules will compete; its extension should be switched off while testing NoTFSBarrier. [V]

## 5. NTFS engine

**Chosen: libntfs-3g 2026.12.17**, statically linked, pinned by SHA-256 `dc40c20f…5b774` (matches the checksum upstream publishes; no signature is published).

- Builds as a native arm64 static library with the FUSE driver disabled. No FUSE symbols; only libc and CoreFoundation. [V]
- Device I/O is pluggable: `ntfs_device_alloc` + `ntfs_device_mount` with a caller-supplied operations table. A test mounted a disposable image through custom callbacks, wrote, remounted read-only and verified; `ntfsfix -n` reported it clean. [V]
- `--disable-device-default-io-ops` removes the library's ability to open a path itself. [H]
- Safety on read/write mount: unclean `$LogFile` fails with `EOPNOTSUPP`; hibernation or Fast Startup fails with `EPERM`. Only `NTFS_MNT_RECOVER` resets the journal, and we never pass it. A read-only mount performed zero writes. [H][V]
- No journal replay exists in the library. Unsafe volumes can only be mounted read-only or refused, which is what the requirements ask for.
- **No locking anywhere.** The adapter serialises all calls per volume. This caps throughput. [H]
- Rename is not a library function; the FUSE driver composes it from link + delete. The adapter ports that sequence. [H]
- Security: 2026 saw several memory-corruption fixes for crafted volumes, and 2026.12.17 (one day old) fixes a compressed-write corruption regression. The sandbox limits the blast radius; upstream must be tracked. NoTFSBarrier refuses writes to compressed files for now. [D]

Alternatives considered and rejected:

| Engine | Why not |
|---|---|
| Linux `ntfs3` and the newer Linux `ntfs` driver | Kernel-only, no userspace port. |
| Rust `ntfs` crate | Read-only. |
| Rust `ntfs-rw` | Immature: cannot grow files past their allocation. [U] |
| ntfstool's `libntfstool-driver.a` | Binary-only; its headers mirror ntfs-3g's while claiming MIT. Provenance unresolved. Not used. |

## 6. Licensing

- libntfs-3g is **GPL-2.0-or-later**. [H]
- Linking it makes the extension a GPL work. NoTFSBarrier is therefore released under GPL-2.0-or-later as a whole, with complete source and build scripts for the exact binary. Free of charge does not remove this.
- Developer ID distribution avoids the App Store terms question.
- A closed-source release would need a commercial licence from Tuxera.

## 7. Requirement-by-requirement

| Requirement | Status |
|---|---|
| NTFS read/write, Finder integration | Achievable. |
| ARM64 native, no Rosetta | Achievable. [V] |
| No macFUSE, Homebrew, kexts, SIP changes, undocumented mechanisms | Achievable. |
| macOS 15.4+ | Builds and loads on 15.4+; **automatic read/write mounting only on 26+**. On 15.x the best supported outcome is Apple's read-only mount. |
| Single installer, minimal steps | Achievable, plus one unavoidable System Settings toggle. |
| Auto-mount with precedence over built-in NTFS | Reported working on 26+ by two projects; to be verified here. |
| Dirty / hibernated / Fast Startup protection | Achievable: read-only fallback, never repaired. |
| Notarized distribution | Blocked on Developer ID certificates (account action, not a technical blocker). |
| Performance comparable to commercial kext drivers | **Not expected.** Per-operation XPC overhead and a single engine lock; Apple describes the FSKit read/write path as not yet optimised. |
| Guaranteed `fsync` durability | Limited by FSKit on current macOS; mitigated by write-through I/O and flush at unmount. |

## 8. Architecture decision

- SwiftUI menu bar host app + sandboxed FSKit extension.
- Extension: Swift FSKit adapter -> `Engine/ntfsbridge.h` (small C contract) -> static libntfs-3g -> `FSBlockDeviceResource`.
- One serial queue per volume.
- Mount policy: always inspect read-only first; grant read/write only if the device is writable, the dirty flag is clear, the journal is clean and the volume is not hibernated.
- First milestone leaves out hard links, symbolic links and reparse-point contents, extended attributes and alternate data streams, and writes to compressed or encrypted files. Each returns an explicit error rather than pretending to work.

## 9. Open risks

1. **Confirmed blocker on this machine (2026-12-18):** the signing identities are personal (free) teams. Xcode refused to provision the extension: "Personal development teams ... do not support the FSKit Module capability." [V] A paid Apple Developer Program membership is required before the extension can be loaded at all.
2. Automount precedence on this macOS version, and interference from the installed NTFSTool Pro module.
3. Finder showing a volume as writable when the module has decided it must be read-only (writes fail with a read-only error; the menu bar app must explain why).
4. No device cache flush API on the data path of `FSBlockDeviceResource`.
5. One-day-old engine release.

## Sources

- Apple: https://developer.apple.com/documentation/fskit, https://developer.apple.com/help/account/reference/supported-capabilities-macos/
- Apple developer forum threads: 860680, 776322, 831843, 786270, 788609, 793639, 798328, 799283, 807771, 831376, 842736, 793013
- https://github.com/tuxera/ntfs-3g (README, `include/ntfs-3g/device.h`, `libntfs-3g/volume.c`)
- https://github.com/HuanchuanTech/xntfs, https://github.com/ntfstool/ntfstool, https://github.com/kthchew/ExtendFS, https://github.com/KhaosT/FSKitSample
