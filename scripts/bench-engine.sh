#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Device round-trip benchmark (simulated latency: no sleeping). Usage:
#   scripts/bench-engine.sh [variant] [workload-prefix]
# variant: "after" (default; the bridge as it is), "before" (same source compiled with
# -DNB_NO_CACHE: block cache and open-inode handle compiled out = the pre-optimisation
# device behaviour), or a path to another ntfsbridge.c to compare against.
# Env: NB_BENCH_SECTOR (512), NB_BENCH_SEEK_MS (8), NB_BENCH_BIG_GIB (256), NB_BENCH_TRACE=file.
# Everything stays under build/bench (images are sparse clones; nothing under build/webdav).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
"$ROOT/scripts/build-engine.sh" >/dev/null
VARIANT="${1:-after}"; ONLY="${2:-}"
OUT="$ROOT/build/bench"; mkdir -p "$OUT"
CF="-arch arm64 -mmacosx-version-min=15.4 -std=gnu11 -O2 -g -Wall -Wno-unused-parameter -Wno-sign-compare"
INC="-I$ROOT/build/engine/include -I$ROOT/Engine -I$ROOT/Tests/engine"
SRC="$ROOT/Engine/ntfsbridge.c"; DEF=""
case "$VARIANT" in
  after) ;;
  before) DEF="-DNB_NO_CACHE" ;;
  *) SRC="$VARIANT" ;;
esac
BIN="$OUT/bench_engine-$(basename "$VARIANT" .c)"
clang $CF $INC $DEF -c "$SRC" -o "$BIN-bridge.o"
clang $CF $INC -c "$ROOT/Tests/engine/bench_engine.c" -o "$BIN-bench.o"
clang $CF -o "$BIN" "$BIN-bench.o" "$BIN-bridge.o" "$ROOT/build/engine/lib/libntfs-3g.a" -framework CoreFoundation
echo "== variant: $VARIANT (sector ${NB_BENCH_SECTOR:-512}, seek ${NB_BENCH_SEEK_MS:-8} ms, 150 MB/s, sync 20 ms)"
"$BIN" "$ROOT" $ONLY
