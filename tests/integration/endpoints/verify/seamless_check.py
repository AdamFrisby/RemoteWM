#!/usr/bin/env python3
"""Check a test endpoint's rws-seamless-agent (ADR 0009, protocol v1 + v2) from the host. Stdlib only.

   seamless_check.py HOST PORT [--exec CONTAINER] [--min-windows N] [--expect-title SUBSTR]... [--focus]
                               [--per-window] [--stream-title SUBSTR --stream-colour '#rrggbb']

The agent serves ONE controller at a time. If the TCP port is busy (e.g. a demo rws-core is connected, so no
hello arrives) and --exec is given, the same checks run against a private agent instance started inside the
container with `docker exec ... rws-seamless-agent --stdio` (same binary, same X display).

--per-window negotiates protocol v2 and checks the binary frame channel: every mapped window delivers a
complete keyframe that decodes to exactly width*height*4 bytes, the ticking label window then delivers a
delta, tiers and (harmless) pointer injection are acknowledged, and the window named by --stream-title is
dominated by --stream-colour in ITS OWN stream."""
import argparse, json, os, select, socket, struct, subprocess, sys, time, zlib

MAX_DIM, MAX_MSG = 8192, 16 << 20
F_PREMULT, F_KEY, F_END = 1, 2, 4


class Busy(Exception):
    pass


class Conn:
    """Mixed JSON-lines / binary-message reader over a socket or a pair of pipes."""

    def __init__(self, rfd, wfd, closer):
        self.rfd, self.wfd, self.closer, self.buf, self.binary = rfd, wfd, closer, b"", False

    @staticmethod
    def tcp(host, port):
        s = socket.create_connection((host, port), timeout=5)
        return Conn(s.fileno(), s.fileno(), lambda: s.close()), s

    @staticmethod
    def docker(container):
        p = subprocess.Popen(["docker", "exec", "-i", "-u", "rws", "-e", "DISPLAY=:1", container,
                              "/opt/rws-seamless/rws-seamless-agent", "--stdio"],
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, bufsize=0)
        def close():
            try: p.stdin.close()
            except OSError: pass
            try: p.wait(timeout=3)
            except subprocess.TimeoutExpired: p.kill()
        return Conn(p.stdout.fileno(), p.stdin.fileno(), close)

    def send(self, obj):
        data = (json.dumps(obj) + "\n").encode()
        while data:
            data = data[os.write(self.wfd, data):]

    def _fill(self, deadline):
        left = deadline - time.time()
        if left <= 0 or not select.select([self.rfd], [], [], left)[0]:
            raise TimeoutError("timed out waiting for the agent")
        d = os.read(self.rfd, 1 << 16)
        if not d:
            raise EOFError("agent closed the connection")
        self.buf += d

    def recv(self, timeout=8.0):
        """-> ("json", obj) | ("bin", type, payload)"""
        deadline = time.time() + timeout
        while True:
            self.buf = self.buf.lstrip(b"\r\n")
            if self.buf:
                if self.binary and self.buf[0] == 0xF5:
                    if len(self.buf) >= 8:
                        if self.buf[1] != 0x57 or self.buf[3] != 0:
                            raise ValueError("bad binary message header")
                        n = struct.unpack_from("<I", self.buf, 4)[0]
                        if n > MAX_MSG:
                            raise ValueError("binary message exceeds the size cap")
                        if len(self.buf) >= 8 + n:
                            t, payload = self.buf[2], self.buf[8:8 + n]
                            self.buf = self.buf[8 + n:]
                            return ("bin", t, payload)
                else:
                    nl = self.buf.find(b"\n")
                    if nl >= 0:
                        line, self.buf = self.buf[:nl], self.buf[nl + 1:]
                        return ("json", json.loads(line))
                    if len(self.buf) > (1 << 20):
                        raise ValueError("line exceeds 1 MiB")
            self._fill(deadline)

    def recv_json(self, timeout=8.0):
        while True:
            m = self.recv(timeout)
            if m[0] == "json":
                return m[1]


