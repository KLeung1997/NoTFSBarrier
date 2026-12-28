#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# DEVELOPER-ONLY. Benchmarks the WebDAV harness through the real macOS WebDAV mount, against its OWN
# throw-away image (build/perf), its own port and mount point, with --sim-hdd (modelled hard disk:
# 8 ms seek, 150 MB/s, 20 ms/sync). Never touches build/webdav or any device.
# Usage: scripts/bench-webdav.sh [--server PATH_TO_ntfs_webdav.py] [--port N] [--keep] [--only LETTERS] [--lib DYLIB] [--no-sim]
#   --server: needs a version with password login (older ones expect the token in the URL)
#   --no-sim: no modelled disk latency (shows the software overhead, i.e. what an SSD would see)
#   --lib: use this engine dylib as is (pins the engine for A/B runs); default builds build/perf from Engine/ sources
#   --only: run just these workloads (a b c d e f; c = ls+find; b/c/d/e need the earlier ones, f needs nothing)
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
P="$ROOT/build/perf"; SRVPY="$ROOT/Tools/webdav-test/ntfs_webdav.py"; PORT=18765; KEEP=0; ONLY=abcdef; PIN=; SIM=--sim-hdd
while [ $# -gt 0 ]; do case "$1" in
  --server) SRVPY="$2"; shift 2;; --port) PORT="$2"; shift 2;; --keep) KEEP=1; shift;; --only) ONLY="$2"; shift 2;; --lib) PIN="$2"; shift 2;; --no-sim) SIM=; shift;;
  *) echo "usage: $0 [--server PY] [--port N] [--keep]" >&2; exit 2;; esac; done
