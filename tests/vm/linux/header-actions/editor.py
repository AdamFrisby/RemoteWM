"""One-shot GNOME Text Editor fixture for the Linux VM test, run in the guest."""

import hashlib
import json
import subprocess
import sys

import gi

gi.require_version("Atspi", "2.0")
from gi.repository import Atspi, GLib


def x11(*args):
    return subprocess.check_output(["xdotool", *args], text=True, timeout=2).rstrip("\n")


def header(frame):
    # This is an adapter for Text Editor 50, not a generic GTK header detector.
    pending = [frame]
    tabs = []
    buttons = []
    visited = 0
    while pending:
        node = pending.pop()
        visited += 1
        role = node.get_role()
        if role == Atspi.Role.PAGE_TAB:
            tabs.append(node.path)
        elif role == Atspi.Role.PUSH_BUTTON and node.get_accessible_id() == "new_button":
            buttons.append(node)
        elif role not in (Atspi.Role.TEXT, Atspi.Role.ENTRY):
            if visited + len(pending) + node.get_child_count() > 512:
                return None
            pending.extend(c for c in node if c)
    # Text Editor's new_button has one click action. Do not expose the frame's
    # entire action group or take an arbitrary action name from the controller.
    if len(buttons) != 1 or buttons[0].get_n_actions() != 1:
        return None
    states = buttons[0].get_state_set()
    if not all(states.contains(s) for s in (Atspi.StateType.SHOWING, Atspi.StateType.SENSITIVE)):
        return None
    return buttons[0], sorted(tabs)


def match(xid):
    # Only compare the title locally, never use it as a window identifier.
    if x11("getactivewindow") != xid:
        return None
    pid = int(x11("getwindowpid", xid))
    title = x11("getwindowname", xid)
    frames = [
        frame
        for app in Atspi.get_desktop(0)
        if app.get_name() == "gnome-text-editor" and app.get_process_id() == pid
        for frame in app
        if frame.get_accessible_id() == "EditorWindow"
        and frame.get_state_set().contains(Atspi.StateType.ACTIVE)
    ]
    if len(frames) != 1:
        return None
    frame = frames[0]
    if frame.get_name() != title or not frame.get_state_set().contains(Atspi.StateType.SENSITIVE):
        return None
    controls = header(frame)
    if controls is None:
        return None
    button, tabs = controls
    identity = [xid, pid, frame.path, button.path, tabs, title]
    revision = hashlib.sha256(json.dumps(identity).encode()).hexdigest()
    # Text Editor hides its tab strip when just one document is open.
    return button, revision, max(1, len(tabs))


def request(xid, expected=None):
    target = match(xid)
    if target is None:
        return {"status": "unavailable"}
    button, revision, count = target
    if expected is None:
        return {"status": "available", "action": "new-tab", "revision": revision, "tabs": count}
    if expected != revision or x11("getactivewindow") != xid:
        return {"status": "stale"}
    return {"status": "invoked" if button.do_action(0) else "failed"}


if __name__ == "__main__":
    Atspi.set_timeout(1500, 1500)
    try:
        print(json.dumps(request(*sys.argv[1:])))
    except (GLib.Error, subprocess.SubprocessError, OSError, ValueError):
        print(json.dumps({"status": "unavailable"}))
