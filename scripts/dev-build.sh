#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Debug build of NoTFSBarrier into build/DerivedData.
#   --no-sign     build with CODE_SIGNING_ALLOWED=NO (compile check only)
#   --provision   pass -allowProvisioningUpdates (registers App IDs in YOUR
#                 Apple Developer account; only use when you mean to)
# Signing settings come from Config/Local.xcconfig (see Local.xcconfig.example).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
nosign=0; prov=0
for a in "$@"; do
  case "$a" in
    --no-sign) nosign=1 ;;
    --provision) prov=1 ;;
    *) echo "usage: $0 [--no-sign] [--provision]" >&2; exit 2 ;;
  esac
done
if [ $nosign = 0 ] && [ ! -f Config/Local.xcconfig ]; then
  echo "Config/Local.xcconfig missing: copy Config/Local.xcconfig.example and set DEVELOPMENT_TEAM, or use --no-sign" >&2
  exit 1
fi

scripts/build-engine.sh

args=(-project NoTFSBarrier.xcodeproj -scheme NoTFSBarrier -configuration Debug -derivedDataPath build/DerivedData)
[ $nosign = 1 ] && args+=(CODE_SIGNING_ALLOWED=NO)
[ $prov = 1 ] && args+=(-allowProvisioningUpdates)
xcodebuild "${args[@]}" build

echo "built: $ROOT/build/DerivedData/Build/Products/Debug/NoTFSBarrier.app"
