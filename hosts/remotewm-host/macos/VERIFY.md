# remotewm-host for macOS — first-run verification checklist

Work through this
list on a real Mac, in order, and record each result (✓ / ✗ + log excerpt) in the commit that fixes what fails. It
mirrors what was verified for Windows 11 (`git show f9dbabf`): enrolment over the mTLS tunnel, window list, capture
(PNG evidence), input, window actions, catalogue + launch, stats, awareness UI, install / uninstall.

Test matrix: at least macOS 14 (Sonoma) and macOS 15 (Sequoia), one Apple Silicon Retina machine; if available an
external non-Retina display and an Intel Mac. A second user account helps for 14.

Conventions: `MAC` = the Mac's host name or IP, `CTL` = a Linux machine with this repository built
(`remotewm-host-probe` target of the normal tree), `APP=~/Applications/RemoteWM\ Host.app/Contents/MacOS/remotewm-host`.

## 1. Build

1. Install the Command Line Tools (`xcode-select --install`) or Xcode, and Homebrew. Then
   `brew install cmake ninja protobuf openssl@3 googletest`.
2. `git clone` the repository to a path **without spaces**, then `hosts/remotewm-host/macos/build.sh` (optionally
   `build.sh <dir> Debug`). Expected: `built: …/build/mac-host/bin/remotewm-host.app`, no errors. Warnings in `src/*.mm` are
   bugs to fix (the code was written blind against the SDK documentation).
   - If the build fails inside `libs/`, `apps/companion` or `hosts/remotewm-host/common` on a Linux-only call, route
     it through `libs/base/include/remotewm/base/posix.h` (socket/accept/pipe flags, wake fd, random bytes).
   - If libc++ lacks a C++23 facility, `brew install llvm` and configure with
     `CC=$(brew --prefix llvm)/bin/clang CXX=$(brew --prefix llvm)/bin/clang++` (Objective-C++ still uses the SDK).
3. `build/mac-host/bin/remotewm_host_mac_tests` and `build/mac-host/bin/remotewm_host_tests` → all tests pass.
4. `codesign -dv --verbose=4 build/mac-host/bin/remotewm-host.app` → `Signature=adhoc`, `flags=0x10002(adhoc,runtime)`;
   `plutil -p build/mac-host/bin/remotewm-host.app/Contents/Info.plist` shows `LSUIElement => 1`.
5. `otool -L build/mac-host/bin/remotewm-host.app/Contents/MacOS/remotewm-host`: frameworks + Homebrew dylibs (fine for
   development; see 17 for releases).

## 2. Signing (do this before granting permissions)

A local ad-hoc signature is specific to a build. Use the same Apple Development identity and bundle ID for
updates. The first move to certificate signing can require new approvals. Matching designated requirements
across builds reduces identity changes but does not guarantee that macOS will retain every grant.

After building, finish any dependency bundling and path relocation **before** signing. From the checkout root,
run the following with Python 3.9 or later. The source must be a valid signed bundle (the default ad-hoc build
is fine). Use a new destination under the workspace build directory for each stage.

```sh
tool=hosts/remotewm-host/macos/sign-development.py
app=build/mac-host/bin/remotewm-host.app
python3 "$tool" "$app" "build/dev-1/RemoteWM Host.app"
python3 "$tool" "$app" "build/dev-1/RemoteWM Host.app" --sign
# After the next build, verify against the previous stage as well as the installed copy.
python3 "$tool" "$app" "build/dev-2/RemoteWM Host.app" --previous "build/dev-1/RemoteWM Host.app" --sign
```

Without `--sign` the tool only checks prerequisites. Signing requires exactly one valid Apple Development
identity and uses Keychain locally. Respond to any Keychain prompt yourself. It verifies the bundle with
`codesign --verify --deep --strict` and compares certificate-based designated requirements before publishing
the local stage. It never installs the app. The Host's `--install` also checks compatibility with an existing
certificate-signed copy before stopping it. Copying files manually bypasses that installer check.
Keep a rollback copy and use the verified signed stage for installation. Do not run the unsigned build over it.

