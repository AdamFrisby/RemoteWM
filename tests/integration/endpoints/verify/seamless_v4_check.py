#!/usr/bin/env python3
"""Protocol v4 check of a running remotewm-seamless-agent (ADR 0012, file drag and drop), stdlib only.

    seamless_v4_check.py HOST PORT [--exec CONTAINER] [--user rws]

Connects as a v4 client and checks: hello offers max_version 4 with the caps transfer / drop_inject / drag_out;
hello_ack says version 4; a dedicated transfer connection ("role":"transfer") is accepted; a manifest of two files
in a nested directory is offered and the agent pulls every byte by range reads, verifies each file by SHA-256
(digest request) and reports Complete; a drop onto a window that is not XdndAware (the endpoints' X11 sample
apps) is refused with "no_drop_target"; a drag_out without a drag answers "no_drag"; a second transfer is
cancelled. With --exec the staged files are checked inside the container (sha256sum, mode, location under
~/.cache/remotewm-host/drops). Prints one OK/FAIL line; exit status 0/1.
"""
import argparse, hashlib, json, os, socket, struct, subprocess, sys, time

MAGIC = b"\xf5W"


def frame(payload):
    return MAGIC + bytes([3, 0]) + struct.pack("<I", len(payload)) + payload


def head(t, tid):
    return bytes([t, 1]) + tid


def offer(tid, entries):
    b = head(1, tid) + bytes([0]) + struct.pack("<I", len(entries))
    for eid, path, kind, size in entries:
        p = path.encode()
        b += struct.pack("<IBQqH", eid, kind, size, 0, len(p)) + p
    return b


class Stream:
    def __init__(self, host, port):
        self.s = socket.create_connection((host, port), timeout=10)
        self.buf = b""

    def send_line(self, obj):
        self.s.sendall((json.dumps(obj) + "\n").encode())

    def _fill(self, deadline):
        left = deadline - time.time()
        if left <= 0:
            raise TimeoutError("no message from the agent")
        self.s.settimeout(left)
        chunk = self.s.recv(1 << 20)
        if not chunk:
            raise ConnectionError("agent closed the connection")
        self.buf += chunk

    def next(self, timeout=10.0):
        """A JSON object or ('bin', type, payload)."""
        deadline = time.time() + timeout
        while True:
            if self.buf[:2] == MAGIC and len(self.buf) >= 8:
                n = struct.unpack("<I", self.buf[4:8])[0]
                if len(self.buf) >= 8 + n:
                    t, p = self.buf[2], self.buf[8:8 + n]
                    self.buf = self.buf[8 + n:]
                    return ("bin", t, p)
            elif self.buf[:1] not in (b"", MAGIC[:1]) and b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                if line.strip():
                    return json.loads(line)
                continue
            self._fill(deadline)

    def until(self, pred, timeout=10.0):
        deadline = time.time() + timeout
        while True:
            m = self.next(max(0.05, deadline - time.time()))
            if isinstance(m, dict) and pred(m):
                return m


