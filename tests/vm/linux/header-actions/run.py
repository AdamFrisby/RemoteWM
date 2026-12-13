"""Exercise a controller-side Qt New Tab button against two disposable editor windows."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import time

from PySide6.QtCore import Qt
from PySide6.QtTest import QTest
from PySide6.QtWidgets import QApplication, QToolButton

PROBE = Path(__file__).with_name("editor.py").read_bytes()


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def windows(endpoint):
    data = subprocess.check_output(["remotewm", "--json", "window", "list", endpoint], timeout=5)
    return {
        w["window_id"]: w for w in json.loads(data)
        if w["wm_class"] == "gnome-text-editor" and not w["popup"] and not w["modal"]
    }


def current(window):
    return (
        window["focused"]
        and not window["focused_by_other"]
        and not window["minimised"]
        and not window["fullscreen"]
    )


def focus(endpoint, xid):
    subprocess.run(["remotewm", "window", "focus", endpoint, str(xid)], check=True, timeout=5)
    for _ in range(30):
        w = windows(endpoint).get(xid)
        if w and current(w):
            return w
        time.sleep(0.1)
    raise RuntimeError("RemoteWM did not confirm window focus")


def guest(vm, xid, revision=None):
    # The lab uses its existing VM helper. Only a numeric XID and an optional fixed-format
    # snapshot revision cross the SSH command line. The test script itself goes over stdin.
    check(type(xid) is int and 0 < xid <= 0xFFFFFFFF, "Invalid XID")
    command = f"systemd-run --user --quiet --wait --pipe python3 - {xid}"
    if revision is not None:
        check(isinstance(revision, str) and re.fullmatch(r"[a-f0-9]{64}", revision), "Invalid revision")
        command += " " + revision
    data = subprocess.check_output([vm, "gnome", "ssh", command], input=PROBE, timeout=10)
    return json.loads(data)


def offer(vm, xid):
    reply = guest(vm, xid)
    check(reply.get("status") == "available" and reply.get("action") == "new-tab",
          "Editor did not offer New Tab")
    return reply["revision"], reply["tabs"]


def click(vm, endpoint, target, revision):
    button = QToolButton()
    button.setText("+")
    button.setAccessibleName("New Tab")
    button.setToolTip("New Tab")
    result = []

    def invoke():
        button.setEnabled(False)
        try:
            w = windows(endpoint).get(target["window_id"])
            if not w or not current(w) or w["session_id"] != target["session_id"]:
                result.append("stale")
                return
            result.append(guest(vm, w["window_id"], revision)["status"])
        except (OSError, ValueError, RuntimeError, subprocess.SubprocessError, KeyError):
            result.append("failed")

    button.clicked.connect(invoke)
    button.show()
    QTest.mouseClick(button, Qt.MouseButton.LeftButton)
    button.close()
    check(len(result) == 1, "Expected one Qt button activation")
    return result[0]


def run(vm, endpoint):
    initial = windows(endpoint)
    check(len(initial) == 2 and all(not w["focused_by_other"] for w in initial.values()),
          "Use a private test session with exactly two Text Editor windows")
    first, second = sorted(initial)
    a = focus(endpoint, first)
    old, first_count = offer(vm, first)
    stale_session = dict(a, session_id="previous-session")
    check(click(vm, endpoint, stale_session, old) == "stale", "Controller accepted stale session")
    check(guest(vm, second)["status"] == "unavailable", "Background action exposed")
    b = focus(endpoint, second)
    check(click(vm, endpoint, a, old) == "stale", "Controller accepted stale focus")
    check(guest(vm, first, old)["status"] == "unavailable", "Guest accepted stale focus")
    fresh, second_count = offer(vm, second)
    check(guest(vm, second, old)["status"] == "stale", "Revision transferred between windows")
    print("PASS: background, stale session, stale focus and wrong window rejected")
    check(click(vm, endpoint, b, fresh) == "invoked", "New Tab failed")
    for _ in range(5):
        time.sleep(0.2)
        _, new_count = offer(vm, second)
        if new_count != second_count:
            break
    check(new_count == second_count + 1, "Expected one additional tab")
    check(guest(vm, second, fresh)["status"] == "stale", "Old tab revision still accepted")
    focus(endpoint, first)
    check(offer(vm, first)[1] == first_count, "Other window's tab count changed")
    print(f"PASS: first window retained {first_count} tab(s), second went from {second_count} to {new_count}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vm-script", default="scripts/linuxvm.sh")
    parser.add_argument("--endpoint", required=True)
    args = parser.parse_args()
    os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
    app = QApplication([])
    run(args.vm_script, args.endpoint)
