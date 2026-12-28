#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# DEVELOPER-ONLY: compile the click-to-use test app (AppleScript applet) into build/NoTFSBarrier Test.app
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
APP="$ROOT/build/NoTFSBarrier Test.app"
SRC="$(mktemp -d)/NoTFSBarrierTest.applescript"
chmod +x "$ROOT/Tools/webdav-test/nbctl.sh"
sed "s|@@NBCTL@@|$ROOT/Tools/webdav-test/nbctl.sh|" "$ROOT/Tools/webdav-test/gui/NoTFSBarrierTest.applescript" >"$SRC"
rm -rf "$APP"
osacompile -s -o "$APP" "$SRC"
rm -rf "$(dirname "$SRC")"
echo "$APP"