def check(a):
    me = f"verify-v4-{os.getpid()}"
    ident = {"id": me, "name": "endpoint v4 verify", "color": "#808080"}
    c = Stream(a.host, a.port)
    hello = c.next()
    if hello.get("type") != "hello" or hello.get("error"):
        return f"not served: {hello}"
    caps = hello.get("caps", [])
    missing = [x for x in ("transfer", "drop_inject", "drag_out") if x not in caps]
    if hello.get("max_version", 1) < 4 or missing:
        return f"agent does not offer v4 (max_version={hello.get('max_version')}, missing caps {missing})"
    lazy = "lazy_tree" in caps
    c.send_line({"type": "hello", "req": 1, "version": 4, "frames": False, "input": True, "client": ident})
    ack = c.until(lambda m: m.get("type") == "hello_ack")
    if ack.get("version") != 4:
        return f"v4 not acknowledged: {ack}"
    snap = c.until(lambda m: m.get("type") == "snapshot")
    wins = [w for w in snap["windows"] if "mapped" in w.get("state", []) and "override_redirect" not in w.get("state", [])]
    notes = [f"lazy_tree={'yes' if lazy else 'no'}"]

    # Dedicated transfer connection: the hello goes first, without waiting for the agent's.
    t = Stream(a.host, a.port)
    t.send_line({"type": "hello", "req": 1, "version": 4, "frames": False, "input": False, "client": ident, "role": "transfer", "transfer": True})
    tack = t.until(lambda m: m.get("type") == "hello_ack" or (m.get("type") == "hello" and m.get("error")))
    if tack.get("type") != "hello_ack" or not tack.get("transfer"):
        return f"transfer connection refused: {tack}"

    files = {2: os.urandom(1000), 4: os.urandom(300000)}
    entries = [(1, "remotewm-v4-check", 1, 0), (2, "remotewm-v4-check/a.txt", 0, 1000), (3, "remotewm-v4-check/sub", 1, 0), (4, "remotewm-v4-check/sub/b.bin", 0, 300000)]
    tid = os.urandom(16)
    t.s.sendall(frame(offer(tid, entries)))
    served, digests, deadline = 0, 0, time.time() + 30
    while True:
        m = t.next(max(0.05, deadline - time.time()))
        if isinstance(m, dict):
            continue
        _, typ, p = m
        if typ != 3 or p[2:18] != tid:
            continue
        kind = p[0]
        if kind == 2:  # Accept
            continue
        if kind == 3:  # ReadRequest
            req, entry, off, length = struct.unpack("<IIQI", p[18:38])
            data = files[entry][off:off + length]
            t.s.sendall(frame(head(4, tid) + struct.pack("<IIQBI", req, entry, off, 0, len(data)) + data))
            served += len(data)
        elif kind == 6:  # DigestRequest
            entry = struct.unpack("<I", p[18:22])[0]
            t.s.sendall(frame(head(7, tid) + struct.pack("<I", entry) + hashlib.sha256(files[entry]).digest()))
            digests += 1
        elif kind == 8:  # Complete
            break
        elif kind == 9:  # Cancel
            return f"agent cancelled the transfer: {p[19:19 + p[18]].decode(errors='replace')}"
    if served != 301000 or digests != 2:
        return f"agent pulled {served} bytes / {digests} digests (expected 301000 / 2)"
    notes.append("transfer staged + verified (301000 bytes, 2 digests)")

    if a.exec:
        sid = tid.hex()
        cmd = (f"cd ~/.cache/remotewm-host/drops/{sid}/files/remotewm-v4-check && sha256sum a.txt sub/b.bin && stat -c %a a.txt "
               f"&& stat -c %a ~/.cache/remotewm-host/drops/{sid} && test -e ~/.cache/remotewm-host/drops/{sid}/.complete")
        out = subprocess.run(["docker", "exec", "-u", a.user, a.exec, "sh", "-c", cmd], capture_output=True, text=True)
        lines = out.stdout.split("\n")
        if out.returncode != 0 or len(lines) < 4:
            return f"staged files not found in {a.exec}: {out.stdout} {out.stderr}"
        if hashlib.sha256(files[2]).hexdigest() not in lines[0] or hashlib.sha256(files[4]).hexdigest() not in lines[1]:
            return f"staged content differs: {lines[:2]}"
        if lines[2] != "644" or lines[3] != "700":
            return f"staged modes {lines[2]} (file) / {lines[3]} (transfer dir), want 644 / 700"
        notes.append("staged files byte-exact in the container (0644 in a 0700 dir)")

    # Drop onto an X11 sample app (not XdndAware): refused, never faked.
    if wins:
        w = wins[0]
        c.send_line({"type": "drop", "req": 5, "id": w["id"], "x": min(10, w["w"] - 1), "y": min(10, w["h"] - 1),
                     "transfer": tid.hex(), "actions": ["copy", "move"]})
        r = c.until(lambda m: m.get("type") == "result" and m.get("req") == 5, 15)
        if r.get("ok") or r.get("error") not in ("no_drop_target", "refused"):
            return f"drop onto '{w.get('title')}' was not refused: {r}"
        notes.append(f"drop onto non-XDND '{w.get('title')}' refused ({r.get('error')})")
        c.send_line({"type": "drag_out", "req": 6, "id": w["id"], "x": 5, "y": 5, "buttons": 1})
        r = c.until(lambda m: m.get("type") == "result" and m.get("req") == 6, 15)
        if r.get("ok") or r.get("error") != "no_drag":
            return f"drag_out without a drag: {r}"
        notes.append("drag_out without a drag -> no_drag")

    # A second transfer, cancelled after the first read.
    tid2 = os.urandom(16)
    t.s.sendall(frame(offer(tid2, [(1, "big.bin", 0, 50 << 20)])))
    m = t.next()
    while not (isinstance(m, tuple) and m[2][0] == 3 and m[2][2:18] == tid2):
        m = t.next()
    reason = b"cancelled"
    t.s.sendall(frame(head(9, tid2) + bytes([len(reason)]) + reason))
    notes.append("second transfer cancelled")
    if a.exec:
        time.sleep(1.0)
        out = subprocess.run(["docker", "exec", "-u", a.user, a.exec, "sh", "-c", f"test ! -e ~/.cache/remotewm-host/drops/{tid2.hex()}"])
        if out.returncode != 0:
            return "cancelled transfer still staged"
        notes.append("its staging was removed")
    return "OK: " + "; ".join(notes)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host")
    ap.add_argument("port", type=int)
    ap.add_argument("--exec", default="")
    ap.add_argument("--user", default="remotewm")
    a = ap.parse_args()
    try:
        r = check(a)
    except Exception as e:  # noqa: BLE001 - one line verdict
        r = f"{type(e).__name__}: {e}"
    ok = r.startswith("OK")
    print(f"{'OK  ' if ok else 'FAIL'} {a.host}:{a.port} seamless v4: {r[4:] if ok else r}")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