## 3. Install

1. `build/mac-host/bin/remotewm-host.app/Contents/MacOS/remotewm-host --install`
   Expected: `Installed RemoteWM Host to /Users/<you>/Applications/RemoteWM Host.app`, a `login item:` line (`enabled`, or
   `requires approval`, or the LaunchAgent fallback line for an ad-hoc build), `Started.`
2. System Settings → General → Login Items: "RemoteWM Host" is listed under *Open at Login* (SMAppService) or *Allow in the
   Background* (LaunchAgent fallback). Approve it if asked.
3. A build copied from another machine or downloaded from the CI artifact is quarantined: run
   `xattr -dr com.apple.quarantine ~/Applications/RemoteWM\ Host.app` or right-click → Open once (Gatekeeper, unsigned).
4. `$APP --status` → `running: yes`, `installed: yes`, `login item: …`, the data and log paths, a fingerprint.

## 4. First start: permissions

Always start the app through Launch Services (`open ~/Applications/RemoteWM\ Host.app`, the login item, or Finder): when
the executable is started from Terminal, macOS attributes the permission requests to **Terminal**.

1. Open **RemoteWM → Permissions**. Confirm the displayed location and use **Reveal in Finder** to check the copy.
2. Click **Request Access** for Accessibility and Screen Recording. Approve each in **Privacy & Security**.
   On macOS 27 the panes are **Device Control and Data Access** and **Screen & System Audio Recording**.
   If macOS has already asked, use **Open System Settings** on that row. Verify each change on return or
   within two seconds. The Host should stay running between grants.
3. Choose **Restart RemoteWM Host** once when both are approved, even if a cached denial persists. If macOS
   already performed **Quit & Reopen**, skip a second restart when both permissions are active. Verify the
   setup window is gone and that **RemoteWM → Permissions** still opens for inspection.

   **If access is still denied after switching from ad-hoc to Apple Development signing**, an enabled
   switch may belong to the old copy. Use **Reveal in Finder** to identify the running app. In the affected
   privacy pane only, remove the stale RemoteWM Host entry with **–**, add that exact app with **+**, and
   enable it. Restart the Host once after both grants are enabled. **Quit & Reopen** counts as that restart.

4. Negative check (before granting, or after revoking with `tccutil reset ScreenCapture <bundle id>`): a controller's
   hello_ack reason contains `screen_recording_permission_required` and frames are not offered; window requests
   answer `accessibility_required` when Accessibility is missing. Log line `permissions` shows the state at start.
