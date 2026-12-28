#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds the engine if needed, builds the bridge + tests with ASan/UBSan and runs
# them. Exits non-zero on any failure. NB_SKIP_LARGE=1 skips the >4 GiB test;
# NB_ONLY=<substring> runs only matching scenarios.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
"$ROOT/scripts/build-engine.sh"
OUT="$ROOT/build/test-engine"
mkdir -p "$OUT" "$ROOT/build/test-images"
# AddressSanitizer is used when it works on this host. (Xcode 26 clang + macOS 26.x:
# the ASan runtime deadlocks during init, even for an empty main(); detected below.)
USE_GMALLOC=0
SAN="-fsanitize=undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
echo 'int main(void){return 0;}' > "$OUT/asan-probe.c"
if clang -arch arm64 -fsanitize=address "$OUT/asan-probe.c" -o "$OUT/asan-probe" 2>/dev/null; then
  "$OUT/asan-probe" & PROBE=$!
  for _ in 1 2 3 4 5 6; do sleep 0.5; kill -0 $PROBE 2>/dev/null || break; done
  if kill -0 $PROBE 2>/dev/null; then
    kill -9 $PROBE 2>/dev/null || true
    echo "NOTE: AddressSanitizer hangs on this host; using UBSan + Guard Malloc instead"
    USE_GMALLOC=1
  else
    SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
  fi
  wait $PROBE 2>/dev/null || true
fi
CFLAGS="-arch arm64 -mmacosx-version-min=15.4 -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare $SAN"
INC="-I$ROOT/build/engine/include -I$ROOT/Engine -I$ROOT/Tests/engine"
clang $CFLAGS $INC -DNB_SELFCHECK -c "$ROOT/Engine/ntfsbridge.c" -o "$OUT/ntfsbridge.o"
clang $CFLAGS $INC -c "$ROOT/Tests/engine/unsafe_images.c" -o "$OUT/unsafe_images.o"
clang $CFLAGS $INC -c "$ROOT/Tests/engine/test_engine.c" -o "$OUT/test_engine.o"
clang $CFLAGS -o "$OUT/test_engine" "$OUT/test_engine.o" "$OUT/unsafe_images.o" "$OUT/ntfsbridge.o" \
  "$ROOT/build/engine/lib/libntfs-3g.a" -framework CoreFoundation
# libntfs-3g itself is not sanitized; the bridge and tests are.
export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=0}"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"
export MallocScribble=1 MallocPreScribble=1
if [ "${USE_GMALLOC:-0}" = 1 ] && [ "${NB_GMALLOC:-1}" = 1 ]; then
  # Guard Malloc: every heap block (bridge, tests AND libntfs-3g) gets guard pages.
  export DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib
fi
STATUS=0
"$OUT/test_engine" "$ROOT" || STATUS=$?

# Cache on/off equivalence: the same deterministic workload, frozen clock, with the
# caches compiled in and compiled out (-DNB_NO_CACHE) must leave identical device bytes.
echo
echo "== cache equivalence (device bytes with caches compiled in vs -DNB_NO_CACHE)"
clang -arch arm64 -mmacosx-version-min=15.4 -dynamiclib "$ROOT/Tests/engine/fixedclock.c" -o "$OUT/fixedclock.dylib"
clang $CFLAGS $INC -DNB_NO_CACHE -c "$ROOT/Engine/ntfsbridge.c" -o "$OUT/ntfsbridge-nocache.o"
clang $CFLAGS $INC -c "$ROOT/Tests/engine/equiv_engine.c" -o "$OUT/equiv_engine.o"
clang $CFLAGS -o "$OUT/equiv_cache" "$OUT/equiv_engine.o" "$OUT/ntfsbridge.o" \
  "$ROOT/build/engine/lib/libntfs-3g.a" -framework CoreFoundation
clang $CFLAGS -o "$OUT/equiv_nocache" "$OUT/equiv_engine.o" "$OUT/ntfsbridge-nocache.o" \
  "$ROOT/build/engine/lib/libntfs-3g.a" -framework CoreFoundation
