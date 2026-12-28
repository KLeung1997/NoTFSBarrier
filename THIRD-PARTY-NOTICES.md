# Third-party notices

NoTFSBarrier contains one third-party component: ntfs-3g (libntfs-3g). No other third-party source code is included in this repository. The app uses Apple's system frameworks and SF Symbols only by name (no symbol artwork is copied into the repository). The app icon is drawn by `scripts/make-icon.swift` in this repository.

## ntfs-3g / ntfsprogs

- Project: NTFS-3G, maintained by Tuxera
- Version: 2026.12.17
- Source: https://tuxera.com/opensource/ntfs-3g_ntfsprogs-2026.12.17.tgz (as recorded in [Vendor/README.md](Vendor/README.md))
- Tarball in this repository: `Vendor/ntfs-3g_ntfsprogs-2026.12.17.tgz`
- SHA-256: `dc40c20fbfc559629155980c58e71e3565a127775129715e765e6ec940f5b774` (also in `Vendor/SHA256SUMS`)
- Upstream repository: https://github.com/tuxera/ntfs-3g

### What is used

- `libntfs-3g` is built as a static library and linked into the NTFS engine (`Engine/ntfsbridge.c`). In compatibility mode this is a dylib loaded by the Python server. In the native extension it is linked into the extension.
- The FUSE driver, the mount helper and the shared library are not built.
- The `ntfsprogs` tools `mkntfs`, `ntfsfix`, `ntfsinfo` and `ntfsresize` are built for use by the tests only. They are not part of the app.
- `libfuse-lite` is in the tarball. It is not built or linked.

### Licence

The tarball's `README` says:

- All the NTFS-related components (the file system drivers, the ntfsprogs utilities and the shared library libntfs-3g) are distributed under the GNU General Public License, either version 2 or (at your option) any later version. The text is in the tarball's `COPYING`, which is the GNU GPL version 2, June 1991. It is the same text as [LICENSE](LICENSE) in this repository.
- The `fuse-lite` library is distributed under the GNU LGPL version 2 (`COPYING.LIB`, the GNU Library General Public License version 2). It is not part of NoTFSBarrier's build.

So libntfs-3g, which is statically linked into NoTFSBarrier, is GPL-2.0-or-later. It is not LGPL. This is why NoTFSBarrier as a whole is distributed under GPL-2.0-or-later. Anyone who receives a binary of NoTFSBarrier must be able to get the complete source and build scripts, which this repository provides.

### Copyright holders

Copyright belongs to the ntfs-3g authors and contributors. The tarball lists them in `AUTHORS` and `CREDITS`. In summary:

- Present authors (AUTHORS): Jean-Pierre Andre, Alon Bar-Lev, Martin Bene, Dominique L Bouix, Csaba Henk, Bernhard Kaindl, Erik Larsson, Alejandro Pulver, Szabolcs Szakacsits and Miklos Szeredi.
- Past authors (AUTHORS): including Anton Altaparmakov, Mario Emmenlauer, Yuval Fledel, Yura Pakhuchiy and Richard Russon.
- Many more contributors are named in `CREDITS`.

For the full and exact lists, and the copyright line of each file, read those files and the file headers in the tarball. Tuxera funds and maintains the project. The upstream project is hosted at the URLs above.

### Derived code in this repository

The header of `Engine/ntfsbridge.c` says that its operation sequencing (create, delete, rename by link and unlink, write, truncate, utimens, statfs, readdir filtering) is adapted from the ntfs-3g FUSE driver `src/ntfs-3g.c` (copyright the ntfs-3g authors, GPL-2.0-or-later), re-expressed by MFT reference instead of by path. That file is GPL-2.0-or-later.

### Our patches

The source is not edited. These patches are applied to a fresh extraction at build time (`scripts/build-engine.sh`). Each is listed with its checksum in `Vendor/SHA256SUMS`.

| Patch | Change |
|---|---|
| `Vendor/patches/0001-bound-index-descent-in-lookup-by-name.patch` | In `ntfs_inode_lookup_by_name()` (`libntfs-3g/dir.c`), limit the depth of the directory index descent and reject a child block that points to its own block. This stops an endless loop on a crafted volume. Changed by the NoTFSBarrier project on 2026-12-18. |

The patch is a modification of GPL code and is under the same licence (GPL-2.0-or-later). It has not yet been sent upstream.

## Other components

- **Apple system frameworks** (SwiftUI, AppKit, Foundation, FSKit) and macOS tools (`diskutil`, `authopen`, `mount_webdav`) are used through their public interfaces. They are not distributed here.
- **Python 3** is the one that ships with macOS or the Xcode command line tools (`/usr/bin/python3`). It is not distributed here. The server uses its standard library only.
- **SF Symbols** are referenced by name in the user interface (for example `externaldrive`). No SF Symbols artwork is included in this repository.
