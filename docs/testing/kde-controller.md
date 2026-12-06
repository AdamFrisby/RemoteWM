# The Linux controller on KDE Plasma 6 Wayland (first real-compositor run, 2026-12-07)

First time RemoteWM was installed from a package and used by hand in a real Plasma Wayland session, as the
controller (before: Xvfb / offscreen / headless KWin only). Test bed: the KDE VM of
[linux-vms.md](linux-vms.md) (Kubuntu 26.04, Plasma 6.6.7, KWin 6.6.7, SDDM autologin, 1920x1080, `scripts/linuxvm.sh
kde`), shared with the KDE Wayland endpoint work (its agent and test apps run in the same session); endpoints: the
XFCE VM's x11vnc console and xrdp, reached through the host (`10.0.2.2`).

Screenshots: `docs/testing/evidence/kde-controller-*.png` (selection) and `/mnt/data/RemoteWM/kde-controller/shots/`
(all, numbered in test order).

## How it was installed and run

    scripts/package-deb.sh build/deb                                   # remotewm_0.1.0-1_amd64.deb, checked
    scripts/linuxvm.sh kde ssh 'cat > ~/remotewm-controller/remotewm.deb' < build/deb/remotewm_0.1.0-1_amd64.deb
    scripts/linuxvm.sh kde ssh 'sudo apt-get install -y ~/remotewm-controller/remotewm.deb'

`postinst` enables `remotewm-core.service` globally; it was started with `systemctl --user start remotewm-core`
(it would start with the next login) and the shell with `systemd-run --user --unit=rwshell remotewm-shell` (the
launcher entry / autostart do the same in a normal login; the VM's session was not restarted to leave the endpoint
work undisturbed). Input was real: QMP keyboard / tablet events into the VM (`tests/vm/linux/qmp.py`, passwords
typed with the new `typefile` verb from the secret files, never on a command line).

## What broke, and the fixes

