#!/usr/bin/env python3
"""Reference RFB clipboard probe (stdlib only): sends ClientCutText with a known string and/or waits for the
server's ServerCutText, to tell a server-side clipboard problem from a client-side one.

  vnc_clip.py HOST PORT --password-file F [--send TEXT] [--expect-from-server SECONDS]
"""
import argparse
import os
import struct
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../integration/endpoints/verify"))
from vnc_check import Rfb  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host")
    ap.add_argument("port", type=int)
    ap.add_argument("--password-file", required=True)
    ap.add_argument("--send")
    ap.add_argument("--hold", type=float, default=3.0)
    ap.add_argument("--expect-from-server", type=float, default=0)
    ap.add_argument("--extended", type=float, default=0, help="advertise Extended Clipboard and dump for N s")
    a = ap.parse_args()
    with open(a.password_file) as f:
        pw = f.read().strip()
    r = Rfb(a.host, a.port)
    r.handshake(pw)
    if a.extended:
        # SetEncodings: Raw + the Extended Clipboard pseudo-encoding; print what the server announces/sends.
        r.s.sendall(struct.pack(">BxHii", 2, 2, 0, -1063131698))
        r.s.settimeout(a.extended)
        deadline = time.time() + a.extended
        names = {0x01000000: "caps", 0x02000000: "request", 0x04000000: "peek", 0x08000000: "notify",
                 0x10000000: "provide", 0x1: "text", 0x2: "rtf", 0x4: "html", 0x8: "dib", 0x10: "files"}
        try:
            while time.time() < deadline:
                (t,) = r.rd(1)
                if t == 3:
                    (n,) = struct.unpack(">xxxi", r.rd(7))
                    if n < 0:
                        body = r.rd(-n)
                        (flags,) = struct.unpack(">I", body[:4])
                        print("extended clipboard from server: flags=0x%08x (%s) +%d bytes" % (
                            flags, ",".join(v for k, v in names.items() if flags & k), len(body) - 4))
                        if flags & 0x01000000:
                            print("  caps sizes:", [struct.unpack(">I", body[4 + 4 * i:8 + 4 * i])[0]
                                                    for i in range((len(body) - 4) // 4)])
                    else:
                        print("legacy ServerCutText:", r.rd(n).decode("latin-1"))
                elif t == 0:
                    (nrects,) = struct.unpack(">xH", r.rd(3))
                    for _ in range(nrects):
                        x, y, w, h, enc = struct.unpack(">HHHHi", r.rd(12))
                        if enc == 0:
                            r.rd(w * h * 4)
                elif t == 1:
                    _, ncol = struct.unpack(">xHH", r.rd(5))
                    r.rd(ncol * 6)
        except (TimeoutError, OSError):
            pass
        return 0
    if a.send is not None:
        data = a.send.encode("latin-1")
        r.s.sendall(struct.pack(">BxxxI", 6, len(data)) + data)
        print(f"sent ClientCutText ({len(data)} bytes)")
        time.sleep(a.hold)
    if a.expect_from_server:
        r.s.settimeout(a.expect_from_server)
        r.s.sendall(struct.pack(">BBHHHH", 3, 1, 0, 0, r.w, r.h))
        deadline = time.time() + a.expect_from_server
        while time.time() < deadline:
            (t,) = r.rd(1)
            if t == 3:
                (n,) = struct.unpack(">xxxI", r.rd(7))
                print("ServerCutText:", r.rd(n).decode("latin-1"))
                return 0
            if t == 0:
                (nrects,) = struct.unpack(">xH", r.rd(3))
                for _ in range(nrects):
                    x, y, w, h, enc = struct.unpack(">HHHHi", r.rd(12))
                    if enc == 0:
                        r.rd(w * h * 4)
                    elif enc in (-223, -308):  # DesktopSize / ExtendedDesktopSize: no payload we requested
                        pass
                r.s.sendall(struct.pack(">BBHHHH", 3, 1, 0, 0, r.w, r.h))
            elif t == 1:
                _, ncol = struct.unpack(">xHH", r.rd(5))
                r.rd(ncol * 6)
        print("no ServerCutText")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
