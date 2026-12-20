-- DEVELOPER-ONLY TEST HARNESS -- NOT THE PRODUCT. Thin GUI over Tools/webdav-test/nbctl.sh.
-- @@NBCTL@@ is replaced with the absolute path of nbctl.sh by scripts/build-test-app.sh.
property appTitle : "NoTFSBarrier Test (developer harness)"
property nbctl : "@@NBCTL@@"
property leaveRunning : false

on run
	try
		mainFlow()
	on error errMsg number errNum
		if errNum is not -128 then showError(errMsg)
	end try
	-- quit runs the quit handler, which asks to eject if a session is still open
	quit
end run

on quit
	if not leaveRunning then
		try
			set sess to getKV(sh("status"), "state")
		on error
			set sess to "none"
		end try
		if sess is not "none" then
			set lbl to getKV(sh("status"), "label")
			try
				display dialog "The drive \"" & lbl & "\" is still open through this app. Eject it before quitting?" with title appTitle buttons {"Cancel", "Eject and Quit"} default button "Eject and Quit" with icon caution
			on error number -128
				return -- do not quit
			end try
			if not doEject() then return -- still open: stay running
		end if
	end if
	continue quit
end quit

on mainFlow()
	-- a) session already active?
	set sess to getKV(sh("status"), "state")
	if sess is not "none" then
		set lbl to getKV(sh("status"), "label")
		set md to getKV(sh("status"), "mode")
		set msg to "A session is already open: \"" & lbl & "\" (" & md & ")."
		if sess is "stale" then set msg to "A previous session was not closed properly: \"" & lbl & "\". Eject it to clean up."
		repeat
			set b to button returned of (display dialog msg with title appTitle buttons {"Quit", "Open in Finder", "Eject"} default button "Eject")
			if b is "Eject" then
				if doEject() then return
			else if b is "Open in Finder" then
				try
					sh("mount")
				on error errMsg
					showError(errMsg)
				end try
			else
				set leaveRunning to true
				return
			end if
		end repeat
	end if
	
	-- b) choose the target
	set listing to do shell script quoted form of nbctl & " list 2>&1"
	set ids to {}
	set kinds to {}
	set names to {}
	set sizes to {}
	set items_ to {}
	repeat with ln in paragraphs of listing
		set AppleScript's text item delimiters to tab
		set f to text items of (ln as text)
		set AppleScript's text item delimiters to ""
		if (count of f) is 5 then
			set end of ids to item 1 of f
			set end of kinds to item 2 of f
			set end of names to item 3 of f
			set end of sizes to item 4 of f
			-- every entry ends in " [<identifier>]" (disk7s2, or image): two volumes with the same label and size stay distinguishable
			if item 2 of f is "image" then
				set end of items_ to "Safe test image (disposable, " & item 4 of f & ")  [image]"
			else
				set end of items_ to (item 3 of f) & "  (" & (item 4 of f) & ", NTFS drive)  [" & (item 1 of f) & "]"
			end if
		end if
	end repeat
	if (count of ids) is 0 then error "Could not list drives:" & return & listing
	set pick to choose from list items_ with title appTitle with prompt "Which volume do you want to open?" default items {item 1 of items_} OK button name "Continue" cancel button name "Quit"
	if pick is false then return
	-- map back by the identifier token after the LAST "[" (the label may itself contain brackets), never by display text
	set AppleScript's text item delimiters to "["
	set pickId to last text item of (item 1 of pick as text)
	set AppleScript's text item delimiters to ""
	set pickId to text 1 thru -2 of pickId
	set idx to 0
	repeat with i from 1 to count of ids
		if (item i of ids) is pickId then set idx to i
	end repeat
	if idx is 0 then error "Could not match the chosen volume (" & pickId & ") to the list. Nothing was opened."
	set tid to item idx of ids
	set tkind to item idx of kinds
	set tname to item idx of names
	set tsize to item idx of sizes
	
	-- c) mode
	set m to button returned of (display dialog "Open \"" & tname & "\" how?" with title appTitle buttons {"Cancel", "Read & Write", "Read-only"} default button "Read-only" cancel button "Cancel")
	set want to "ro"
	if m is "Read & Write" then set want to "rw"
	
	-- d) warnings for read & write on a physical drive
	if want is "rw" and tkind is "device" then
		set warn to "This is experimental test software. Writing has never been tested on a physical drive." & linefeed & linefeed & ¬
			"• If the drive is unplugged, the Mac sleeps or crashes, or a write is interrupted, the volume can be left damaged or unmountable. There is no repair tool on the Mac; you would need Windows chkdsk." & linefeed & ¬
			"• While writing is enabled the drive is marked 'in use'. If it is not ejected with this app, it will open read-only next time and Windows will ask to scan it." & linefeed & ¬
			"• macOS will add hidden files such as .DS_Store and ._name to the drive." & linefeed & linefeed & ¬
			"Only continue if everything on this drive is backed up somewhere else."
		display dialog warn with title appTitle buttons {"Cancel", "Enable writing on this drive"} default button "Cancel" cancel button "Cancel" with icon caution
		display dialog "Enable writing on " & tname & " (" & tsize & ")?" with title appTitle buttons {"Cancel", "Enable writing"} default button "Cancel" cancel button "Cancel" with icon caution
	end if
	
	-- e) start
	set progress total steps to -1
	set progress description to "macOS will ask for permission to open the drive…"
	set progress additional description to "This can take a few minutes for large drives."
	set out to ""
	try
		with timeout of 7200 seconds
			-- runs as the normal user; for a drive the server asks macOS (authopen) for permission
			set out to do shell script quoted form of nbctl & " start " & quoted form of tid & " " & want & " 2>&1"
		end timeout
	on error errMsg number errNum
		set progress total steps to 0
		set progress description to ""
		set progress additional description to ""
		if errNum is -128 then return -- cancelled
		error errMsg number errNum
	end try
	set progress total steps to 0
	set progress description to ""
	set progress additional description to ""
	set granted to getKV(out, "mode")
	set reason to getKV(out, "reason")
	
	-- f) mount, then tell the truth about the mode
	try
		with timeout of 300 seconds
			do shell script "NBCTL_NO_OPEN=1 " & quoted form of nbctl & " mount 2>&1"
		end timeout
	on error errMsg
		showError(errMsg & return & return & "The drive will now be closed again.")
		doEject()
		return
	end try
	if granted is "rw" then
		set msg to "\"" & tname & "\" is open READ & WRITE."
	else if want is "rw" then
		set msg to "\"" & tname & "\" is open READ-ONLY, although Read & Write was requested." & return & return & "Reason: " & reason
	else
		set msg to "\"" & tname & "\" is open read-only."
	end if
	set msg to msg & return & return & "Use Eject when you are done. Do not unplug the drive before that."
	repeat
		set b to button returned of (display dialog msg with title appTitle buttons {"Open in Finder", "Eject"} default button "Open in Finder")
		if b is "Eject" then
			if doEject() then return
		else
			try
				sh("mount")
			on error errMsg
				showError(errMsg)
			end try
		end if
	end repeat
