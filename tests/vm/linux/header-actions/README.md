# Can a local New Tab button operate a remote editor?

Yes, for GNOME Text Editor 50.1 under XWayland. In this experiment a Qt button on the controller
opens a draft in the selected editor window. The original GTK header stays visible. This is an
offscreen integration test. The shipped shell and seamless protocol are unchanged.

## What worked

Text Editor binds its `new_button` widget to `session.new-draft`. On Ubuntu 26.04 the application's
published D-Bus action list omitted that action and the window action list was empty. AT-SPI
exposed both the frame action and the button's click. The frame action also worked on a background
window and brought it forward. The fixture uses the specific visible, sensitive button.

The controller uses `remotewm --json window list` and `remotewm window focus` against a live
RemoteWM session. The VM helper runs [editor.py](editor.py) over SSH for each query and click.
The guest checks the active XID, matches the editor process to a single active accessible frame,
and checks its title. It returns a fixed action, a snapshot revision and a tab count for the test.
The revision includes the process, window, frame, button and tab identities. The controller
checks the session and focus again on click. The guest looks up the button again before invoking it.

On 14 December 2026 the following cases passed with two windows in one editor process.

| Scenario | Observation |
| --- | --- |
| Two saved documents, one tab each | The target gained a second tab. The other window kept one. |
| Identical draft titles, three tabs each | The target reached four tabs. The other window kept three. |
| Background window or focus changed after discovery | The guest withheld the control. A delayed Qt click was rejected. |
| Simulated prior session, another window's revision, or retry after a tab was added | All rejected. |

## Reproduce in the Linux VM lab

Use a disposable [GNOME VM](../../../../docs/testing/linux-vms.md) with a private controller session.
The test switches focus between two windows and leaves a new empty tab open on each successful run.
Use the same VM for SSH and the connected RemoteWM endpoint. The test assumes the X11 agent
is running in the GNOME session and `remotewm` on the controller addresses that session.

The controller uses Python 3 with `python3-pyside6.qtwidgets` and `python3-pyside6.qttest`.
The guest uses `gnome-text-editor`, `python3-gi`, `gir1.2-atspi-2.0`, `at-spi2-core` and `xdotool`.
Start with no editor windows open. From the repository root, run the following commands.

```sh
scripts/linuxvm.sh gnome ssh 'mkdir -p ~/Daylight/lab && touch ~/Daylight/lab/first.txt ~/Daylight/lab/second.txt'
for name in first second; do
  scripts/linuxvm.sh gnome ssh "systemd-run --user --collect --setenv=GDK_BACKEND=x11 --setenv=GTK_A11Y=atspi /usr/bin/gnome-text-editor -i -n ~/Daylight/lab/$name.txt"
  sleep 2
done
remotewm window list GNOME
python3 tests/vm/linux/header-actions/run.py --endpoint GNOME
```

Replace `GNOME` with the connected endpoint name. If the desktop is in Activities, dismiss it
before running the test. Repeat the last command to exercise an existing tab strip.

## Implications for the shell

The experiment supports offering individual actions. It gives no guarantee that every header
widget can be found or recreated. Both editor windows reported the same screen origin through
AT-SPI. X11 also reused a window ID after restart. Titles, positions and XIDs alone cannot
uniquely identify a control over time.

For a product implementation, negotiate a capability in the existing seamless session. Bind
each offer to a window lifetime and revision, invalidate it on focus or ownership changes, and
apply the normal input grant at dispatch. Keep toolkit details on the endpoint. Start with an
additive, locally rendered New Tab action and keep the native header when coverage is uncertain.

The SSH fixture has no atomic focus guarantee, no ownership enforcement by the agent and no
exactly-once delivery. A snapshot can recur after focus moves away and back. Traversing the
accessibility tree on every click also needs replacing with change notifications. Native
Wayland, other applications, menus, and simultaneous controllers remain untested.