def parse_frame(payload):
    """Strict parse of a WindowFrame payload -> (window, generation, w, h, flags, [(x, y, w, h, pixels)])."""
    if len(payload) < 20:
        raise ValueError("truncated frame header")
    window, gen, w, h, flags, count = struct.unpack_from("<QIHHHH", payload, 0)
    if not (0 < w <= MAX_DIM and 0 < h <= MAX_DIM) or gen == 0 or window == 0 or flags & ~7:
        raise ValueError(f"bad frame header window={window} gen={gen} {w}x{h} flags={flags}")
    off, rects = 20, []
    for _ in range(count):
        if off + 16 > len(payload):
            raise ValueError("truncated rect header")
        x, y, rw, rh, enc, _p0, _p1, _p2, n = struct.unpack_from("<HHHHBBBBI", payload, off)
        off += 16
        if rw == 0 or rh == 0 or x + rw > w or y + rh > h or off + n > len(payload):
            raise ValueError("rect outside frame or truncated")
        data = payload[off:off + n]
        off += n
        if enc == 1:
            d = zlib.decompressobj()
            data = d.decompress(data, rw * rh * 4 + 1)
            if not d.eof or d.unused_data:
                raise ValueError("zlib rect does not end where it should")
        elif enc != 0:
            raise ValueError("unknown pixel encoding")
        if len(data) != rw * rh * 4:
            raise ValueError(f"rect decodes to {len(data)} bytes, expected {rw * rh * 4}")
        rects.append((x, y, rw, rh, data))
    if off != len(payload):
        raise ValueError("trailing bytes after frame")
    return window, gen, w, h, flags, rects