end mainFlow

-- g) eject; returns true when the session is over
on doEject()
	set res to ""
	try
		with timeout of 7200 seconds
			set res to do shell script quoted form of nbctl & " stop 2>&1"
		end timeout
	on error errMsg number errNum
		if errNum is 2 then
			display dialog "Some files on the drive are still open. Close them (and any Finder windows showing the drive) and try again." with title appTitle buttons {"OK"} default button "OK" with icon caution
		else if errNum is 3 then
			display dialog "The drive is still shutting down. Wait a moment and choose Eject again." with title appTitle buttons {"OK"} default button "OK" with icon caution
		else
			showError(errMsg)
		end if
		return false
	end try
	set engine to getKV(res, "engine")
	set remount to getKV(res, "remount")
	set verdict to getKV(res, "verdict")
	if engine is "failed" then
		display dialog "WARNING: the drive was not shut down cleanly; it will open read-only next time (Windows may ask to scan it)." with title appTitle buttons {"OK"} default button "OK" with icon stop
	else
		set msg to "Done. The drive was shut down cleanly."
		if remount is "ok" then set msg to msg & " macOS has opened it read-only again; eject it from Finder before unplugging."
		if verdict is "ok" then set msg to msg & " Consistency check: OK."
		if verdict is "problems" then set msg to msg & " WARNING: the consistency check reported problems."
		display dialog msg with title appTitle buttons {"OK"} default button "OK"
	end if
	if remount is "failed" then display dialog "macOS could not re-open the drive. Unplug and reconnect it, or use Disk Utility > Mount." with title appTitle buttons {"OK"} default button "OK" with icon caution
	return true
end doEject

on sh(subcmd)
	return do shell script quoted form of nbctl & " " & subcmd & " 2>&1"
end sh

on getKV(txt, k)
	repeat with ln in paragraphs of txt
		if (ln as text) starts with (k & "=") then
			-- an empty value ("reason=") has nothing after the "=": text N thru -1 would error
			if (length of (ln as text)) is (length of k) + 1 then return ""
			return text ((length of k) + 2) thru -1 of (ln as text)
		end if
	end repeat
	return ""
end getKV

on showError(msg)
	display dialog msg with title appTitle buttons {"OK"} default button "OK" with icon stop
end showError