# '|| true' below: a failing run must reach the [ FAIL ] line that prints its output, not die silently under set -e.
for S in 512 4096; do
  for MODE in plain full; do
    BASE="$ROOT/build/test-images/equiv-base-$MODE-$S.img"; rm -f "$BASE"
    A=$(DYLD_INSERT_LIBRARIES="$OUT/fixedclock.dylib" "$OUT/equiv_cache" "$ROOT" $S "$BASE" "$ROOT/build/test-images/equiv-a-$S.img" $MODE 2>&1 | grep -v normalized | tail -2 | tr '\n' ' ') || true
    B=$(DYLD_INSERT_LIBRARIES="$OUT/fixedclock.dylib" "$OUT/equiv_nocache" "$ROOT" $S "$BASE" "$ROOT/build/test-images/equiv-b-$S.img" $MODE 2>&1 | grep -v normalized | tail -2 | tr '\n' ' ') || true
    HA=$(echo "$A" | sed "s/.*HASH //; s/ *\$//"); HB=$(echo "$B" | sed "s/.*HASH //; s/ *\$//")
    if [ -n "$HA" ] && [ ${#HA} -eq 64 ] && [ "$HA" = "$HB" ]; then
      echo "[ PASS ] equivalence $MODE sector $S: identical device bytes ($HA)"
      echo "         cache:    ${A%% HASH*}"; echo "         no cache: ${B%% HASH*}"
    else
      echo "[ FAIL ] equivalence $MODE sector $S: cache='$A' nocache='$B'"; STATUS=1
    fi
    # both result images must also be consistent for the vendored checkers. "full" starts from a bitmap-only
    # prefill (clusters marked used that no file owns), which ntfsresize rightly reports as "extra cluster in
    # $Bitmap": there the check is that the workload added NO other kind of mismatch (same total as the base).
    for IMG in "$ROOT/build/test-images/equiv-a-$S.img" "$ROOT/build/test-images/equiv-b-$S.img"; do
      FIXOK=0; "$ROOT/build/engine/bin/ntfsfix" -n "$IMG" >/dev/null 2>&1 && FIXOK=1
      RESRC=0; RES=$("$ROOT/build/engine/bin/ntfsresize" -i -f "$IMG" 2>&1) || RESRC=$?
      if [ "$MODE" = full ]; then
        BASERES=$("$ROOT/build/engine/bin/ntfsresize" -i -f "$BASE" 2>&1) || true
        NTOT=$(echo "$RES" | sed -n 's/.*Totally \([0-9]*\) cluster accounting.*/\1/p'); BTOT=$(echo "$BASERES" | sed -n 's/.*Totally \([0-9]*\) cluster accounting.*/\1/p')
        OTHER=$(echo "$RES" | grep "Cluster accounting failed" | grep -vc 'extra cluster in \$Bitmap') || true
        if [ $FIXOK = 1 ] && [ -n "$NTOT" ] && [ "$NTOT" = "$BTOT" ] && [ "$OTHER" = 0 ]; then
          echo "[ PASS ] fsck (full sector $S): ntfsfix -n clean; ntfsresize -i -f reports only the $NTOT prefilled clusters of the base ($(basename "$IMG"))"
        else
          echo "[ FAIL ] fsck (full sector $S): ntfsfix ok=$FIXOK, accounting mismatches $NTOT (base $BTOT), other kinds $OTHER on $(basename "$IMG")"; STATUS=1
        fi
      elif [ $FIXOK = 1 ] && [ $RESRC = 0 ]; then
        echo "[ PASS ] fsck (plain sector $S): ntfsfix -n and ntfsresize -i -f clean on $(basename "$IMG")"
      else
        echo "[ FAIL ] fsck (plain sector $S): ntfsfix -n ok=$FIXOK, ntfsresize -i -f rc=$RESRC on $(basename "$IMG")"; STATUS=1
      fi
    done
    rm -f "$ROOT/build/test-images/equiv-a-$S.img" "$ROOT/build/test-images/equiv-b-$S.img"
  done
done
exit $STATUS
