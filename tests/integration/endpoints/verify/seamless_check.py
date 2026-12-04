#!/usr/bin/env python3
"""Check a test endpoint's rws-seamless-agent (ADR 0009 protocol v1) from the host. Stdlib only.
   seamless_check.py HOST PORT [--min-windows N] [--expect-title SUBSTR]... [--focus]"""
import argparse, json, socket, sys, time

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host"); ap.add_argument("port", type=int)
    ap.add_argument("--min-windows", type=int, default=3)
    ap.add_argument("--expect-title", action="append", default=[])
    ap.add_argument("--focus", action="store_true", help="focus+raise a non-focused window and wait for confirmation")
    a = ap.parse_args()
    where = f"{a.host}:{a.port}"
    try:
        s = socket.create_connection((a.host, a.port), timeout=5)
    except OSError as e:
        print(f"FAIL {where} seamless: connect: {e}"); return 1
    s.settimeout(8)
    f = s.makefile("rwb", buffering=0)
    def msg():
        line = f.readline(1 << 20)
        if not line: raise EOFError("agent closed the connection")
        return json.loads(line)
    try:
        hello = msg()
        if hello.get("type") != "hello" or hello.get("version") != 1 or hello.get("mode") != "region_carved":
            print(f"FAIL {where} seamless: unexpected hello {hello}"); return 1
        snap = msg()
        wins = {w["id"]: w for w in snap.get("windows", [])} if snap.get("type") == "snapshot" else {}
        top = [w for w in wins.values() if "override_redirect" not in w["state"]]
        titles = [w["title"] for w in top]
        if len(top) < a.min_windows:
            print(f"FAIL {where} seamless: only {len(top)} windows: {titles}"); return 1
        for want in a.expect_title:
            if not any(want in t for t in titles):
                print(f"FAIL {where} seamless: no window titled *{want}*: {titles}"); return 1
        note = ""
        if a.focus:
            # xclock/xeyes set WM_HINTS input=False: the WM raises but never focuses them, so use an xterm.
            target = next((w for w in top if "focused" not in w["state"] and w.get("app") == "XTerm"), None)
            if target is None:
                print(f"FAIL {where} seamless: no unfocused window to focus"); return 1
            f.write((json.dumps({"type": "focus", "req": 1, "id": target["id"]}) + "\n" +
                     json.dumps({"type": "raise", "req": 2, "id": target["id"]}) + "\n").encode())
            ok = False; results = {}
            deadline = time.time() + 8
            while time.time() < deadline and not (ok and 1 in results):
                m = msg()
                if m["type"] == "result": results[m["req"]] = m["ok"]
                elif m["type"] in ("window_changed", "window_added") and m["window"]["id"] == target["id"]:
                    ok = "focused" in m["window"]["state"] and "occluded" not in m["window"]["state"]
            if not (ok and results.get(1)):
                print(f"FAIL {where} seamless: focus of '{target['title']}' not confirmed (results {results})"); return 1
            note = f"; focus+raise '{target['title']}' confirmed"
        d = hello["desktop"]
        print(f"OK   {where} seamless agent: {hello['mode']} {d['w']}x{d['h']}, {len(top)} windows {titles}{note}")
        return 0
    except (OSError, EOFError, ValueError, KeyError) as e:
        print(f"FAIL {where} seamless: {e}"); return 1

sys.exit(main())
