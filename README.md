# NoTFSBarrier

[![tests](https://github.com/KLeung1997/NoTFSBarrier/actions/workflows/tests.yml/badge.svg)](https://github.com/KLeung1997/NoTFSBarrier/actions/workflows/tests.yml)

NoTFSBarrier lets a Mac with Apple silicon read and write NTFS drives. It does not use macFUSE, kernel extensions or a change to System Integrity Protection (SIP). It is a menu bar app built on libntfs-3g.

<img src="docs/panel.png" width="360" alt="The NoTFSBarrier panel: a drive that is idle and safe to unplug, with its free space, and a second drive that is not mounted">

*The panel, drawn with sample data.*

It is not a finished product. It is not a native macOS file system driver yet (see [Native driver](#native-driver-fskit)). There is no installer, and you build it yourself.

## Status and safety

> **Experimental, pre-release software.**
>
> - Back up the drive first. Start with a drive whose contents you can afford to lose.
> - There is no signed or notarized build. You build it from source with Xcode.
> - The author tested it on macOS 26 on Apple silicon. Nothing else has been tested.
> - The engine (libntfs-3g) has no journal. If a write is interrupted (cable pulled, power loss, crash), the file being written can be lost. The drive can also be left needing Windows `chkdsk`.
> - NoTFSBarrier never repairs a drive. It never forces a mount and never clears a "dirty" or "hibernated" state. If a drive is not in a safe state, it opens read-only, or it is refused. The app shows the reason.
> - Always use **Eject** in the app before you unplug a drive.
> - It sends no data anywhere. It makes no network connections except to `127.0.0.1` on your own Mac. It has no telemetry.

## How it works

There are two ways for a drive to appear in Finder.

1. **Compatibility mode. This works today.** The menu bar app starts a helper on your Mac. The helper serves the drive as a WebDAV share on `127.0.0.1` (the loopback address, reachable only from your Mac). macOS mounts that share with its built-in WebDAV client. The helper uses the NTFS engine as a library. It does not run as root. The drive is opened through Apple's `authopen` tool, which shows a macOS authorization dialog.
2. **Native FSKit file system extension. This builds, but it has never been run.** Apple's FSKit module entitlement is not available to free personal developer teams. Running it needs a paid Apple Developer Program membership and a provisioning profile. The native driver does not work today. Do not expect it to.

Everything below describes compatibility mode unless it says otherwise. For the design, see [ARCHITECTURE.md](ARCHITECTURE.md).

## Requirements

- A Mac with Apple silicon. The build is arm64 only.
- macOS. The project file sets a minimum of macOS 15.4. The author tested macOS 26 only. Treat 15.4 to 25 as untested.
- Xcode. The author used Xcode 26.0. The app build calls `xcodebuild`, so the command line tools alone are not enough. Install Xcode from the App Store or from Apple's developer site.
- Python 3 at `/usr/bin/python3`. It comes with Xcode or the Xcode command line tools. The scripts call this exact path. The author used Python 3.9.6. No Python packages are needed.
- About 300 MB of free disk space for the build (the running tests need more, see [TESTING.md](TESTING.md)). Copying a large file to the drive needs about as much free space on the Mac again (see [Limitations](#limitations)).
- No Homebrew, no Rosetta, no Apple Developer account for compatibility mode.

## Quick start

Run these in Terminal.

```sh
git clone https://github.com/KLeung1997/NoTFSBarrier.git ntfsbridge
cd ntfsbridge
scripts/build-engine.sh
scripts/build-app-local.sh
open build/NoTFSBarrier.app
```

What the steps do:

- `scripts/build-engine.sh` checks the pinned libntfs-3g source tarball against its SHA-256 checksum, applies the small reviewed patch, and builds a static library into `build/engine`. It can be run again safely. It prints `engine up to date` if there is nothing to do.
- `scripts/build-app-local.sh` builds the app with Xcode, without code signing, and then signs it ad hoc. It prints the path of the app. The result is `build/NoTFSBarrier.app`. This script does not need an Apple account. It removes the FSKit extension from the app, because the extension cannot load without a paid-team entitlement.
- Keep the folder where it is. The app remembers the folder it was built from and calls the helper scripts in it. If you move or delete the folder, the app shows "NoTFSBarrier can't find its helper files". Build again in the new place.

## First run

1. Plug in your NTFS drive. Open the app. A drive icon appears in the menu bar. The app has no Dock icon and no main window.
2. Click the icon. The panel lists NTFS partitions that macOS can see. Only partitions are listed, not whole disks. Your Mac's boot volume is never listed.
3. Click **Mount** on the drive. This requests read/write.
4. The first time you do this for a drive, the app shows a warning: "Enable writing on ... ?". Read it. It says the software is experimental, that an interrupted write can damage the drive, and that the drive is marked "in use" while writing is on. Click **Enable writing on this drive** only if the drive is backed up. The app remembers your answer for that drive, identified by its volume UUID. A drive without a UUID is asked about every time. Choose **Cancel** to back out.
5. For read/write, the app first asks macOS to unmount its own read-only mount of the drive. If files on the drive are open, this fails and nothing is changed.
6. macOS shows an authorization dialog to open the drive. Enter your password or use Touch ID if asked. You have about five minutes to answer. If you cancel, the drive is not opened.
7. If macOS blocks access with a privacy message, see [Full Disk Access](#full-disk-access) below.
8. Wait. Large drives can take a few minutes to open. The row shows "Waiting for macOS permission..." and then "Opening drive...".
9. Finder opens the drive. Click **Open** in the panel to open it again.
10. When you are done, close Finder windows and files on the drive and click **Eject**. Then unplug the drive.

To mount without writing, open the "..." menu next to the drive and choose **Mount Read-only**. In that menu you can also choose **Forget write permission for this drive**.

Only one drive can be open at a time.

### What the status line means

| Menu bar icon | Panel text | Meaning |
|---|---|---|
| Plain drive | (no session) | Nothing is open. |
| Drive with a checkmark | "Idle: everything received is saved. Safe to unplug once your copies in Finder have finished." | The helper has written everything it received and cleared the in-use mark. |
| Solid drive, no checkmark | "In use: don't unplug" | A write may be pending. Do not unplug. |
| Solid drive, no checkmark | "Saving failed: don't unplug. Use Eject to close the drive." | A write or flush failed. Use Eject. |
| Drive with a minus | "Read-only", with "Writing was refused: ..." if you asked for read/write | The drive is open read-only. The reason follows the colon, then what to do about it. |
| Arrows | "Waiting for macOS permission...", "Opening drive...", "Ejecting..." | Working. |
| Drive with an exclamation mark | "Not closed properly last time. Eject to clean up." | A helper from an earlier run is still active. Click **Eject**. |

### About "safe to unplug when idle"

While a drive is open for writing, NoTFSBarrier sets the NTFS "dirty" flag on the drive. It is an in-use marker. If the drive is removed without a clean shutdown, the flag stays set. The next mount is then read-only, and Windows offers to scan the drive.

The flag is cleared on **Eject**. It is also cleared automatically after about 5 seconds with no activity. Before it clears the flag, the helper writes out all pending data and asks the drive to flush its cache. The panel then shows the idle text. The flag is set again before the next change.

Be careful with this feature:

- "Idle" covers only what the helper has received. A copy that is still running in Finder is not on the drive yet. Wait until Finder says the copy is finished.
- macOS's WebDAV client keeps its own cache. The project does not know whether that cache is flushed when the status turns to idle.
- **Eject remains the safest way to remove a drive.**
- A real cable pull while writing has only been tested by simulation, not on real hardware.

If you unplug a drive while the app is open, the app notices that the device is gone and closes the session. It tells you whether the drive was idle (consistent) or in use (files being copied may be incomplete, and the drive may open read-only until Windows has checked it).

### Full Disk Access

If macOS answers "Operation not permitted", the app shows: "macOS privacy protection blocked access to the drive. Open System Settings > Privacy & Security > Full Disk Access, allow NoTFSBarrier, then quit and reopen it."

1. Open System Settings > Privacy & Security > Full Disk Access.
2. Click the **+** button and add `build/NoTFSBarrier.app` from your checkout. Switch it on.
3. Quit NoTFSBarrier from its panel and open it again.
4. Try **Mount** again.

If "Removable Volumes" is listed in Privacy & Security, allowing the app there may also help. This is untested.

## If the drive opens read-only

NoTFSBarrier checks the drive before it allows writing. If any check fails, the drive opens read-only and the panel says "Read-only" and "Writing was refused: <reason>". The app never tries to repair the drive and has no option to force it.

| Reason shown | What it means | What to do |
|---|---|---|
| the volume's dirty flag is set (in use by another session, or unsafe removal; run chkdsk on Windows, or this is an image copied from a live session) | The drive was not shut down cleanly, by Windows or by NoTFSBarrier. Or it is still in use elsewhere. | Plug the drive into a Windows PC. Use Safely Remove first if it was in use. Run `chkdsk X: /f` (replace `X:` with the drive letter) or right-click the drive > Properties > Tools > Check. Then use it on the Mac again. |
| the NTFS journal is not clean (unsafe removal) | The drive was removed while Windows or another system was writing to it. | Same as above: run `chkdsk` on Windows. |
| the volume is hibernated or has Windows Fast Startup metadata | Windows saved part of its state to the drive instead of closing it fully. Writing from the Mac could corrupt that state. | On the PC, do a full shutdown, not "Shut down" with Fast Startup. Hold Shift while clicking Shut down, or use Restart. To stop it happening again, turn off Fast Startup in Windows: Control Panel > Power Options > Choose what the power buttons do. Then Safely Remove the drive. (This is general Windows advice, not something this project controls.) |
| the device is not writable | macOS gave a read-only handle, or the drive is write-protected (for example a lock switch). | Check the switch. Try again and allow the authorization dialog. |
| read-only was requested | You chose **Mount Read-only**. | Nothing is wrong. |

If a drive cannot be read at all, the app says "The drive could not be opened." and shows details. A damaged or non-NTFS volume is refused. It is not mounted.

After an unclean removal, the next NoTFSBarrier mount is read-only until Windows has checked the drive. This is intended.

## Troubleshooting

These are the messages the app and its helper print.

| Message | What it means and what to do |
|---|---|
| "Permission was not given, so the drive was not opened. Try again and choose Allow." | You cancelled or denied the macOS authorization dialog. Click **Mount** again and approve it. |
| "macOS privacy protection blocked access to the drive. Open System Settings > Privacy & Security > Full Disk Access, allow NoTFSBarrier, then quit and reopen it." | See [Full Disk Access](#full-disk-access). The raw details in the app may say `NoTFSBarrier Test` instead. That is an older name for the same app. Add `NoTFSBarrier`. |
| "Another drive is already open. Eject it first." | Only one drive can be open at a time. Eject the other one. |
| "macOS could not release the drive, probably because files on it are open. Close them and try again." | The app could not unmount macOS's own read-only mount. Close Finder windows and apps using the drive. Nothing was changed. |
| "The drive could not be opened." | Expand "Details". Common causes are in this table. |
| "Could not look for drives." | The helper script failed. Open "Details" to see why. Make sure the checkout folder is still in place. |
| "The drive could not be shown in Finder. ... The drive was closed again." / "The drive is still open: eject it." | The WebDAV mount failed. The app closed the session, or it stays open and you must click **Eject**. |
| "NoTFSBarrier can't find its helper files, so it can't open drives. Rebuild the app with scripts/build-app-local.sh." | The app cannot find `Tools/webdav-test/nbctl.sh`. You moved or deleted the checkout. Run the build script again. |
| "Some files on ... are still open. Close any apps and Finder windows using it, then try again." | Eject was refused because something uses the drive. Close it and click **Retry**. |
| "... is still shutting down. Wait a moment, then try again." | Writing out data for a large drive can take time. Wait, then click **Retry**. |
| "... was not shut down cleanly. It will open read-only next time, and Windows may ask to scan it." | The engine reported an error at shutdown. Run `chkdsk` on Windows. |
| "macOS could not re-open the drive. Unplug and reconnect it, or use Disk Utility > Mount." | After Eject, macOS did not re-mount its own read-only mount. Do what the message says. |
| "The consistency check reported problems. Run Windows' chkdsk on this drive." | Shown after ejecting the test image only. See [TESTING.md](TESTING.md). |
| "... is no longer open. If it was unplugged without Eject, it may open read-only next time." | The helper stopped. Plug the drive in again and check whether it opens read-only. |
| "A session is already active or was not closed ... Only one session at a time." | A previous run left a session behind. Open the app and click **Eject** on the drive. |
| "Timed out after ...s waiting for the drive to open." | Opening the drive took longer than 30 minutes. Try again. |
| `refusing: ... is not an NTFS partition (whole disks, boot volume and other filesystems are never opened)` | The helper only opens NTFS partitions. |
| `run as your normal user, not root; macOS asks for authorization itself` | You started a helper script with `sudo`. Do not use `sudo`. |

If the panel is empty ("No NTFS drives found. Plug one in and it will appear here."):

- The drive must have a partition table, and macOS must recognize the partition as NTFS. Whole-disk NTFS without a partition table is not listed.
- BitLocker-encrypted partitions are not NTFS as far as macOS can tell, so they are expected not to be listed. This has not been tested.
- Click away and open the panel again. It refreshes every 5 seconds while open and when a drive is mounted or unmounted.

To see the helper's log while a session is open, look at `build/webdav/run/server.log` in your checkout. The file is private to your user, and it is deleted when the session closes.

## Limitations

- **Finder shows zero capacity** for the drive. The share is mounted in a way that hides free space. Without this setting, the first access after mounting stalls for about 90 seconds on macOS 26. The author has not found a fix. The app's panel shows the real free space instead, updated whenever the drive is idle.
- **It is slower than a native driver.** Every operation goes through the WebDAV client and a local server.
- **Large copies need free space on the Mac.** macOS's WebDAV client stages uploads on the internal disk before sending them. Copying a large file needs about that much free space on the Mac.
- **One drive at a time.**
- **The session token is visible to other programs running as you.** The mount is a URL that contains a secret token. It appears in the mount table. Whether other user accounts on the same Mac can see it has not been checked. While a drive is open, any program that runs as your user can read it and reach the drive. Keep sessions short. See [SECURITY.md](SECURITY.md).
- **Names that differ only by letter case.** NTFS on Windows treats `File.txt` and `file.txt` as the same name, and the engine refuses to create a name that matches an existing one apart from case. Linux and WSL can create such pairs on the same NTFS volume. The engine can look them up exactly, but this has not been checked through Finder.
- **Not supported or not complete:**
  - Hard links, symbolic links, reparse point contents, extended attributes and alternate data streams were left out of the design ([FEASIBILITY.md](FEASIBILITY.md)). How compatibility mode presents them has not been verified. Do not rely on them.
  - Compressed files are read but cannot be written. Encrypted (EFS) files cannot be read or written.
  - File properties (PROPPATCH) are accepted and ignored. Server-side copy (WebDAV COPY) is not supported. Finder copies still work.
  - macOS adds hidden files such as `.DS_Store` to the drive.
- **Windows Fast Startup must be off on the PC** to get read/write. Otherwise the drive opens read-only.
- **No journaling.** See [Status and safety](#status-and-safety).
- **No installer.** You build from source. The app must stay next to the source checkout, because it calls helper scripts there.
- **Rename is not atomic across a crash.** An interrupted rename can leave a temporary name like `.nbtmp-xxxxxxxx` or an extra hard link. It does not lose the file.
- **Only NTFS partitions** on drives that macOS lists as partitions are supported.
- **Untested:** macOS 15.4 to 25, and a real unplug while writing. Intel Macs are not supported.

## Native driver (FSKit)

The repository contains a native file system extension in `FSExtension/`. It uses Apple's FSKit. It builds. It has never been run, so nothing about it is verified on a real drive or a real Mac.

It cannot run on a free personal developer team. Apple's FSKit module entitlement (`com.apple.developer.fskit.fsmodule`) needs a paid Apple Developer Program membership and a provisioning profile. Xcode refuses to provision it for a personal team.

To try it, you would need:

- A paid Apple Developer Program membership.
- A copy of `Config/Local.xcconfig.example` saved as `Config/Local.xcconfig`, with your team ID and a bundle prefix you can register.
- A build with `scripts/dev-build.sh` (signed), then enabling the extension in System Settings > General > Login Items & Extensions > File System Extensions.

Note that `scripts/build-app-local.sh` removes the extension from the app. It does not produce a native driver.

See [FEASIBILITY.md](FEASIBILITY.md) for what is known, what is reported by others, and what is unverified.

## Uninstall

1. Click **Eject** if a drive is open. Quit the app from its panel.
2. Delete the checkout folder. This also deletes the app, which lives in `build/`, and all build products and logs.
3. Open System Settings > Privacy & Security > Full Disk Access. Remove NoTFSBarrier if you added it.
4. Optional: remove the remembered write permissions. The app stores one setting outside the folder, in your user preferences under the identifier `org.ntfsbridge.NoTFSBarrier` (this is the default; a different prefix in `Config/Local.xcconfig` changes it). It is a list of volume UUIDs. Remove it with:

```sh
defaults delete org.ntfsbridge.NoTFSBarrier
```

The app does not install anything else, and does not install a login item, a daemon or a kernel extension. Running the app with `--selftest` may leave small `ntfsbridge.selftest.*.plist` files in `~/Library/Preferences`. You can delete them. macOS may also keep ordinary per-app data (such as window state) for the app. Nothing else is created by the project.

## Building and testing

- Build details and how the code is organized: [ARCHITECTURE.md](ARCHITECTURE.md).
- Running the tests, and a manual checklist for a real drive: [TESTING.md](TESTING.md).
- Contributing: [CONTRIBUTING.md](CONTRIBUTING.md).
- Reporting a vulnerability: [SECURITY.md](SECURITY.md).

## How this was built

Built with AI coding agents (Claude Code), with a second AI model reviewing changes. I specified the design, verified and tested the output, and ran it on real drives.

## Licence

NoTFSBarrier is distributed under the GNU General Public License, version 2 or (at your option) any later version (GPL-2.0-or-later). The full text of version 2 is in [LICENSE](LICENSE). The reason is that libntfs-3g is GPL-2.0-or-later and is statically linked into the program. Files in this repository are GPL-2.0-or-later unless stated otherwise. Third-party components are listed in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

There is no warranty, to the extent permitted by law. See sections 11 and 12 of the licence.

## Trademarks

NoTFSBarrier is an independent project. It is not affiliated with, endorsed by or sponsored by Microsoft, Tuxera or Apple. NTFS and Windows are trademarks of Microsoft. macOS, Finder and Xcode are trademarks of Apple. These names are used only to describe what the software works with.

## Acknowledgements

NoTFSBarrier is built on [ntfs-3g](https://github.com/tuxera/ntfs-3g) and its libntfs-3g library. Many thanks to Tuxera and the ntfs-3g authors and contributors, who have maintained it for many years. Their names are in the `AUTHORS` and `CREDITS` files of the ntfs-3g source release. See [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
