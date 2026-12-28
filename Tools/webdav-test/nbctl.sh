#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# DEVELOPER-ONLY TEST HARNESS -- NOT THE PRODUCT.
# Non-interactive session helper behind the "NoTFSBarrier Test" click-to-use app (see README.md).
#   nbctl.sh list                         id<TAB>kind<TAB>name<TAB>size<TAB>node  (image + attached NTFS partitions)
#   nbctl.sh start <id> ro|rw             always as the normal user (every subcommand refuses root). device: the server
#                                         gets the fd from /usr/libexec/authopen, so macOS shows its own authorization dialog
#   nbctl.sh mount                        (user) mount the running server in Finder-visible build/webdav/mnt/<name>
#   nbctl.sh stop                         (user) unmount, stop server cleanly, restore macOS mount, fsck image. Idempotent.
#   nbctl.sh status                       state=... plus safe=safe|busy|error|unknown: safe means nothing is pending and the volume
#                                         is marked clean, so the drive could be unplugged right now (server idle-quiesces after 5 s)
# Output on stdout is key=value lines; problems go to stderr with a non-zero exit (stop: 2 = files still open,
# 3 = server still shutting down). NBCTL_DRY_RUN=1 prints what a device `start` would run and runs nothing.
# State (one session at a time) lives in build/webdav/run/ (mode 700, owned by the invoking user). The session token is in
# run/token (mode 600) and is handed to the server as --token-file; it is never on a command line or in a log.
# NBCTL_WORKDIR_FOR_TEST=/abs/dir replaces build/webdav (image sessions only; refused for devices) so tests cannot collide
# with a real session.
set -uo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
W="$ROOT/build/webdav"; TESTDIR=""
if [ -n "${NBCTL_WORKDIR_FOR_TEST:-}" ]; then
  case "$NBCTL_WORKDIR_FOR_TEST" in /*) W="${NBCTL_WORKDIR_FOR_TEST%/}"; TESTDIR=1 ;; *) echo "NBCTL_WORKDIR_FOR_TEST must be an absolute path" >&2; exit 1 ;; esac
fi
RUN="$W/run"
STATE="$RUN/session"; LOG="$RUN/server.log"; STOPF="$RUN/stop"; EXITF="$RUN/exit"; TOKF="$RUN/token"; SAFEF="$RUN/safe"
IMG="$W/test.img"; HARNESS="$ROOT/Tools/webdav-test/ntfs_webdav.py"; DYLIB="$W/libntfsbridge.dylib"
DRY="${NBCTL_DRY_RUN:-}"
READY_TIMEOUT="${NBCTL_READY_TIMEOUT:-1800}"   # seconds; a 16 TB volume is slow to mount
STOP_TIMEOUT="${NBCTL_STOP_TIMEOUT:-1800}"

die() { echo "$*" >&2; exit 1; }
# never root, for any subcommand (a dry run only prints)
[ -n "$DRY" ] || [ "$(id -u)" != 0 ] || die "run as your normal user, not root; macOS asks for authorization itself"

# ---- state file: key=value lines, never eval'd ------------------------------------------------------------
# The key list is unchanged on purpose: a session started by an OLDER nbctl (which kept the token in `token`) must still
# be stoppable/describable. New sessions leave `token` empty (the secret lives in $TOKF); `uid`/`gid` are legacy, unused.
KEYS="phase pid port token kind id mode unmounted mname label uid gid mounted"
sget() { sed -n "s/^$1=//p" "$STATE" 2>/dev/null | head -1; }
load() {
  for k in $KEYS; do printf -v "S_$k" '%s' "$(sget "$k")"; done
  [ -z "$TESTDIR" ] || [ "$S_kind" = image ] || die "refusing: NBCTL_WORKDIR_FOR_TEST is only for image sessions"
}
save() {
  local t="$STATE.tmp" k v
  : >"$t"; chmod 600 "$t"
  for k in $KEYS; do v="S_$k"; printf '%s=%s\n' "$k" "${!v:-}" >>"$t"; done
  mv -f "$t" "$STATE"
}
alive() { [ -n "${1:-}" ] && ps -p "$1" -o command= 2>/dev/null | grep -q ntfs_webdav; }
is_mounted() { /sbin/mount | grep -qF " on $MNT ("; }
clean_run() { rm -f "$STATE" "$STATE.tmp" "$LOG" "$STOPF" "$EXITF" "$TOKF" "$SAFEF" "$SAFEF.tmp" "$RUN/mount.err"; }

# ---- PLIST parsing (diskutil -plist via plistlib; never human-readable output) -------------------------------
PYTOOL=$(cat <<'PY'
import plistlib, re, subprocess, sys, os
def du(*a):
    return plistlib.loads(subprocess.run(["/usr/sbin/diskutil", *a], capture_output=True, check=True).stdout)
def human(n):
    n = float(n)
    for u in ("bytes", "KB", "MB", "GB", "TB", "PB"):
        if n < 1000 or u == "PB":
            return ("%d %s" % (n, u)) if u == "bytes" else "%.1f %s" % (n, u)
        n /= 1000
def clean(s):
    return re.sub(r"[\t\r\n]+", " ", s or "").strip()
def ntfs_info(ident):
    """None unless ident is a PARTITION (not a whole disk, not the boot volume) whose filesystem is NTFS."""
    if not re.fullmatch(r"disk[0-9]+s[0-9]+", ident):
        return None
    i = du("info", "-plist", ident)
    if i.get("WholeDisk") or str(i.get("FilesystemType", "")).lower() != "ntfs" or i.get("MountPoint") == "/":
        return None
    return {"label": clean(i.get("VolumeName")) or "Untitled", "size": int(i.get("Size") or i.get("TotalSize") or 0),
            "mount": i.get("MountPoint") or ""}
if sys.argv[1] == "list":
    img = sys.argv[2]
    print("image\timage\tNoTFSBarrier safe test image\t%s\t-" % human(os.path.getsize(img)))
    for d in du("list", "-plist").get("AllDisksAndPartitions", []):
        for p in d.get("Partitions", []):          # partitions only: whole disks and APFS volumes never appear
            if p.get("Content") not in ("Microsoft Basic Data", "Windows_NTFS"):
                continue
            n = ntfs_info(p["DeviceIdentifier"])
            if n:
                print("%s\tdevice\t%s\t%s\t/dev/%s" % (p["DeviceIdentifier"], n["label"], human(n["size"]), p["DeviceIdentifier"]))
elif sys.argv[1] == "info":
    n = ntfs_info(sys.argv[2])
    if not n:
        sys.exit(1)
    print("label=%s\nsize=%s\nhsize=%s\nmount=%s" % (n["label"], n["size"], human(n["size"]), n["mount"]))
PY
)

ensure_build() {   # as the normal user only; all chatter to stderr so stdout stays machine-readable
  [ -f "$ROOT/build/engine/lib/libntfs-3g.a" ] && [ -x "$ROOT/build/engine/bin/mkntfs" ] || "$ROOT/scripts/build-engine.sh" >&2 || die "engine build failed"
  mkdir -p "$W"
  if [ ! -e "$STATE" ] && { [ ! -f "$DYLIB" ] || [ "$ROOT/Engine/ntfsbridge.c" -nt "$DYLIB" ] || [ "$ROOT/Engine/ntfsbridge.h" -nt "$DYLIB" ]; }; then
    echo "Building $DYLIB" >&2   # never rebuilt under a running session
    clang -dynamiclib -arch arm64 -mmacosx-version-min=15.4 -std=gnu11 -O2 \
      -I"$ROOT/build/engine/include" -I"$ROOT/build/engine/include/ntfs-3g" -I"$ROOT/Engine" \
      "$ROOT/Engine/ntfsbridge.c" "$ROOT/build/engine/lib/libntfs-3g.a" -framework CoreFoundation -o "$DYLIB" >&2 || die "dylib build failed"
  fi
  if [ ! -e "$IMG" ]; then
    echo "Creating 512 MiB NTFS test image $IMG" >&2
    truncate -s 512m "$IMG" && "$ROOT/build/engine/bin/mkntfs" -F -Q -L NTFSBRIDGE "$IMG" >/dev/null 2>&1 || die "could not create test image"
  fi
}

cmd_list() { ensure_build; /usr/bin/python3 -c "$PYTOOL" list "$IMG"; }

# ---- start ---------------------------------------------------------------------------------------------------
abort_start() {   # undo a half-done start; print the reason
  local why="$1"
  [ -n "${S_pid:-}" ] && alive "$S_pid" && { touch "$STOPF" 2>/dev/null; sleep 2; alive "$S_pid" && kill -TERM "$S_pid" 2>/dev/null; }
  if [ "${S_unmounted:-0}" = 1 ]; then
    diskutil mount "$S_id" >/dev/null 2>&1 && why="$why
(macOS's own mount of the drive was restored.)" || why="$why
(WARNING: could not re-mount the drive for macOS; reconnect it or use Disk Utility > Mount.)"
  fi
  clean_run
  echo "$why" >&2; exit 1
}

start_hint() {
  if grep -q 'authorization cancelled or denied' "$LOG" 2>/dev/null; then
    printf '\n\nAuthorization was cancelled or denied, so the drive was not opened.'
  elif grep -q 'Operation not permitted' "$LOG" 2>/dev/null; then
    printf '\n\nmacOS privacy protection blocked access to the drive, even through authopen. Open System Settings > Privacy & Security > Full Disk Access (or Removable Volumes, if listed), allow "NoTFSBarrier Test", then quit and reopen this app.'
  fi
}

cmd_start() {
  local id="${1:-}" mode="${2:-}" uid="" gid=""   # extra args (old UID GID) are ignored
  [ "$mode" = ro ] || [ "$mode" = rw ] || die "usage: start <id> ro|rw"
  local kind target label="NTFSBRIDGE" mname="ntfsbridge" hsize=""
  if [ "$id" = image ]; then
    kind=image; target="$IMG"
    [ -z "$DRY" ] && ensure_build
  else
    kind=device
    [ -z "$TESTDIR" ] || die "refusing: NBCTL_WORKDIR_FOR_TEST is only for the image, never for a device"
    [[ "$id" =~ ^disk[0-9]+s[0-9]+$ ]] || die "refusing: '$id' is not a partition identifier (diskNsM)"
    local info; info=$(/usr/bin/python3 -c "$PYTOOL" info "$id") || die "refusing: $id is not an NTFS partition (whole disks, boot volume and other filesystems are never opened)"
    label=$(printf '%s\n' "$info" | sed -n 's/^label=//p'); hsize=$(printf '%s\n' "$info" | sed -n 's/^hsize=//p')
    S_mnt_now=$(printf '%s\n' "$info" | sed -n 's/^mount=//p')
    target="/dev/r$id"; mname="$id"
  fi
  [ -f "$DYLIB" ] || [ -n "$DRY" ] || die "engine library missing: run '$0 list' once as the normal user first"

  # server command (shared by the real run and the dry run). setsid so it survives the launching shell/authorization helper.
  local SETSID='import os,sys;os.setsid();os.execv("/bin/sh",["sh","-c"]+sys.argv[1:])'
  local WRAP='umask 022; "$@"; echo $? >"$0"' 
  local port token="${DRY:+TOKEN}"; port="${DRY:+PORT}"
  if [ -z "$DRY" ]; then
    port=$(/usr/bin/python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1])')
    token=$(/usr/bin/python3 -c 'import secrets;print(secrets.token_urlsafe(24))')
  fi
  local args=("$target" --port "$port" --token-file "$TOKF" --stop-file "$STOPF" --status-file "$SAFEF" --lib "$DYLIB")
  if [ "$kind" = image ]; then [ "$mode" = ro ] && args+=(--ro)
  else args+=(--allow-device); [ "$mode" = rw ] && args+=(--rw); fi

  if [ -n "$DRY" ]; then
    echo "# DRY RUN: nothing below is executed. target=$id kind=$kind mode=$mode label=$label size=$hsize"
    echo "# precondition: no session state file at $STATE (else start refuses)"
    echo "# runs as the normal user (never root); the server asks macOS for the device via /usr/libexec/authopen (authorization dialog)"
    printf '+ '; printf '%q ' install -d -m 700 "$RUN"; echo
    echo "+ (umask 077; random token > $TOKF)   # mode 600, read by the server once; never on a command line"
    if [ "$mode" = rw ] && [ "$kind" = device ]; then
      if [ -n "${S_mnt_now:-}" ]; then printf '+ '; printf '%q ' diskutil unmount "$id"; echo "   # macOS mount at $S_mnt_now (not unmountDisk, no force; abort if it fails)"
      else echo "# (macOS has no mount of $id right now: nothing to unmount)"; fi
    fi
    printf '+ '; printf '%q ' /usr/bin/python3 -c "$SETSID" "$WRAP" "$EXITF" /usr/bin/python3 "$HARNESS" "${args[@]}"
    echo ">$LOG 2>&1 </dev/null &   # then wait up to ${READY_TIMEOUT}s for a READY line, report mode granted"
    [ "$kind" = device ] && { printf '+ (only if start fails after we unmounted) '; printf '%q ' diskutil mount "$id"; echo; }
    return 0
  fi

  # claim the single session slot atomically
  [ -L "$RUN" ] && die "refusing: $RUN is a symlink"
  mkdir -p "$RUN" && chmod 700 "$RUN" || die "cannot create $RUN"
  if ! ( set -o noclobber; : >"$STATE" ) 2>/dev/null; then
    die "A session is already active or was not closed (run: nbctl.sh status / stop). Only one session at a time."
  fi
  S_phase=starting S_pid="" S_port=$port S_token="" S_kind=$kind S_id=$id S_mode=$mode S_unmounted=0
  S_mname=$mname S_label=$label S_uid="" S_gid="" S_mounted=0
  rm -f "$STOPF" "$EXITF" "$TOKF" "$SAFEF"
  : >"$LOG"; chmod 600 "$LOG"
  ( umask 077; printf '%s\n' "$token" >"$TOKF" ) || abort_start "could not write the session token file"
  save

  if [ "$kind" = device ] && [ "$mode" = rw ] && [ -n "${S_mnt_now:-}" ]; then
    S_unmounted=1; save   # recorded first so a crash here still lets `stop` restore the mount
    diskutil unmount "$id" >"$LOG.um" 2>&1 || { local m; m=$(cat "$LOG.um"); rm -f "$LOG.um"; S_unmounted=0; abort_start "Could not unmount macOS's own mount of this drive (files may be open on it). Nothing was changed.
$m"; }
    rm -f "$LOG.um"
  fi

  /usr/bin/python3 -c "$SETSID" "$WRAP" "$EXITF" /usr/bin/python3 "$HARNESS" "${args[@]}" >"$LOG" 2>&1 </dev/null &
  S_pid=$!; save
  local n=0 max=$((READY_TIMEOUT * 2))
  until grep -q '^READY' "$LOG" 2>/dev/null; do
    alive "$S_pid" || abort_start "The server failed to start:
$(tail -n 8 "$LOG" 2>/dev/null)$(start_hint)"
    n=$((n + 1)); [ "$n" -gt "$max" ] && abort_start "Timed out after ${READY_TIMEOUT}s waiting for the drive to open."
    sleep 0.5
  done
  local granted reason
  grep -q '^READY .* read_only=False' "$LOG" && granted=rw || granted=ro
  reason=$(sed -n 's/^READ-ONLY: \(.*\)\. All modifying requests will get 403\.$/\1/p' "$LOG" | head -1)
  S_phase=running S_mode=$granted; save
  echo "mode=$granted"; echo "requested=$mode"; echo "reason=$reason"; echo "label=$label"
}

# ---- mount / stop / status -----------------------------------------------------------------------------------
cmd_mount() {
  [ -e "$STATE" ] || die "no session is running (start one first)"
  load; MNT="$W/mnt/$S_mname"
  [ "$S_phase" = running ] && alive "$S_pid" || die "the server is not running; use stop to clean up"
  if ! is_mounted; then
    [ -s "$TOKF" ] || die "the session token is missing; use stop to clean up"
    mkdir -p "$MNT"
    # -S is kept on purpose (see README "mount_webdav -S"): it makes df/Finder show 0 capacity and macOS unmounts at once
    # if the server is slow, but WITHOUT -S the first filesystem access after the mount stalls for 90 s (measured).
    # The secret goes to mount_webdav over a private terminal, so neither `mount` nor `ps` shows it.
    /usr/bin/python3 "$ROOT/Tools/webdav-test/mount_private.py" "$TOKF" "${S_label#-}" "http://127.0.0.1:$S_port/" "$MNT" 2>"$RUN/mount.err" \
      || { local m; m=$(cat "$RUN/mount.err"); rm -f "$RUN/mount.err"; die "mount_webdav failed: $m
If this drive was opened by an older version of NoTFSBarrier, eject it and open it again."; }
    rm -f "$RUN/mount.err"
  fi
  S_mounted=1; save
  [ -n "${NBCTL_NO_OPEN:-}" ] || open "$MNT"
  echo "mountpoint=$MNT"
}

cmd_stop() {
  [ -e "$STATE" ] || { echo "result=none"; return 0; }
  load; MNT="$W/mnt/$S_mname"
  if is_mounted; then
    umount "$MNT" 2>/dev/null || { echo "result=busy"; echo "Files on the drive are still open. Close them and try again." >&2; exit 2; }
  fi
  rmdir "$MNT" 2>/dev/null
  S_mounted=0; save
  local engine=na
  if alive "$S_pid"; then
    touch "$STOPF"
    local n=0
    while alive "$S_pid"; do
      n=$((n + 1)); [ "$n" -gt $((STOP_TIMEOUT * 2)) ] && { echo "result=timeout"; echo "The drive is still shutting down. Wait and try again." >&2; exit 3; }
      sleep 0.5
    done
  fi
  if [ -n "$S_pid" ]; then   # the server was started: its exit code is the engine's verdict
    local rc; rc=$(cat "$EXITF" 2>/dev/null)
    [ "$rc" = 0 ] && engine=ok || engine=failed
  fi
  local remount=na verdict=na
  if [ "$S_unmounted" = 1 ]; then
    diskutil mount "$S_id" >/dev/null 2>&1 && remount=ok || remount=failed
  fi
  if [ "$S_kind" = image ]; then
    "$ROOT/build/engine/bin/ntfsfix" -n "$IMG" >/dev/null 2>&1 && verdict=ok || verdict=problems
  fi
  clean_run
  echo "result=stopped"; echo "engine=$engine"; echo "remount=$remount"; echo "verdict=$verdict"; echo "kind=$S_kind"
}

cmd_status() {
  [ -e "$STATE" ] || { echo "state=none"; return 0; }
  load; MNT="$W/mnt/$S_mname"
  local st=stale; alive "$S_pid" && st=$S_phase
  local m=0; is_mounted && m=1
  local safe=unknown; [ "$st" = running ] && safe=$(head -1 "$SAFEF" 2>/dev/null)
  case "$safe" in safe|busy|error) ;; *) safe=unknown ;; esac
  local free="" total=""; [ "$st" = running ] && read -r free total < <(sed -n '2s/^\([0-9]\{1,\}\) \([0-9]\{1,\}\)$/\1 \2/p' "$SAFEF" 2>/dev/null)
  echo "state=$st"; echo "safe=$safe"; echo "kind=$S_kind"; echo "id=$S_id"; echo "label=$S_label"; echo "mode=$S_mode"; echo "mounted=$m"; echo "mountpoint=$MNT"
  echo "free=$free"; echo "total=$total"   # bytes, as of the last idle moment; empty if unknown
}

case "${1:-}" in
  list) cmd_list ;;
  start) shift; cmd_start "$@" ;;
  mount) cmd_mount ;;
  stop) cmd_stop ;;
  status) cmd_status ;;
  *) die "usage: $0 list | start <id> ro|rw | mount | stop | status" ;;
esac
