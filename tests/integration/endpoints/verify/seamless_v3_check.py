#!/usr/bin/env python3
"""Protocol v3 check of a running remotewm-seamless-agent (ADR 0010), stdlib only.

    seamless_v3_check.py HOST PORT [--expect-app ID ...] [--launch ID --launch-class CLASS]

Connects as a v3 client (identity "verify-<pid>"), and checks: hello offers max_version 3 and the v3 caps;
hello_ack says version 3 with input; presence lists this client as "self"; the v3 snapshot carries window
metadata; focus_owner arrives; list_apps returns the catalogue (paged) including the expected entries, with
well-formed icons; an unknown app id and a path are refused; subscribe_stats yields plausible numbers; a window
icon can be fetched where a window has one. With --launch the entry is started and its window must appear
(this leaves that window open on the endpoint's desktop). Prints one OK/FAIL line; exit status 0/1.
"""
import argparse, base64, json, os, socket, sys, time


class Conn:
    def __init__(self, host, port):
        self.s = socket.create_connection((host, port), timeout=5)
        self.buf = b""

    def send(self, obj):
        self.s.sendall((json.dumps(obj) + "\n").encode())

    def recv(self, timeout=5.0):
        deadline = time.time() + timeout
        while b"\n" not in self.buf:
            left = deadline - time.time()
            if left <= 0:
                raise TimeoutError("no message from the agent")
            self.s.settimeout(left)
            chunk = self.s.recv(65536)
            if not chunk:
                raise ConnectionError("agent closed the connection")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def until(self, pred, timeout=8.0, seen=None):
        deadline = time.time() + timeout
        while True:
            m = self.recv(max(0.05, deadline - time.time()))
            if seen is not None:
                seen.append(m)
            if pred(m):
                return m