def colour_share(px, w, h, rgb, tol=24):
    """Fraction of pixels (B,G,R,A bytes) within `tol` of rgb; sampled on a grid for speed."""
    r0, g0, b0 = rgb
    hit = n = 0
    step = max(1, (w * h) // 20000)
    for i in range(0, w * h, step):
        b, g, r = px[i * 4], px[i * 4 + 1], px[i * 4 + 2]
        hit += abs(r - r0) <= tol and abs(g - g0) <= tol and abs(b - b0) <= tol
        n += 1
    return hit / max(1, n)


def check(c, a, where, via):
    hello = c.recv_json(3.0)
    if hello.get("type") != "hello" or hello.get("version") != 1 or hello.get("mode") != "region_carved":
        return f"unexpected hello {hello}"
    snap = c.recv_json()
    wins = {w["id"]: w for w in snap.get("windows", [])} if snap.get("type") == "snapshot" else {}
    top = [w for w in wins.values() if "override_redirect" not in w["state"]]
    titles = [w["title"] for w in top]
    if len(top) < a.min_windows:
        return f"only {len(top)} windows: {titles}"
    for want in a.expect_title:
        if not any(want in t for t in titles):
            return f"no window titled *{want}*: {titles}"
    notes = []
    if a.focus:
        # xclock/xeyes set WM_HINTS input=False: the WM raises but never focuses them, so use an xterm.
        target = next((w for w in top if "focused" not in w["state"] and w.get("app") == "XTerm"), None)
        if target is None:
            return "no unfocused window to focus"
        c.send({"type": "focus", "req": 1, "id": target["id"]})
        c.send({"type": "raise", "req": 2, "id": target["id"]})
        ok, results, deadline = False, {}, time.time() + 8
        while time.time() < deadline and not (ok and 1 in results):
            m = c.recv_json()
            if m["type"] == "result": results[m["req"]] = m["ok"]
            elif m["type"] in ("window_changed", "window_added") and m["window"]["id"] == target["id"]:
                ok = "focused" in m["window"]["state"] and "occluded" not in m["window"]["state"]
        if not (ok and results.get(1)):
            return f"focus of '{target['title']}' not confirmed (results {results})"
        notes.append(f"focus+raise '{target['title']}' confirmed")

    if a.per_window:
        caps = hello.get("caps", [])
        if hello.get("max_version", 1) < 2 or "per_window_pixels" not in caps or "input" not in caps:
            return f"agent does not offer per-window capture + input (max_version={hello.get('max_version')}, caps={caps})"
        c.send({"type": "hello", "req": 10, "version": 2, "frames": True, "input": True, "encodings": ["zlib", "raw"]})
        while True:
            ack = c.recv_json()
            if ack.get("type") == "hello_ack": break
        if not (ack.get("frames") and ack.get("input") and ack.get("version") == 2 and ack.get("req") == 10):
            return f"per-window capture / input not acknowledged: {ack}"
        c.binary = True
        want = {w["id"] for w in top if "mapped" in w["state"] and "minimised" not in w["state"]}
        label = next((w for w in top if a.stream_title and a.stream_title in w["title"]), None)
        if a.stream_title and label is None:
            return f"no window titled *{a.stream_title}* for the stream colour check"
        surf, keyed, deltas, cursor, results, sent_input = {}, set(), {}, 0, {}, False
        deadline = time.time() + 15
        def done():
            return (want <= keyed and 11 in results and 12 in results and
                    (label is None or deltas.get(label["id"], 0) >= 1))
        while not done():
            if time.time() > deadline:
                missing = [wins[i]["title"] for i in want - keyed]
                return (f"per-window streams incomplete: no keyframe for {missing}, "
                        f"label deltas={deltas.get(label['id'], 0) if label else '-'}, results={results}")
            m = c.recv(max(0.1, deadline - time.time()))
            if m[0] == "json":
                j = m[1]
                if j["type"] == "sync": c.send({"type": "sync_ack", "req": j["seq"]})
                elif j["type"] == "result": results[j["req"]] = j
                elif j["type"] in ("window_added", "window_changed"): wins[j["window"]["id"]] = j["window"]
                continue
            if m[1] == 2: cursor += 1; continue
            if m[1] != 1: continue
            win, gen, w, h, flags, rects = parse_frame(m[2])
            s = surf.get(win)
            if s is None or s["gen"] != gen:
                if not flags & F_KEY:
                    return f"window {win}: first frame of generation {gen} is not a keyframe"
                s = surf[win] = {"gen": gen, "w": w, "h": h, "px": bytearray(w * h * 4), "open_key": True}
            elif (s["w"], s["h"]) != (w, h):
                return f"window {win}: size changed without a new generation"
            for x, y, rw, rh, data in rects:
                for row in range(rh):
                    o = ((y + row) * w + x) * 4
                    s["px"][o:o + rw * 4] = data[row * rw * 4:(row + 1) * rw * 4]
            if flags & F_END:
                if flags & F_KEY: keyed.add(win)
                else: deltas[win] = deltas.get(win, 0) + 1
                if not sent_input and label is not None and label["id"] in keyed:
                    # Harmless requests: a tier change and a pointer move over the label window.
                    sent_input = True
                    c.send({"type": "set_tier", "req": 11, "id": label["id"], "tier": "visible"})
                    c.send({"type": "pointer", "req": 12, "id": label["id"], "action": "move", "x": 5, "y": 5})
                elif not sent_input and label is None:
                    sent_input = True
                    any_id = next(iter(want))
                    c.send({"type": "set_tier", "req": 11, "id": any_id, "tier": "visible"})
                    c.send({"type": "pointer", "req": 12, "id": any_id, "action": "move", "x": 1, "y": 1})
        for r in (11, 12):
            if not results[r].get("ok"):
                return f"request {r} refused: {results[r]}"
        for win in want:
            mw, s = wins[win], surf[win]
            if (s["w"], s["h"]) != (mw["w"], mw["h"]):
                return f"stream of '{mw['title']}' is {s['w']}x{s['h']}, window is {mw['w']}x{mw['h']}"
        note = f"per-window: {len(keyed)} keyframes ({ack.get('encoding')}), cursor msgs {cursor}, tier+pointer ok"
        if label is not None:
            s = surf[label["id"]]
            rgb = tuple(int(a.stream_colour[i:i + 2], 16) for i in (1, 3, 5))
            share = colour_share(s["px"], s["w"], s["h"], rgb)
            if share < 0.5:
                return f"stream of '{label['title']}' is only {share:.0%} {a.stream_colour}"
            note += f", '{label['title']}' stream {s['w']}x{s['h']} is {share:.0%} {a.stream_colour} and ticking"
        notes.append(note)
    d = hello["desktop"]
    extra = ("; " + "; ".join(notes)) if notes else ""
    print(f"OK   {where} seamless agent{via}: {hello.get('agent')} {hello['mode']} max_version={hello.get('max_version', 1)} "
          f"{d['w']}x{d['h']}, {len(top)} windows {titles}{extra}")
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host"); ap.add_argument("port", type=int)
    ap.add_argument("--exec", dest="container", help="container to fall back to (docker exec ... --stdio) when the port is busy")
    ap.add_argument("--min-windows", type=int, default=3)
    ap.add_argument("--expect-title", action="append", default=[])
    ap.add_argument("--focus", action="store_true", help="focus+raise a non-focused window and wait for confirmation")
    ap.add_argument("--per-window", action="store_true", help="negotiate protocol v2 and check the per-window frame channel")
    ap.add_argument("--stream-title"); ap.add_argument("--stream-colour")
    a = ap.parse_args()
    where = f"{a.host}:{a.port}"
    attempts = [("", lambda: Conn.tcp(a.host, a.port)[0])]
    if a.container:
        attempts.append((f" (port busy: another controller is connected; checked via docker exec {a.container})",
                         lambda: Conn.docker(a.container)))
    err = "no attempt"
    for i, (via, opener) in enumerate(attempts):
        try:
            c = opener()
        except OSError as e:
            print(f"FAIL {where} seamless: connect: {e}"); return 1
        try:
            if i == 0 and a.container:
                # Peek: a busy agent accepts nothing, so no hello arrives.
                try:
                    c._fill(time.time() + 3.0)
                except TimeoutError:
                    raise Busy()
            err = check(c, a, where, via)
        except Busy:
            err = "port busy"
            continue
        except (OSError, EOFError, ValueError, KeyError, TimeoutError, zlib.error) as e:
            err = str(e) or type(e).__name__
        finally:
            c.closer()
        break
    if err:
        print(f"FAIL {where} seamless: {err}"); return 1
    return 0


sys.exit(main())
