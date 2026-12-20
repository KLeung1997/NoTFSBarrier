# Vendored ntfs-3g

- Source: https://tuxera.com/opensource/ntfs-3g_ntfsprogs-2026.12.17.tgz
- Version: 2026.12.17
- License: GPL-2.0-or-later. The tarball's README puts all NTFS components, including libntfs-3g, under the GPL (version 2 or, at your option, any later version). Only `fuse-lite` is LGPL, and it is not built here. See `../THIRD-PARTY-NOTICES.md`.
- Policy: **pinned tarball + a small set of reviewed patches.** The tarball is never edited
  in place; `patches/*.patch` are applied to a fresh extraction at build time.
- Pinned SHA-256: see `SHA256SUMS`. It lists the tarball AND every patch (`patches/<name>`).
  `scripts/build-engine.sh` verifies all of them first and aborts on a mismatch or on a patch
  that is not listed.
- Build: the script extracts the tarball into `build/engine-work/`, applies every
  `patches/*.patch` in name order with `patch -p1 --fuzz=0` (any patch that does not apply
  cleanly aborts the build), configures and builds there, and installs the products
  (`lib/libntfs-3g.a`, `include/`, `bin/`) into `build/engine/` with atomic renames, so a
  concurrent reader never sees a half-written file. `build/engine/.vendor-stamp` holds a hash
  of version + tarball + patch set: the engine is rebuilt whenever it changes.

## Patches

| Patch | What | Why |
|---|---|---|
| `0001-bound-index-descent-in-lookup-by-name.patch` | `ntfs_inode_lookup_by_name()` (`libntfs-3g/dir.c`): count the B+tree levels and fail with EIO at `MAX_PARENT_VCN` (32, the limit `index.c` uses for the same purpose); reject a child VCN equal to the VCN of the block it was read from. | A crafted/corrupted volume whose INDX block names itself (or a cycle of blocks) as a child made every lookup of a name sorting after that block's entries loop for ever at 100% CPU: denial of service for every caller (lookup, create, unlink, link, rename, the hibernation check at mount). Test: `t  crafted index loop` in `Tests/engine`; fuzz: `FUZZ_OP=indx-loop scripts/fuzz-engine.sh`. |

**This is a security bug in upstream ntfs-3g and should be reported to the maintainers
(Tuxera / the ntfs-3g project)** with the patch header as the description. When a release
containing the fix is vendored, drop the patch.

## Adding or regenerating a patch

1. `rm -rf /tmp/p && mkdir /tmp/p && tar -xzf ntfs-3g_ntfsprogs-2026.12.17.tgz -C /tmp/p`,
   rename the extracted tree to `a`, copy it to `b`, edit `b`.
2. Write a header (what, impact, that it should go upstream) followed by
   `diff -u a/<file> b/<file>`; paths must be `a/...`, `b/...` (applied with `-p1`).
3. Save as `Vendor/patches/NNNN-short-name.patch` (numbering gives the apply order).
4. Append its hash: `cd Vendor && shasum -a 256 patches/NNNN-*.patch >> SHA256SUMS`.
5. `scripts/build-engine.sh` (rebuilds), then `scripts/test-engine.sh`, `scripts/fuzz-engine.sh`.

Keep patches minimal and reviewed; never edit files under `build/engine-work/` by hand.

## Updating the tarball

Replace the tarball, put its new SHA-256 in `SHA256SUMS`, update `VER=` in
`scripts/build-engine.sh`, re-check that every patch still applies (or is no longer needed),
rebuild and run `scripts/test-engine.sh` and `scripts/fuzz-engine.sh`.
