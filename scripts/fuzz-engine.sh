#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Deterministic mutation fuzzing of NTFS images through the bridge. NOT part of
# test-engine.sh. Usage: scripts/fuzz-engine.sh [iterations=300] [base-seed=1]
# A failing seed keeps its mutated image and log under build/fuzz/; rerun one seed with
#   scripts/fuzz-engine.sh 1 <seed>        (FUZZ_NOFORK=1 to run in-process, e.g. under lldb)
# FUZZ_ALARM=<s> per-iteration hang limit (20); FUZZ_OP=<name> force one structured mutation
# (indx-loop indx-flags indx-entry indx-hdr index-root attr runlist attrlist mftrec indx-ref).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ITERS="${1:-300}"; BASE="${2:-1}"
"$ROOT/scripts/build-engine.sh"
OUT="$ROOT/build/fuzz-bin"
mkdir -p "$OUT" "$ROOT/build/test-images"
# Same sanitizer selection as test-engine.sh (ASan hangs on some hosts: UBSan + Guard Malloc then).
USE_GMALLOC=0
SAN="-fsanitize=undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
echo 'int main(void){return 0;}' > "$OUT/asan-probe.c"
if clang -arch arm64 -fsanitize=address "$OUT/asan-probe.c" -o "$OUT/asan-probe" 2>/dev/null; then
  "$OUT/asan-probe" & PROBE=$!
  for _ in 1 2 3 4 5 6; do sleep 0.5; kill -0 $PROBE 2>/dev/null || break; done
  if kill -0 $PROBE 2>/dev/null; then kill -9 $PROBE 2>/dev/null || true; USE_GMALLOC=1
  else SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"; fi
  wait $PROBE 2>/dev/null || true
else USE_GMALLOC=1; fi
CFLAGS="-arch arm64 -mmacosx-version-min=15.4 -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-unused-result $SAN"
INC="-I$ROOT/build/engine/include -I$ROOT/Engine -I$ROOT/Tests/engine"
clang $CFLAGS $INC -DNB_SELFCHECK -c "$ROOT/Engine/ntfsbridge.c" -o "$OUT/ntfsbridge.o"
clang $CFLAGS $INC -c "$ROOT/Tests/engine/fuzz_engine.c" -o "$OUT/fuzz_engine.o"
clang $CFLAGS $INC -c "$ROOT/Tests/engine/unsafe_images.c" -o "$OUT/unsafe_images.o"
LIB="${NB_FUZZ_LIB:-$ROOT/build/engine/lib/libntfs-3g.a}"   # NB_FUZZ_LIB: negative controls against another library build
clang $CFLAGS -o "$OUT/fuzz_engine" "$OUT/fuzz_engine.o" "$OUT/unsafe_images.o" "$OUT/ntfsbridge.o" \
  "$LIB" -framework CoreFoundation
export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=0}"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"
export MallocScribble=1 MallocPreScribble=1
if [ "$USE_GMALLOC" = 1 ] && [ "${NB_GMALLOC:-1}" = 1 ]; then
  export DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib
fi
exec "$OUT/fuzz_engine" "$ROOT" "$ITERS" "$BASE"
