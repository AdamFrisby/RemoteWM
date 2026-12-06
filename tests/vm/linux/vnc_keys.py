#!/usr/bin/env python3
"""Reference RFB key typist (stdlib only): types TEXT as KeyEvent down/up pairs with GAP seconds between keys,
to tell server-side key reordering/loss from client-side problems. Letters, digits, space and Return (\\n) only.

  vnc_keys.py HOST PORT --password-file F --text TEXT [--gap 0.0]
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
    ap.add_argument("--text", required=True)
    ap.add_argument("--gap", type=float, default=0.0)
    a = ap.parse_args()
    with open(a.password_file) as f:
        pw = f.read().strip()
    r = Rfb(a.host, a.port)
    r.handshake(pw)
    for c in a.text.encode().decode("unicode_escape"):
        ks = 0xFF0D if c == "\n" else ord(c)
        r.s.sendall(struct.pack(">BBxxI", 4, 1, ks) + struct.pack(">BBxxI", 4, 0, ks))
        if a.gap:
            time.sleep(a.gap)
    time.sleep(1.0)
    print(f"typed {len(a.text)} keys (gap {a.gap}s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