MNT="$P/mnt"; IMG="$P/bench.img"; SRC="$P/src"; LOG="$P/bench.log"; D="$P/libntfsbridge.dylib"
TOKEN="benchtoken$(LC_ALL=C tr -dc 'a-z0-9' </dev/urandom | head -c 20)"; TOKF="$P/token"   # the server reads it from a 0600 file, never from argv
SRV=""; MOUNTED=0
now() { perl -MTime::HiRes=time -e 'printf "%.3f\n", time'; }
cleanup() {
  trap '' INT TERM
  if [ "$MOUNTED" = 1 ]; then umount "$MNT" 2>/dev/null || { sleep 1; umount -f "$MNT" 2>/dev/null; }; fi
  if [ -n "$SRV" ]; then kill -INT "$SRV" 2>/dev/null; wait "$SRV" 2>/dev/null; fi
  rm -f "$TOKF"; if [ "$KEEP" = 0 ]; then rm -rf "$IMG" "$SRC" "$LOG"; rmdir "$MNT" 2>/dev/null; else echo "kept: $IMG $SRC $LOG"; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM

mkdir -p "$P/engine-src" "$MNT"
rm -f "$TOKF"; ( umask 077; printf '%s\n' "$TOKEN" >"$TOKF" )
[ -f "$ROOT/build/engine/lib/libntfs-3g.a" ] && [ -x "$ROOT/build/engine/bin/mkntfs" ] || "$ROOT/scripts/build-engine.sh"
# own engine copy: snapshot the sources first so a concurrent edit cannot break the build
if [ -n "$PIN" ]; then D="$PIN"
elif [ ! -f "$D" ] || [ "$ROOT/Engine/ntfsbridge.c" -nt "$P/engine-src/ntfsbridge.c" ]; then
  cp "$ROOT/Engine/ntfsbridge.c" "$ROOT/Engine/ntfsbridge.h" "$P/engine-src/"
  clang -dynamiclib -arch arm64 -mmacosx-version-min=15.4 -std=gnu11 -O2 \
    -I"$ROOT/build/engine/include" -I"$ROOT/build/engine/include/ntfs-3g" -I"$P/engine-src" \
    "$P/engine-src/ntfsbridge.c" "$ROOT/build/engine/lib/libntfs-3g.a" -framework CoreFoundation -o "$D" || exit 1
fi
rm -rf "$SRC" "$IMG"; mkdir -p "$SRC/tree"
truncate -s 2g "$IMG"; "$ROOT/build/engine/bin/mkntfs" -F -Q -L BENCH "$IMG" >/dev/null 2>&1 || exit 1
/usr/bin/python3 - "$SRC" <<'PY'
import os, sys
r = sys.argv[1]
with open(r + "/big.bin", "wb") as f:
    for _ in range(300): f.write(os.urandom(1 << 20))
for d in range(10):
    os.mkdir("%s/tree/d%02d" % (r, d))
    for i in range(50):
        open("%s/tree/d%02d/f%03d.dat" % (r, d, i), "wb").write(os.urandom(16384))
PY
# a 1000-entry directory, made offline through the engine (no WebDAV, no simulated latency)
/usr/bin/python3 -I - "$ROOT/Tools/webdav-test" "$IMG" "$D" <<'PY'
import sys; sys.path.insert(0, sys.argv[1])
import ntfs_webdav as W
S = W.Session(sys.argv[2], lib=W.load_lib(sys.argv[3]))
e, d = S.create(S.root, "big1000", True); assert not e
for i in range(1000):
    e, _ = S.create(d.ref, "entry%04d.txt" % i, False); assert not e
print("prep close", S.close())
PY
head -c 3000 /dev/urandom > "$SRC/small.txt"
start_server() {
  /usr/bin/python3 "$SRVPY" "$IMG" --port "$PORT" --token-file "$TOKF" --lib "$D" $SIM --stats-interval 0 >>"$LOG" 2>&1 &
  SRV=$!
  for _ in $(seq 1 50); do tail -n 3 "$LOG" | grep -q '^READY' && return; kill -0 "$SRV" 2>/dev/null || { cat "$LOG"; SRV=""; exit 1; }; sleep 0.2; done
}
stop_server() { kill -INT "$SRV"; wait "$SRV"; SRVRC=$?; SRV=""; }
start_server
URL="http://127.0.0.1:$PORT/"
domount() { /usr/bin/python3 "$ROOT/Tools/webdav-test/mount_private.py" "$TOKF" BENCH "$URL" "$MNT" 2>"$P/mount.err" || { cat "$P/mount.err"; exit 1; }; MOUNTED=1; }
doumount() { umount "$MNT" 2>/dev/null || { sleep 1; umount -f "$MNT"; }; MOUNTED=0; }
domount; V="$MNT"
stat_mark() { local n; n=$(grep -c '^STATS' "$LOG"); kill -USR1 "$SRV"; for _ in $(seq 1 50); do [ "$(grep -c '^STATS' "$LOG")" -gt "$n" ] && return; sleep 0.1; done; }
run() {  # name, cmd...   (remounts first; COLD=1 also restarts the server = cold engine caches)
  local name="$1"; shift; local COLD="${COLDALL:-0}"; case "$name" in c1*|d*|e*|f*) COLD=1;; esac
  case "$ONLY" in *"${name:0:1}"*) ;; *) return;; esac
  doumount; [ "$COLD" = 1 ] && { stop_server; start_server; }; domount; stat_mark
  local t0 t1; t0=$(now); "$@" >/dev/null 2>&1; local rc=$?; t1=$(now)
  stat_mark
  printf "%-26s wall %7.2fs rc=%d\n  %s\n" "$name" "$(echo "$t1 - $t0" | bc)" "$rc" "$(grep '^STATS' "$LOG" | tail -n 1)"
}
echo "server: $SRVPY  (${SIM:-no simulated latency})"
run "a) cp 300MiB in"           cp "$SRC/big.bin" "$V/big.bin"
run "b) cp -R 500 x 16KiB"      cp -R "$SRC/tree" "$V/tree"
run "c1) ls -lR tree"           ls -lR "$V/tree"
run "c2) find tree"             find "$V/tree"
run "d) read 300MiB back"       cp "$V/big.bin" "$P/readback.bin"
[ -f "$P/readback.bin" ] && { cmp -s "$SRC/big.bin" "$P/readback.bin" && echo "  (readback identical)" || echo "  READBACK MISMATCH"; }
rm -f "$P/readback.bin"
run "f) cp 3KB into 1000-entry dir" cp "$SRC/small.txt" "$V/big1000/new.txt"
run "e) rm -r tree"             rm -r "$V/tree"
doumount
stop_server; RC=$SRVRC
echo "shutdown rc=$RC; $(tail -n 1 "$LOG")"
"$ROOT/build/engine/bin/ntfsfix" -n "$IMG" >/dev/null 2>&1 && echo "ntfsfix -n: consistent" || echo "ntfsfix -n: PROBLEMS"