| # | Found | Fix |
|---|---|---|
| 1 | **Core never started.** The first Secret Service use opened KWallet's "create a wallet" wizard; `openVault()` waited for it synchronously inside `Core::start()`, systemd's start timeout (90 s) killed core, `Restart=on-failure` started it again: a loop, each start adding a wizard. | The Secret Service vault is opened on a helper thread; SetCredential / UnlockVault and sessions that need their saved password wait for it; a vault that does not exist yet is created only when the first password is saved, so a login without RemoteWM set up never shows the wizard. `Type=notify` READY=1 comes as soon as the socket listens. |
| 2 | KWallet's wizard and unlock dialog open **behind** other windows (KWin focus stealing prevention), so a user waiting in the setup does not see them (`kde-controller-kwallet-wizard-behind.png`). | Not ours to fix; the setup asks for the wallet exactly when it opens the vault ("your desktop's wallet may ask to be created or unlocked now") and the README tells where to find it. |
| 3 | KWallet's Secret Service provider (`ksecretd`, KF 6.24) with our sealer: **works** (vault key stored in "Default keyring", `SECRET_COLLECTION_DEFAULT` alias honoured, unlocked again at every core start without a prompt while the wallet is open). Classic blowfish wallet with an empty password = no prompt at autologin; with a password, the first credential use after login asks once. | – |
| 4 | **Desktop mode (the default) could not act on a machine without the RemoteWM host**: `<Leader> E` / "Review server identity", "Edit endpoint", `<Leader> R` on its remote desktop did nothing or toasted "Focus or inspect an endpoint first" — they looked for a tile focus that desktop mode does not have. | `ShellController::contextEndpoint()`: the tile focus, else the active remote window's endpoint, else the endpoint whose remote desktop is the current virtual desktop (`DesktopHooks::contextEndpointId`). `kde-controller-identity-review-desktop-mode.png`. |
| 5 | Saving a password for a session that waits for one (state "Authentication required") left it waiting. | Core reconnects such a session when its endpoint is saved with a credential linked. |
| 6 | **Global Leader refused**: "An app id is required" — Plasma's GlobalShortcuts portal needs the caller registered with the host portal registry before the first request; Qt registers only on its own first portal use (too late, it then logs "Connection already associated"). | `DesktopIntegration` registers `io.remotewm.Shell` right before binding. Plasma then asks once ("Global Shortcuts Requested", `kde-controller-global-shortcut-request.png`) and keeps the user's choice in `kglobalshortcutsrc [io.remotewm.Shell]`. |
| 7 | The shortcut confirmation was the very first thing on screen at the first start. | Bound only once a Leader was chosen in the setup (or the setup was finished). |
| 8 | **Global Leader from the background did nothing visible**: the portal's `Activated` reached the shell, but Plasma sends no xdg-activation token, so KWin kept Kate focused and the next key went to Kate. | Without a token the shell asks KWin to activate its window (one-shot KWin script over `org.kde.KWin /Scripting`). Now Ctrl+Space in Kate brings RemoteWM to the front with the Leader pending (`kde-controller-global-leader-from-background.png`). |
| 9 | Setup: Enter in the host field added the machine immediately (no probe, no password); the Enter that added a machine also skipped the test page; a **display hot-plug** (KWin output removed / re-added during the run) recreated the windows and threw the setup back to page 1. | Enter belongs to the fields on the machine page (host: probe; second Enter: add); the test page waits for a result; the page and choices live in `OnboardingController` and a recreated dialog resumes. |
| 10 | "Caps Lock as Hyper" via kxkbrc did nothing: Plasma 6.6's KWin ignores kxkbrc unless `Use=true` (it follows systemd-localed otherwise) and reloads only on KConfig's change notification, not on the `org.kde.keyboard reloadConfig` signal. A Caps Lock switched on before the change cannot be switched off afterwards. | `applyCapsAsHyper()` copies the localed layouts into kxkbrc when `Use` was not set (keeps the user's keyboard), sets `caps:hyper` plus `shift:both_capslock_cancel` (one Shift press clears a latched Caps Lock), all with `kwriteconfig6 --notify`. Verified: layouts reload at once; Caps no longer toggles. The VM's keyboard config was restored afterwards. |
| 11 | A VNC server offering only unencrypted auth showed as "The password was not accepted" in the connection test (core reports it in the AuthRequired state). | Recognised first, with the way out (allow unencrypted on a trusted LAN, or RDP / tunnel / RemoteWM host). |
| 12 | After `systemctl --user restart remotewm-core` nothing reconnected (also found by the soak); then the restored session was dropped again by the "vault unlocked" policy pass. | Core saves the endpoints whose sessions are wanted and reconnects them at start as the user's request. Verified on the VM with the KWallet vault: restart → `sessions.restored_at_start 1`, the console comes back and stays. |
| 13 | Report a problem: `screenshot.png` / `core-diagnostics.zip` world-readable (umask). | Owner-only like the rest. |

## Verified in the Plasma session

| Check | Result |
|---|---|
| `.deb` installs on Kubuntu 26.04 (`apt install ./…`), Depends resolve, unit enabled globally, `Type=notify` start in < 0.1 s | ✔ |
| Setup: welcome, Leader styles incl. "press the key you want" (real Caps Lock captured), mode, clipboard default, machine with protocol probe (RDP 3389 answers, VNC 5900 / host 47810 refused), console vs session text, connection test, done page | ✔ `kde-controller-onboarding-*.png` |
| Re-open the setup from the palette ("Set up RemoteWM") and from the tray | ✔ |
| Tray (StatusNotifierItem): icon, tooltip "0 of 1 machines live", menu Show / Connect ▸ / Command palette / Set up / Report a problem / Quit | ✔ `kde-controller-tray-menu.png` |
| Notification through `org.freedesktop.Notifications` while RemoteWM is in the background ("Lost connection to remotewm-core" on a core restart), grouped under RemoteWM with its icon | ✔ `kde-controller-notification.png` |
| Global Leader: bound (`bound: Ctrl+Space`), fires from Kate, raises RemoteWM with the Leader pending | ✔ (after fixes 6–8) |
| Host shortcuts reach the remote **in windowed mode** (no `--fullscreen`): tiles mode, XFCE console focused, real Alt+Tab, Super, Alt+F4 → the XFCE X server received keycodes 64+23, 133, 64+70 (`xinput test-xi2 --root` in the XFCE VM); Alt+F4 closed the remote xterm, not RemoteWM; KWin's switcher and Kickoff did not open | ✔ `kde-controller-xfce-console-tiles-inhibited.png` |
| Desktop mode: Alt+Tab and Meta are RemoteWM's own window-manager shortcuts by design (Meta opened RemoteWM's launcher, not Kickoff) | ✔ (by design, ADR 0010) |
| Leader while a remote has the keyboard: `Ctrl+Space 0` → "NO TARGET"; `<Leader> Esc` releases capture / held keys | ✔ |
| Report a problem: archive `~/.local/share/remotewm/reports/report-<time>.tar.gz` with shell.log, shell-state.json, versions.json, screenshot.png, manifest.json, core-diagnostics.zip; `grep -F -f` the test accounts' password files over the unpacked archive: no hit; no `10.0.2.2`, no machine name, no user name | ✔ `kde-controller-report-done.png` |
| Live remote: xrdp (session) and x11vnc (console) of the XFCE VM through TOFU identity review | ✔ |
| HiDPI / multi-monitor: `kwin_wayland --virtual` with two outputs set to 200 % and 125 % (`kscreen-doctor`), the packaged shell in tiles mode: one window per output, topology of 2 displays (scales 2 and 1.25 after the fix below), the setup fits a 640x400 logical output | ✔ (`--fullscreen`; windowed: below) |

## Known limitations / not done

- **Fractional scaling** (found and fixed): Qt reports the integer wl_output scale (2) for a 125 % KWin output, so
  the topology carried scale 2 and a one-off remote resize (`<Leader> Shift+Enter`) asked for 1.6x the real pixel
  size. The shell now learns the real factor from its display window (wp_fractional_scale; log
  `display_scale screen=Virtual-1 window_scale=1.25 screen_scale=2`) and the topology says 1.25.
- **Multi-monitor in windowed mode on Wayland**: a client cannot choose the output of a window, so KWin places the
  per-display windows where it places new windows (both landed on the first output in the virtual-output test;
  with `--fullscreen` each goes to its own output, `xdg_toplevel.set_fullscreen(output)`). For one window per
  monitor on Plasma use `--fullscreen` (or move the windows once; KWin remembers nothing for us yet).
- KDE's global shortcut cannot be a lone Caps Lock / Hyper: with the Caps-as-Hyper Leader the portal keeps the
  shortcut it already had (Ctrl+Space) for "Leader from the background".
- Not exercised here: a real login (SDDM → autostart → core via `graphical-session.target`), a wallet with a password
  at autologin, real multi-monitor hardware, the Cage appliance session, the native stream worker (not packaged).
