#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds a static arm64 libntfs-3g (no FUSE, no default unix I/O ops) plus
# mkntfs/ntfsfix/ntfsinfo/ntfsresize (test tools only, built in a second tree that keeps
# the default ops). Products land in build/engine (atomic renames), the source/build trees in
# build/engine-work. The pinned tarball is verified, then every Vendor/patches/*.patch is applied.
# Idempotent; rebuilds when the tarball, the version or the patch set changes.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VER=2026.12.17
TGZ="$ROOT/Vendor/ntfs-3g_ntfsprogs-$VER.tgz"
OUT="$ROOT/build/engine"          # products (lib, include, bin): replaced only by atomic renames
WORK="$ROOT/build/engine-work"    # extracted + patched source and the two build trees
SRC="$WORK/src/ntfs-3g-$VER"

# Pinned tarball + reviewed patches (Vendor/README.md). Everything is verified BEFORE use.
( cd "$ROOT/Vendor" && shasum -a 256 -c SHA256SUMS >/dev/null ) || { echo "SHA-256 mismatch (tarball or patches), aborting" >&2; exit 1; }
PATCHES=()
for f in "$ROOT"/Vendor/patches/*.patch; do [ -e "$f" ] && PATCHES+=("$f"); done
for f in "${PATCHES[@]+"${PATCHES[@]}"}"; do
  grep -q "  patches/$(basename "$f")\$" "$ROOT/Vendor/SHA256SUMS" \
    || { echo "patch $(basename "$f") is not listed in Vendor/SHA256SUMS, aborting" >&2; exit 1; }
done
# Stamp of what the products must have been built from: tarball + version + every patch.
STAMP=$( { echo "$VER"; shasum -a 256 "$TGZ" | cut -d' ' -f1; for f in "${PATCHES[@]+"${PATCHES[@]}"}"; do shasum -a 256 "$f"; done; } | shasum -a 256 | cut -d' ' -f1)

[ -f "$OUT/lib/libntfs-3g.a" ] && [ -x "$OUT/bin/ntfsinfo" ] && [ -x "$OUT/bin/mkntfs" ] \
  && [ -x "$OUT/bin/ntfsfix" ] && [ -x "$OUT/bin/ntfsresize" ] && [ -f "$OUT/include/config.h" ] \
  && [ "$(cat "$OUT/.vendor-stamp" 2>/dev/null)" = "$STAMP" ] && { echo "engine up to date"; exit 0; }

# A different tarball/patch set than the source tree in WORK was made from: start over there.
if [ "$(cat "$WORK/.stamp" 2>/dev/null)" != "$STAMP" ]; then
  rm -rf "$WORK"; mkdir -p "$WORK/src"
  tar -xzf "$TGZ" -C "$WORK/src"
  [ -f "$SRC/configure" ] || { echo "unexpected tarball layout" >&2; exit 1; }
  for f in "${PATCHES[@]+"${PATCHES[@]}"}"; do
    ( cd "$SRC" && patch -p1 --fuzz=0 --no-backup-if-mismatch -s < "$f" ) \
      || { echo "patch $(basename "$f") does not apply cleanly, aborting" >&2; rm -rf "$WORK"; exit 1; }
    echo "applied $(basename "$f")"
  done
  if find "$SRC" \( -name '*.rej' -o -name '*.orig' \) | grep -q .; then
    echo "patch left reject/backup files, aborting" >&2; rm -rf "$WORK"; exit 1; fi
  echo "$STAMP" > "$WORK/.stamp.pending"
fi

CF="-O2 -g -arch arm64 -mmacosx-version-min=15.4"
COMMON=(--disable-ntfs-3g --disable-mount-helper --disable-mtab --disable-shared
        --enable-static --disable-ldconfig ac_cv_header_libintl_h=no "CFLAGS=$CF" "LDFLAGS=-arch arm64 -mmacosx-version-min=15.4")
JOBS=$(sysctl -n hw.ncpu)

# Tree 1: the library the extension links. Default I/O ops disabled.
mkdir -p "$WORK/obj-lib" && cd "$WORK/obj-lib"
[ -f Makefile ] || "$SRC/configure" "${COMMON[@]}" --disable-device-default-io-ops >configure.log 2>&1
make -j"$JOBS" -C libntfs-3g >make.log 2>&1
grep -q NO_NTFS_DEVICE_DEFAULT_IO_OPS config.h || { echo "default io ops not disabled" >&2; exit 1; }
if nm libntfs-3g/.libs/libntfs-3g.a 2>/dev/null | grep -q ntfs_device_unix_io_ops; then
  echo "library still contains unix io ops" >&2; exit 1; fi

# Tree 2: test tools (need default ops).
mkdir -p "$WORK/obj-tools" && cd "$WORK/obj-tools"
[ -f Makefile ] || "$SRC/configure" "${COMMON[@]}" >configure.log 2>&1
make -j"$JOBS" -C libntfs-3g >make.log 2>&1
make -j"$JOBS" -C ntfsprogs mkntfs ntfsfix ntfsinfo ntfsresize >>make.log 2>&1

# Install: every file is copied beside its destination and renamed into place, so a
# concurrent reader of build/engine/ never sees a half-written file.
put() { mkdir -p "$(dirname "$2")"; cp "$1" "$2.tmp.$$" && mv -f "$2.tmp.$$" "$2"; }
for h in "$SRC"/include/ntfs-3g/*.h; do put "$h" "$OUT/include/ntfs-3g/$(basename "$h")"; done
put "$WORK/obj-lib/config.h" "$OUT/include/config.h"
for t in mkntfs ntfsfix ntfsinfo ntfsresize; do
  f="$WORK/obj-tools/ntfsprogs/$t"; [ -x "$f" ] || f="$WORK/obj-tools/ntfsprogs/.libs/$t"
  put "$f" "$OUT/bin/$t"
done
put "$WORK/obj-lib/libntfs-3g/.libs/libntfs-3g.a" "$OUT/lib/libntfs-3g.a"
echo "$STAMP" > "$OUT/.vendor-stamp.tmp.$$" && mv -f "$OUT/.vendor-stamp.tmp.$$" "$OUT/.vendor-stamp"
mv -f "$WORK/.stamp.pending" "$WORK/.stamp" 2>/dev/null || true
echo "engine built: $OUT (patches: ${#PATCHES[@]})"
