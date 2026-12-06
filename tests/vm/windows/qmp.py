#!/usr/bin/env python3
"""Minimal QMP client for scripts/winvm.sh (stdlib only).

  qmp.py SOCK screendump FILE.png      PNG of the VM console
  qmp.py SOCK sendkey KEY [N] [SECS]   press KEY (QKeyCode, e.g. ret) N times, SECS apart
  qmp.py SOCK powerdown                ACPI power button
  qmp.py SOCK quit                     hard stop
  qmp.py SOCK status                   prints the run state (running, paused, ...)
  qmp.py SOCK eject DEVICE_ID          eject a removable medium
"""
import json
import os
import socket
import sys
import time


class Qmp:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(30)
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


def main(argv):
    if len(argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    q = Qmp(argv[1])
    verb = argv[2]
    if verb == "screendump":
        q.cmd("screendump", filename=os.path.abspath(argv[3]), format="png")
    elif verb == "sendkey":
        key = argv[3]
        n = int(argv[4]) if len(argv) > 4 else 1
        gap = float(argv[5]) if len(argv) > 5 else 0.5
        for i in range(n):
            q.cmd("send-key", keys=[{"type": "qcode", "data": key}])
            if i + 1 < n:
                time.sleep(gap)
    elif verb == "powerdown":
        q.cmd("system_powerdown")
    elif verb == "quit":
        try:
            q.cmd("quit")
        except ConnectionError:
            pass
    elif verb == "status":
        print(q.cmd("query-status").get("status"))
    elif verb == "eject":
        q.cmd("eject", id=argv[3], force=True)
    else:
        print(f"unknown verb {verb}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
