#!/usr/bin/env python3
"""Minimal QMP client for scripts/linuxvm.sh (stdlib only). Sends REAL input to the VM (usb-tablet + keyboard).

  qmp.py SOCK screendump FILE.png        PNG of the VM console
  qmp.py SOCK status                     run state (running, paused, ...)
  qmp.py SOCK powerdown | quit | reset
  qmp.py SOCK key COMBO [COMBO...]       press key combos, e.g. ctrl-alt-t  ret  shift-f10  meta_l
  qmp.py SOCK type TEXT                  type text (US layout; letters, digits, punctuation, \\n = Return)
  qmp.py SOCK typefile FILE              type the contents of FILE (a password: never on the command line)
  qmp.py SOCK move X Y [W H]             absolute pointer move to pixel X,Y of a W x H screen (default 1920x1080)
  qmp.py SOCK click X Y [BUTTON] [N] [W H]   move + click (left|right|middle), N clicks
  qmp.py SOCK drag X1 Y1 X2 Y2 [W H]     left-button drag
  qmp.py SOCK scroll X Y N               wheel N notches (negative = up)
  qmp.py SOCK hmp COMMAND...             raw human monitor command (debugging)
"""
import json
import os
import socket
import sys
import time

SHIFTED = {
    '!': '1', '@': '2', '#': '3', '$': '4', '%': '5', '^': '6', '&': '7', '*': '8', '(': '9', ')': '0',
    '_': 'minus', '+': 'equal', '{': 'bracket_left', '}': 'bracket_right', '|': 'backslash', ':': 'semicolon',
    '"': 'apostrophe', '~': 'grave_accent', '<': 'comma', '>': 'dot', '?': 'slash',
}
PLAIN = {
    ' ': 'spc', '-': 'minus', '=': 'equal', '[': 'bracket_left', ']': 'bracket_right', '\\': 'backslash',
    ';': 'semicolon', "'": 'apostrophe', '`': 'grave_accent', ',': 'comma', '.': 'dot', '/': 'slash',
    '\n': 'ret', '\t': 'tab',
}
ALIASES = {'ctrl': 'ctrl', 'alt': 'alt', 'shift': 'shift', 'super': 'meta_l', 'meta': 'meta_l', 'win': 'meta_l',
           'enter': 'ret', 'return': 'ret', 'esc': 'esc', 'space': 'spc', 'backspace': 'backspace',
           'del': 'delete', 'pgup': 'pgup', 'pgdn': 'pgdn'}


def char_keys(c):
    if c.isalpha() and c.isascii():
        return (['shift'] if c.isupper() else []) + [c.lower()]
    if c.isdigit():
        return [c]
    if c in PLAIN:
        return [PLAIN[c]]
    if c in SHIFTED:
        return ['shift', SHIFTED[c]]
    raise ValueError(f"cannot type {c!r}")


class Qmp:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(60)
        self.sock.connect(path)
        self.buf = b""
        self._read()  # greeting
        self.cmd("qmp_capabilities")

    def _read(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("QMP socket closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def cmd(self, name, **args):
        msg = {"execute": name}
        if args:
            msg["arguments"] = args
        self.sock.sendall(json.dumps(msg).encode() + b"\n")
        while True:
            reply = self._read()
            if "event" in reply:
                continue
            if "error" in reply:
                raise RuntimeError(f"{name}: {reply['error'].get('desc')}")
            return reply.get("return")

    def events(self, evs):
        self.cmd("input-send-event", events=evs)

    def keys(self, names, hold=0.03):
        ks = [{"type": "qcode", "data": ALIASES.get(n, n)} for n in names]
        self.events([{"type": "key", "data": {"down": True, "key": k}} for k in ks])
        time.sleep(hold)
        self.events([{"type": "key", "data": {"down": False, "key": k}} for k in reversed(ks)])
        time.sleep(0.02)

    def move(self, x, y, w=1920, h=1080):
        ax = max(0, min(32767, int(x * 32767 / max(1, w - 1))))
        ay = max(0, min(32767, int(y * 32767 / max(1, h - 1))))
        self.events([{"type": "abs", "data": {"axis": "x", "value": ax}},
                     {"type": "abs", "data": {"axis": "y", "value": ay}}])

    def button(self, b, down):
        self.events([{"type": "btn", "data": {"down": down, "button": b}}])


def main(argv):
    if len(argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    q = Qmp(argv[1])
    verb, a = argv[2], argv[3:]
    if verb == "screendump":
        q.cmd("screendump", filename=os.path.abspath(a[0]), format="png")
    elif verb == "status":
        print(q.cmd("query-status").get("status"))
    elif verb == "powerdown":
        q.cmd("system_powerdown")
    elif verb == "reset":
        q.cmd("system_reset")
    elif verb == "quit":
        try:
            q.cmd("quit")
        except ConnectionError:
            pass
    elif verb == "key":
        for combo in a:
            q.keys(combo.split("-") if combo != "-" else ["minus"])
            time.sleep(0.15)
    elif verb == "type":
        text = " ".join(a).encode().decode("unicode_escape")
        for c in text:
            q.keys(char_keys(c), hold=0.02)
    elif verb == "typefile":
        # The text (e.g. a password) comes from a file, never from argv: what a person would type.
        with open(a[0], encoding="utf-8") as f:
            text = f.read().rstrip("\n")
        for c in text:
            q.keys(char_keys(c), hold=0.02)
    elif verb == "move":
        w, h = (int(a[2]), int(a[3])) if len(a) >= 4 else (1920, 1080)
        q.move(int(a[0]), int(a[1]), w, h)
    elif verb == "click":
        b = a[2] if len(a) > 2 else "left"
        n = int(a[3]) if len(a) > 3 else 1
        w, h = (int(a[4]), int(a[5])) if len(a) >= 6 else (1920, 1080)
        q.move(int(a[0]), int(a[1]), w, h)
        time.sleep(0.1)
        for _ in range(n):
            q.button(b, True)
            time.sleep(0.05)
            q.button(b, False)
            time.sleep(0.08)
    elif verb == "drag":
        w, h = (int(a[4]), int(a[5])) if len(a) >= 6 else (1920, 1080)
        x1, y1, x2, y2 = map(int, a[:4])
        q.move(x1, y1, w, h)
        time.sleep(0.1)
        q.button("left", True)
        for i in range(1, 21):
            q.move(x1 + (x2 - x1) * i // 20, y1 + (y2 - y1) * i // 20, w, h)
            time.sleep(0.03)
        q.button("left", False)
    elif verb == "scroll":
        q.move(int(a[0]), int(a[1]))
        n = int(a[2])
        b = "wheel-up" if n < 0 else "wheel-down"
        for _ in range(abs(n)):
            q.button(b, True)
            q.button(b, False)
            time.sleep(0.05)
    elif verb == "hmp":
        print(q.cmd("human-monitor-command", **{"command-line": " ".join(a)}))
    else:
        print(f"unknown verb {verb}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