def check(a):
    me = f"verify-{os.getpid()}"
    c = Conn(a.host, a.port)
    hello = c.recv()
    if hello.get("type") != "hello" or hello.get("error"):
        return f"not served: {hello}"
    caps = hello.get("caps", [])
    missing = [x for x in ("presence", "window_meta", "icons", "apps", "stats") if x not in caps]
    if hello.get("max_version", 1) < 3 or missing:
        return f"agent does not offer v3 (max_version={hello.get('max_version')}, missing caps {missing})"
    c.recv()  # the v2-form snapshot
    c.send({"type": "hello", "req": 1, "version": 3, "frames": False, "input": True,
            "client": {"id": me, "name": "endpoint verify", "color": "#808080"}})
    seen = []
    ack = c.until(lambda m: m.get("type") == "hello_ack", seen=seen)
    if ack.get("version") != 3 or ack.get("req") != 1:
        return f"v3 not acknowledged: {ack}"
    if "multi_input" in caps and not ack.get("input"):
        return f"v3 client was not given input: {ack}"
    c.until(lambda m: m.get("type") == "focus_owner", seen=seen)  # presence, snapshot, focus_owner follow the ack
    presence = next((m for m in seen if m.get("type") == "presence"), None)
    snap = next((m for m in seen if m.get("type") == "snapshot"), None)
    if not presence or not any(p.get("self") and p.get("id") == me for p in presence["clients"]):
        return f"presence does not list this client as self: {presence}"
    if not snap:
        return "no v3 snapshot after hello_ack"
    wins = [w for w in snap["windows"] if "override_redirect" not in w.get("state", [])]
    if not wins or not all(w.get("class") for w in wins):
        return f"v3 snapshot lacks window classes: {[(w.get('title'), w.get('class')) for w in wins]}"
    notes = [f"{len(presence['clients'])} client(s) present", f"{len(wins)} windows with metadata"]

    # Catalogue.
    c.send({"type": "list_apps", "req": 2})
    apps, pages = [], 0
    while True:
        m = c.recv(10)
        if m.get("type") == "apps" and m.get("req") == 2:
            apps += m["apps"]
            pages += 1
        elif m.get("type") == "result" and m.get("req") == 2:
            if not m.get("ok"):
                return f"list_apps failed: {m}"
            break
    ids = [x["id"] for x in apps]
    for want in a.expect_app:
        if want not in ids:
            return f"catalogue lacks {want}: {ids}"
    icons = 0
    for x in apps:
        if "icon" not in x:
            continue
        data = base64.b64decode(x["icon"], validate=True)
        w, h = x.get("icon_w", 0), x.get("icon_h", 0)
        if not (0 < w <= 64 and 0 < h <= 64):
            return f"{x['id']}: icon size {w}x{h}"
        if x.get("icon_format") == "png":
            if data[:8] != b"\x89PNG\r\n\x1a\n":
                return f"{x['id']}: icon is not a PNG"
        elif x.get("icon_format") == "argb32":
            if len(data) != w * h * 4:
                return f"{x['id']}: argb32 icon has {len(data)} bytes for {w}x{h}"
        else:
            return f"{x['id']}: icon format {x.get('icon_format')}"
        icons += 1
    notes.append(f"{len(apps)} apps in {pages} page(s), {icons} with icons")
    for req, bad in ((3, "remotewm-no-such-app.desktop"), (4, "../../bin/sh.desktop"), (5, "sh -c id")):
        c.send({"type": "launch", "req": req, "app": bad})
        r = c.until(lambda m: m.get("type") == "result" and m.get("req") in (req, 0))
        if r.get("ok") or r.get("error") not in ("unknown_app", "bad_request"):
            return f"launch of {bad!r} was not refused: {r}"
    notes.append("unknown ids refused")

    # Stats.
    c.send({"type": "subscribe_stats", "req": 6, "interval_ms": 1000})
    st = c.until(lambda m: m.get("type") == "stats")
    if not (st.get("cpus", 0) > 0 and st.get("mem_total", 0) > 0 and st.get("hostname") and len(st.get("load", [])) == 3
            and 0 <= st.get("cpu_pct", -1) <= 100 and st.get("windows", 0) >= len(wins) - 1):
        return f"implausible stats: {st}"
    c.send({"type": "subscribe_stats", "req": 7, "interval_ms": 0})
    notes.append(f"stats ok ({st['hostname']}, {st['cpus']} cpus, load {st['load'][0]})")

    # Icon of the first window that has one.
    with_icon = next((w for w in wins if w.get("icon")), None)
    if with_icon:
        c.send({"type": "get_icon", "req": 8, "id": with_icon["id"]})
        ic = c.until(lambda m: m.get("type") == "icon" or (m.get("type") == "result" and m.get("req") == 8))
        if ic.get("type") != "icon" or len(base64.b64decode(ic["data"], validate=True)) != ic["w"] * ic["h"] * 4 or ic["w"] > 64 or ic["h"] > 64:
            return f"bad icon answer: {str(ic)[:200]}"
        notes.append(f"window icon {ic['w']}x{ic['h']}")

    if a.launch:
        c.send({"type": "launch", "req": 9, "app": a.launch})
        r = c.until(lambda m: m.get("type") == "result" and m.get("req") == 9)
        if not r.get("ok"):
            return f"launch of {a.launch} failed: {r}"
        known = {w["id"] for w in wins}
        try:
            w = c.until(lambda m: m.get("type") == "window_added" and m["window"]["id"] not in known and
                        (not a.launch_class or m["window"].get("class") == a.launch_class), timeout=15)
        except TimeoutError:
            return f"{a.launch} was started but no window appeared"
        notes.append(f"launched {a.launch}: window '{w['window'].get('title')}' ({w['window'].get('desktop_file') or 'no desktop_file'})")

    print(f"OK   {a.host}:{a.port} seamless agent v3: {hello.get('agent')}; " + "; ".join(notes))
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host"); ap.add_argument("port", type=int)
    ap.add_argument("--expect-app", action="append", default=[])
    ap.add_argument("--launch"); ap.add_argument("--launch-class")
    a = ap.parse_args()
    try:
        err = check(a)
    except (OSError, TimeoutError, ConnectionError, ValueError, KeyError) as e:
        err = f"{type(e).__name__}: {e}"
    if err:
        print(f"FAIL {a.host}:{a.port} seamless agent v3: {err}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
