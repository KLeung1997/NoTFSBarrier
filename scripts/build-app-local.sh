#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds a LOCAL, ad-hoc-signed NoTFSBarrier.app (compatibility mode only) at build/NoTFSBarrier.app.
# No Apple account, provisioning or network. The FSKit extension is removed from the copy: it cannot load without the
# paid-team entitlement and must not be ad-hoc signed with a restricted entitlement.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
scripts/dev-build.sh --no-sign >build/app-local-build.log 2>&1 || { tail -30 build/app-local-build.log >&2; echo "build failed (see build/app-local-build.log)" >&2; exit 1; }
SRC="build/DerivedData/Build/Products/Debug/NoTFSBarrier.app"
OUT="build/NoTFSBarrier.app"
rm -rf "$OUT"
ditto "$SRC" "$OUT"
rm -rf "$OUT/Contents/Extensions" "$OUT/Contents/PlugIns"
PL="$OUT/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Delete :NBHarnessRoot" "$PL" 2>/dev/null || true
/usr/libexec/PlistBuddy -c "Add :NBHarnessRoot string $ROOT/Tools/webdav-test" "$PL"
codesign --force --sign - "$OUT"
echo "$ROOT/$OUT"
