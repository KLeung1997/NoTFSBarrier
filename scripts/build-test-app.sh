#!/bin/bash
# DEVELOPER-ONLY: compile the click-to-use test app (AppleScript applet) into build/NTFSBridge Test.app
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
APP="$ROOT/build/NTFSBridge Test.app"
SRC="$(mktemp -d)/NTFSBridgeTest.applescript"
chmod +x "$ROOT/Tools/webdav-test/nbctl.sh"
sed "s|@@NBCTL@@|$ROOT/Tools/webdav-test/nbctl.sh|" "$ROOT/Tools/webdav-test/gui/NTFSBridgeTest.applescript" >"$SRC"
rm -rf "$APP"
osacompile -s -o "$APP" "$SRC"
rm -rf "$(dirname "$SRC")"
echo "$APP"
