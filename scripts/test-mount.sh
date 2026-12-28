#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# DEVELOPER-ONLY TEST HARNESS -- NOT THE PRODUCT (no FSKit involved).
# Serves an NTFS image through the NoTFSBarrier engine over loopback WebDAV and mounts it
# in Finder via mount_webdav. Usage: scripts/test-mount.sh [image] [--ro] [--port N]
# With no image, a disposable 512 MiB image is created at build/webdav/test.img.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
W="$ROOT/build/webdav"; MNT="$W/mnt/ntfsbridge"; PORT=8765; IMG=""; EXTRA=()
while [ $# -gt 0 ]; do case "$1" in
  --port) PORT="$2"; shift 2;; --ro) EXTRA+=(--ro); shift;; *) IMG="$1"; shift;; esac; done
[ -f "$ROOT/build/engine/lib/libntfs-3g.a" ] && [ -x "$ROOT/build/engine/bin/mkntfs" ] || "$ROOT/scripts/build-engine.sh"
mkdir -p "$W" "$MNT"
D="$W/libntfsbridge.dylib"
if [ ! -f "$D" ] || [ "$ROOT/Engine/ntfsbridge.c" -nt "$D" ] || [ "$ROOT/Engine/ntfsbridge.h" -nt "$D" ]; then
  echo "Building $D"
  clang -dynamiclib -arch arm64 -mmacosx-version-min=15.4 -std=gnu11 -O2 \
    -I"$ROOT/build/engine/include" -I"$ROOT/build/engine/include/ntfs-3g" -I"$ROOT/Engine" \
    "$ROOT/Engine/ntfsbridge.c" "$ROOT/build/engine/lib/libntfs-3g.a" -framework CoreFoundation -o "$D"
fi
if [ -z "$IMG" ]; then
  IMG="$W/test.img"
  if [ ! -e "$IMG" ]; then
    echo "Creating 512 MiB NTFS image $IMG"
    truncate -s 512m "$IMG"
    "$ROOT/build/engine/bin/mkntfs" -F -Q -L NTFSBRIDGE "$IMG" >/dev/null 2>&1
  fi
fi
LOG="$W/server.log"
/usr/bin/python3 "$ROOT/Tools/webdav-test/ntfs_webdav.py" "$IMG" --port "$PORT" ${EXTRA[@]+"${EXTRA[@]}"} >"$LOG" 2>&1 &
SRV=$!
MOUNTED=0
cleanup() {
  trap '' INT TERM
  if [ "$MOUNTED" = 1 ]; then
    echo; echo "Unmounting $MNT"
    umount "$MNT" 2>/dev/null || { sleep 1; umount -f "$MNT" 2>/dev/null || echo "WARNING: could not unmount $MNT (close Finder windows / files using it)"; }
  fi
  kill -INT "$SRV" 2>/dev/null || true
  RC=0; wait "$SRV" || RC=$?
  tail -n 2 "$LOG"
  [ "$RC" = 0 ] || echo "SERVER UNMOUNT FAILED (rc=$RC): the image may still carry the in-use flag"
  echo "--- ntfsfix -n $IMG"
  if "$ROOT/build/engine/bin/ntfsfix" -n "$IMG"; then echo "VERDICT: image consistent (ntfsfix -n OK)"; else echo "VERDICT: ntfsfix -n REPORTED PROBLEMS"; fi
  exit 0
}
trap cleanup INT TERM
for _ in $(seq 1 50); do grep -q '^READY' "$LOG" 2>/dev/null && break; kill -0 "$SRV" 2>/dev/null || { cat "$LOG"; exit 1; }; sleep 0.2; done
cat "$LOG"
URL="http://127.0.0.1:$PORT/"
if mount_webdav -S -v NTFSBRIDGE "$URL" "$MNT" 2>"$W/mount.err"; then
  MOUNTED=1; echo "Mounted at $MNT"; open "$MNT"
else
  cat "$W/mount.err"
  echo "mount_webdav failed. In Finder: Go > Connect to Server... > $URL > Connect (Guest)."
fi
echo "Press Ctrl-C to unmount and stop."
while kill -0 "$SRV" 2>/dev/null; do sleep 1; done
cleanup