5. macOS 15 re-asks for Screen Recording periodically ("…is requesting to bypass the system private window
   picker"): note the date and whether capture stops (log `capture.declined`).

## 5. Network

1. `lsof -nP -iTCP:47810 -sTCP:LISTEN` → `remotewm-host` listening (only this port; nothing else).
2. If the Application Firewall is on: the first start asks "accept incoming network connections?" → Allow.
   `/usr/libexec/ApplicationFirewall/socketfilterfw --listapps` lists RemoteWM Host as allowed. Note whether the
   prompt needed an administrator (record it in README "Install").

## 6. Enrol

1. On the Mac: menu → *Show Enrolment Code…* (window with the code + Copy) or `$APP --enrol`.
2. On CTL: `read -rs CODE; printf '%s\n' "$CODE" | remotewm-host-probe --store ~/probe-mac enrol MAC:47810 --name probe`
   → enrolled. On the Mac `$APP --list-controllers` shows `probe  health,seamless`.
3. A wrong code fails. After five failures, the same address is throttled until the 30-second window ends. The original unexpired code still works afterwards.

## 7. Awareness

Run on CTL: `printf 'wait 15000\n' | remotewm-host-probe --store ~/probe-mac run -`. While it runs:
1. Status item turns orange **RemoteWM ●**, tooltip and menu list `probe`.
2. An orange banner "RemoteWM: probe is connected and can see and control this Mac" at the top centre of the main
   display, below the menu bar; it is click-through, stays on every Space and over a full-screen app.
3. A notification "probe connected…" (first time: macOS asks to allow notifications for RemoteWM Host).
4. The banner is **not** in captured frames (8.3 below shows the window under it without the banner).
5. After the probe exits: banner gone, item back to **RemoteWM**.

## 8. Window list and capture

Open TextEdit (new document), Safari, a Finder window, Terminal. Probe script `mac1.txt`:

    windows
    expect app:com.apple.TextEdit 5000
    frames app:com.apple.TextEdit 2 8000
    saveone app:com.apple.TextEdit /tmp/mac-textedit.png
    save /tmp/mac-all
    icon app:com.apple.TextEdit /tmp/mac-textedit-icon.png
    presence

`remotewm-host-probe --store ~/probe-mac run mac1.txt`. Expected:
1. Every visible window is listed with its title, `app=` / `class=` = bundle id (`com.apple.TextEdit`), `inst=` =
   process name, `frame=0,0,0,0`, `rect` = the window frame in pixels (×2 on Retina: a 600 pt wide window is 1200),
   `desktop_file=` a catalogue id (`TextEdit-xxxxxxxx.desktop`), exactly one `focused` window (the active app's).
   No Dock, menu bar, Control Centre or RemoteWM Host entries.
2. `/tmp/mac-textedit.png` shows the TextEdit window including its title bar, sharp (Retina resolution), correct
   colours (sRGB), rounded corners transparent (not black), no shadow, and its size equals `rect` w×h.
3. Cover TextEdit half with Safari and save again: TextEdit's PNG is still complete (desktop-independent capture).
4. Type in TextEdit locally while `frames … 50` runs: the probe's stream summary shows small damage rects, not
   full frames. Repeat with `open -n --env REMOTEWM_HOST_MAC_NO_DAMAGE=1 ~/Applications/RemoteWM\ Host.app` (after quitting) and
   compare byte counts: damage-driven updates must look identical in the PNGs. If PNGs are shifted or garbled, the
   frame-info unit heuristic is wrong: start with `--env REMOTEWM_HOST_MAC_DEBUG_FRAMES=1` (logs `stream.frameinfo`:
   content rect size, scale factor, chosen multiplier, crop size once per stream) and fix `frameInfoMultiplier`.
5. Resize TextEdit: the next frame has the new size (new generation, keyframe).
6. Minimise TextEdit (yellow button): it stays listed with `minimised`, frames stop; deminiaturise → frames resume.
7. Switch to another Space: windows of the old Space disappear from the list; come back → they return.
8. Hide Safari (⌘H): its windows disappear; unhide → back.
9. Open a menu in TextEdit and run `windows`: a `PopupMenu` entry with `parent=` the TextEdit window, `[override]`.
   Hover a toolbar button until a tooltip shows: a popup entry, not a managed window.
10. Open a Save sheet / an alert: listed (sheets appear as separate windows), `modal` where AX says so.
11. Attach / detach an external display: desktop size changes, windows keep correct positions.
12. 20 windows open, `windows` repeatedly: remotewm-host CPU (Activity Monitor) stays low when idle (< 2 %); note the
   snapshot cost under window drags (AX calls per snapshot).
13. Fallback: `open -n --env REMOTEWM_HOST_MAC_CAPTURE=cgwindow ~/Applications/RemoteWM\ Host.app` → captures still work
   (slower, no damage). On a macOS 15 build this may fail (API obsoleted): expected, log it.

## 9. Cursor

While streaming: hover text (I-beam), a link in Safari (pointing hand), a window edge (resize arrows). The probe's
sink receives a new cursor image each time with a plausible hot spot; images are crisp at 2x.

## 10. Input

Script `mac2.txt` (TextEdit focused, empty document):

    focus app:com.apple.TextEdit
    type app:com.apple.TextEdit Hello, World! 123 <>?
    keys app:com.apple.TextEdit Return
    type app:com.apple.TextEdit äöü é ñ ß € 😀 ©
    keys app:com.apple.TextEdit super+a
    keys app:com.apple.TextEdit super+c
    keys app:com.apple.TextEdit Right
    keys app:com.apple.TextEdit super+v
    keys app:com.apple.TextEdit shift+Left
    saveone app:com.apple.TextEdit /tmp/mac-typed.png

1. U.S. layout: the document contains exactly `Hello, World! 123 <>?`, newline, `äöü é ñ ß € 😀 ©`, then the copy
   pasted once more; the last character selected. `é` goes through the dead key (Option-E, E); `€ 😀` through Unicode
   strings. Check that the local user's own modifier keys are not stuck afterwards.
2. Switch the Mac to German (and then French AZERTY) input source and repeat the first two lines: identical text
   (`z`/`y`, digits, `<>` come from the layout map; log `keyboard.layout` after the switch).
3. Terminal: `keys … ctrl+c` interrupts `sleep 100`; `type` of `ls -la` + Return runs it.
4. Pointer (window-local pixels): `click app:com.apple.TextEdit 200 200` places the caret; a double click
   (two clicks within the double-click interval) selects a word; three select the paragraph; a drag (probe extension
   or the RemoteWM shell) selects text and drags a window by its title bar; button 3 opens the context menu; Safari: wheel
   scrolls in the right direction (also with "natural scrolling" on — note behaviour), middle click opens a link in a
   new tab, buttons 8 / 9 go back / forward.
5. Occlusion: put Terminal over part of TextEdit and click TextEdit at a covered point → `occluded`; at an uncovered
   point → the click lands and TextEdit comes to the front.
6. Focus: make Finder active locally, then `type app:com.apple.TextEdit x` → TextEdit becomes active and gets the
   `x` (if `focus_failed`: macOS 14 cooperative activation refused; record the macOS version).
7. Modifier state: hold `shift` via the RemoteWM shell, type `a` → `A`; release; Caps Lock tap toggles (if it does not,
   note it: Caps Lock via CGEvent is unreliable).
8. If modifiers or shortcuts misbehave, retry with `open -n --env REMOTEWM_HOST_MAC_EVENT_SOURCE=hid …`.
9. Two controllers (second store `~/probe-mac2`): both can type; while one holds a button the other's move gets
   `pointer_busy`; presence lists both.

## 11. Window actions

`focus`, `raise`, `minimise`, `restore`, `close`, `resize W H`, `maximise TARGET [W H]` on TextEdit and Safari:
1. focus/raise bring it to the front; minimise → Dock; restore → back.
2. `close` on a TextEdit document with unsaved text shows the "Do you want to keep this new document?" sheet (polite
   close; the process keeps running).
3. `resize … 1600 1000` → 800×500 pt on Retina; `maximise` (no size) fills the visible frame (below the menu bar,
   beside the Dock) and the window reports `maximised`; `restore` returns to the previous size.
4. Fullscreen (via the RemoteWM shell or a probe extension): Safari enters its own full-screen Space and leaves it.
5. Without Accessibility (revoke it): every action answers `accessibility_required`.

## 12. Apps

`apps` → Safari, TextEdit, Terminal (category Utility), App Store, apps from `~/Applications`, each with a PNG icon
(≤ 64 px), ids ending in `.desktop`; RemoteWM Host itself is not listed. `launch <TextEdit id>` opens a TextEdit window and
its `desktop_file` equals that id. Drop a new app into `~/Applications`: listed within ~10 s (`apps.scanned` in the
log). First `apps` after start may wait for the scan (log the duration).

## 13. Statistics

`stats`: `load` ≈ `sysctl -n vm.loadavg`, `cpus` = `sysctl -n hw.activecpu`, `mem_total` = `sysctl -n hw.memsize`,
`mem_available` close to total − "Memory Used" in Activity Monitor, swap = `sysctl vm.swapusage`, uptime plausible,
hostname = the computer name. Run `yes > /dev/null &` ×2: cpu % and load rise.

## 14. Robustness

Sleep / wake (controller reconnects, capture resumes); lock the screen (record what capture returns: black, stale or
nothing); fast user switching to another user and back; quit from the menu (`$APP --status` → `running: no`; the
controller sees the stream close); `kill <pid>` (SIGTERM) → clean stop in the log; log out / in → starts again.

## 15. Uninstall

`$APP --uninstall` → app, login item / LaunchAgent removed, data kept; `--uninstall --purge` → data and logs removed;
the printed `tccutil reset …` commands clear the permissions.

## 16. Logs to collect for a report

- `~/Library/Logs/RemoteWM Host/remotewm-host.log` (JSON lines; metadata only) — `zip -r remotewm-host-logs.zip ~/Library/Logs/RemoteWM\ Host`
- `$APP --status`, `sw_vers`, `uname -m`, `codesign -dvvv ~/Applications/RemoteWM\ Host.app`
- live system messages: `log stream --style compact --predicate 'process == "remotewm-host"'`; permission decisions:
  `log stream --predicate 'subsystem == "com.apple.TCC"' | grep -i remotewm`
- crashes: `~/Library/Logs/DiagnosticReports/remotewm-host-*.ips`
- the probe's output and PNGs.

Environment switches (pass with `open -n --env NAME=value ~/Applications/RemoteWM\ Host.app` after quitting the running
copy): `REMOTEWM_HOST_MAC_CAPTURE=cgwindow`, `REMOTEWM_HOST_MAC_NO_DAMAGE=1`, `REMOTEWM_HOST_MAC_SCALE=1` (stream at points, a
quarter of the pixels), `REMOTEWM_HOST_MAC_EVENT_SOURCE=hid`, `REMOTEWM_HOST_MAC_DEBUG_FRAMES=1`.

## 17. Signing for distribution (not needed for verification)

- **Developer ID Application** certificate (Apple Developer Program), hardened runtime (`--options runtime`, already
  used), timestamp (`--timestamp`), then `xcrun notarytool submit remotewm-host.zip --keychain-profile … --wait` and
  `xcrun stapler staple "RemoteWM Host.app"`. Configure with `-DREMOTEWM_MAC_SIGN_IDENTITY="Developer ID Application: …"`.
- Notarisation needs a self-contained bundle: link OpenSSL / protobuf / abseil statically (vcpkg triplet
  `arm64-osx` / `x64-osx`, both static by default; or a universal build with `CMAKE_OSX_ARCHITECTURES="arm64;x86_64"`)
  and **remove** `com.apple.security.cs.disable-library-validation` from `bundle/remotewm-host.entitlements`.
- No other entitlements: not sandboxed (the App Sandbox forbids AX clients and `CGEventPost`); TCC permissions are
  user grants tied to the Developer ID designated requirement, so they survive updates signed with the same identity.
- Unsigned / ad-hoc builds: Gatekeeper override (right-click → Open, or remove the quarantine attribute), and
  `SMAppService` may refuse the login item (the LaunchAgent fallback covers it).

## Future: ADR 0012 drag and drop on macOS (design note only, not implemented)

Phase 3 of ADR 0012 for this backend. Protocol v4 transfers arrive on a dedicated `"role":"transfer"` connection
through the same companion tunnel (scope `file.transfer`); `libs/transfer` (manifest, sanitisation, POSIX staging,
receiver/sender, range scheduler) already builds on POSIX and needs no macOS-specific code beyond the items below.

**Receiving a drop (controller → Mac window)**

1. *Staging*: `~/Library/Caches/RemoteWM Host/drops/<transfer id>/files/` (0700), names sanitised for APFS (NFC/NFD
   collisions: APFS is normalisation-insensitive but preserving; compare in NFD), executable bits cleared, and every
   staged file marked like a download: `-[NSURL setResourceValue:forKey:NSURLQuarantinePropertiesKey]` with
   `kLSQuarantineAgentNameKey = "RemoteWM Host"` and `kLSQuarantineTypeKey = kLSQuarantineTypeOtherDownload` (the macOS
   equivalent of Mark of the Web; Gatekeeper then checks anything executable). Cleanup after 24 h and on uninstall.
2. *Lazy tree* (ADR amendment "drop now, stream on demand"): a loopback-only WebDAV server inside remotewm-host (bound to
   127.0.0.1, random port, random per-transfer path and credentials, read-only: `OPTIONS`, `PROPFIND` depth 0/1,
   `GET` with `Range`, `HEAD`; everything else 405), serving the manifest's files from the transfer receiver (a
   `GET` range becomes a demand read that jumps the background prefetch). Mounted without administrator rights at
   `~/Library/Caches/RemoteWM Host/mnt/<id>` with **NetFS** `NetFSMountURLSync` (public; credentials passed in the
   options dictionary, never on a command line — `mount_webdav` would need them in argv or the Keychain), options
   `kNetFSMountAtMountDirKey`, read-only, no browse. **Risk to verify first**: the macOS WebDAV client (`webdavfs`)
   downloads a whole file into its cache on `open()` rather than issuing range reads, which removes the benefit for
   large files (the drop still happens at once; the app's first read waits for the whole file). If so, keep WebDAV
   for small files and use the staged copy ("drops when ready") above a size threshold; the long-term mechanism is a
   File Provider extension (`NSFileProviderReplicatedExtension`, macOS 11+, an app extension in the bundle signed with
   the same Developer ID), which is the platform's real on-demand hydration API (the cfapi equivalent).
   When hydration completes the mount is replaced by the staged files (`NetFS` unmount via `unmount(2)` /
   `FSUnmountVolumeSync`) and the paths handed to the app are the staged ones from the start (mount over `files/`).
3. *Injecting the drop*: a borderless, transparent helper `NSPanel` owned by remotewm-host is placed under the remote drop
   point; remotewm-host posts a synthetic left mouse-down on it (`CGEventPost`, Accessibility), and in its view's
   `mouseDown:` calls `-[NSView beginDraggingSessionWithItems:event:source:]` with one `NSDraggingItem` per top-level
   file (`NSURL` file URLs as `NSPasteboardWriting`), source operation mask `NSDragOperationCopy` only. It then posts
   `kCGEventLeftMouseDragged` events along a short path to the drop point (the window server's drag manager needs
   movement to enter the destination) and a `kCGEventLeftMouseUp` there; the target app receives an ordinary
   `NSDraggingDestination` drop. The helper hides in `draggingSession:endedAtPoint:operation:`, which also reports
   accepted / declined to the controller. Esc / cancel = mouse-up over the helper itself (operation none).
   Requires Accessibility (input) and must run while the session is unlocked; refused with a reason otherwise.

**Dragging out (Mac window → controller)**

4. When the shell reports the pointer leaving a remote window with a button held, remotewm-host shows a full-display,
   nearly transparent catch window (`NSWindow`, level just above normal windows, `registerForDraggedTypes:` file URLs
   and file promises) under the remote pointer; the remote drag enters it, `performDragOperation:` reads
   `NSPasteboardTypeFileURL` items (remotewm-host is not sandboxed: plain paths) or receives `NSFilePromiseReceiver`
   promises (Mail attachments, Photos) into the staging directory, builds the manifest, and serves it through the
   transfer sender; `drag_out_end{drop}` releases the button over the catch window so the source sees a completed
   copy (never a move), `drag_out_end{cancel}` declines it.

## Results

| Date | macOS / hardware | Build | Sections passed | Notes |
|---|---|---|---|---|
| | | | | |

## Application audio verification

1. Run the native Mac tests and the host loopback suite. With no stored preference,
   **Allow Application Audio** should be checked. Verify that subscribing alone starts no stream.
2. In a test profile, uncheck the menu item. Confirm requests are denied after reconnecting and
   restarting. Re-enable availability and verify that the controller still needs to select **Listen**.
3. For an explicitly authorized listening test only, use two test apps playing different synthetic tones.
   Select **Listen** for a window and check that only its application's tone arrives. Switch between
   windows of that app and then to the second app. Check for duplicate or stale sound across displays.
4. Test deselection, source closure, permission revocation, disconnection, a second controller and
   view-only mode. Confirm that no desktop mix or microphone is transmitted. Stop listening and
   preserve the original preference.
