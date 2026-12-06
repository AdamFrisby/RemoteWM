#!/usr/bin/env python3
"""Per-hop attribution of a trace.sh run (docs/performance/latency.md).

    trace_analyze.py <trace dir> [server_port]

For every key/motion sample it lines up (all on CLOCK_MONOTONIC):
  t0        harness injects the input (XTEST)            t_in_wire  input leaves the client on the wire
  t_recv    probe receives the event                     t_paint    probe repaint finished (XSync)
  t_out     first server->client byte after t_paint      t_out_end  last server->client byte before t1
  and, for RemoteWM (strace): worker read of the update, worker -> core send, core read, core -> shell send,
  shell read, first shell write to the X server after that (the frame being drawn)
  t1        harness sees the new marker on the client's screen
and prints the median and p95 of each consecutive stage.
"""
import csv, json, os, re, struct, sys


def pct(xs, p):
    xs = sorted(xs)
    if not xs:
        return float("nan")
    return xs[min(len(xs) - 1, int(round((len(xs) - 1) * p)))]


def read_pcap(path, port):
    pk = []
    with open(path, "rb") as f:
        gh = f.read(24)
        magic = struct.unpack("<I", gh[:4])[0]
        ns = magic == 0xa1b23c4d
        link = struct.unpack("<I", gh[20:24])[0]
        while True:
            h = f.read(16)
            if len(h) < 16:
                break
            s, frac, incl, orig = struct.unpack("<IIII", h)
            data = f.read(incl)
            t = s * 1_000_000_000 + (frac if ns else frac * 1000)
            off = 14 if link == 1 else (16 if link == 113 else 0)
            ip = data[off:]
            if len(ip) < 20 or ip[0] >> 4 != 4:
                continue
            ihl = (ip[0] & 15) * 4
            tot = struct.unpack(">H", ip[2:4])[0]
            tcp = ip[ihl:]
            sp, dp = struct.unpack(">HH", tcp[:4])
            doff = (tcp[12] >> 4) * 4
            payload = tot - ihl - doff
            if payload <= 0:
                continue
            pk.append((t, "s2c" if sp == port else "c2s", payload))
    return pk


STRACE = re.compile(r"^(\d+)\s+(\d+\.\d+)\s+(?:<\.\.\. )?(\w+)(?:\(| resumed>)(.*)\s=\s(-?\d+)(?:\s.*)?$")


def read_strace(path, off):
    ev = []
    if not os.path.exists(path):
        return ev
    for line in open(path, errors="replace"):
        m = STRACE.match(line)
        if not m:
            continue
        pid, ts, call, args, ret = m.groups()
        ret = int(ret)
        if ret <= 0:
            continue
        fd = re.match(r"\s*(\d+)", args)
        t = int(round(float(ts) * 1e9)) - off
        ev.append((t, call, int(fd.group(1)) if fd else -1, ret, int(pid)))
    ev.sort()
    return ev


def first_after(ev, t, pred=lambda e: True):
    lo, hi = 0, len(ev)
    while lo < hi:
        mid = (lo + hi) // 2
        if ev[mid][0] < t:
            lo = mid + 1
        else:
            hi = mid
    for e in ev[lo:]:
        if pred(e):
            return e
    return None


def main():
    d = sys.argv[1]
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 5901
    offs = [int(x) for x in open(os.path.join(d, "clock.txt")).read().split()]
    off = sum(offs) // len(offs)
    pk = [(t - off, dirn, n) for t, dirn, n in read_pcap(os.path.join(d, "wire.pcap"), port)]
    s2c = [p for p in pk if p[1] == "s2c"]
    c2s = [p for p in pk if p[1] == "c2s"]
    probe = {}
    for line in open(os.path.join(d, "probe.log")):
        p = line.split()
        probe.setdefault(int(p[0]) % 4096, []).append((int(p[2]), int(p[3])))
    worker = read_strace(os.path.join(d, "strace.remotewm-vnc-worker"), off) or read_strace(os.path.join(d, "strace.remotewm-rdp-worker"), off)
    core = read_strace(os.path.join(d, "strace.remotewm-core"), off)
    shell = read_strace(os.path.join(d, "strace.remotewm-shell"), off)
    stages = {}
    names = []

    def add(name, v):
        if name not in stages:
            stages[name] = []
            names.append(name)
        stages[name].append(v / 1e6)
    for r in csv.DictReader(open(os.path.join(d, "samples.csv"))):
        if r["status"] != "ok":
            continue
        t0, t1, exp = int(r["t0_ns"]), int(r["t1_ns"]), int(r["expected"])
        cands = [x for x in probe.get(exp, []) if x[0] >= t0]
        if not cands:
            continue
        trecv, tpaint = min(cands)
        win = first_after(c2s, t0)
        out = first_after(s2c, tpaint)
        if not out or out[0] > t1:
            continue
        last = [p for p in s2c if out[0] <= p[0] <= t1]
        tout_end = last[-1][0] if last else out[0]
        chain = [("t0", t0)]
        if win and win[0] < trecv:
            chain.append(("input on wire", win[0]))
        chain += [("probe recv", trecv), ("probe painted", tpaint), ("update first byte", out[0]),
                  ("update last byte", tout_end)]
        if worker:
            w_in = first_after(worker, out[0], lambda e: e[1] in ("read", "recvfrom", "recvmsg", "readv"))
            if w_in and w_in[0] < t1:
                chain.append(("worker read", w_in[0]))
                w_out = first_after(worker, tout_end, lambda e: e[1] in ("sendmsg", "write", "sendto", "writev") and e[3] < 4096)
                if w_out and w_out[0] < t1:
                    chain.append(("worker->core send", w_out[0]))
                    c_in = first_after(core, w_out[0], lambda e: e[1] in ("recvmsg", "read", "recvfrom"))
                    if c_in and c_in[0] < t1:
                        chain.append(("core read", c_in[0]))
                        c_out = first_after(core, c_in[0], lambda e: e[1] in ("sendmsg", "write", "sendto", "writev"))
                        if c_out and c_out[0] < t1:
                            chain.append(("core->shell send", c_out[0]))
                            s_in = first_after(shell, c_out[0], lambda e: e[1] in ("recvmsg", "read", "recvfrom"))
                            if s_in and s_in[0] < t1:
                                chain.append(("shell read", s_in[0]))
                                big = first_after(shell, s_in[0], lambda e: e[1] in ("write", "writev", "sendmsg", "sendto") and e[3] >= 64)
                                if big and big[0] < t1:
                                    chain.append(("shell X write", big[0]))
        chain.append(("t1 seen", t1))
        for (a, ta), (b, tb) in zip(chain, chain[1:]):
            add(f"{a} -> {b}", tb - ta)
        add("TOTAL", t1 - t0)
    res = {k: {"n": len(v), "p50": pct(v, .5), "p95": pct(v, .95)} for k, v in stages.items()}
    json.dump(res, open(os.path.join(d, "hops.json"), "w"), indent=1)
    w = max(len(k) for k in names) if names else 10
    print(f"{'stage':<{w}}  {'n':>4}  {'p50 ms':>8}  {'p95 ms':>8}")
    for k in names:
        print(f"{k:<{w}}  {res[k]['n']:>4}  {res[k]['p50']:>8.3f}  {res[k]['p95']:>8.3f}")


if __name__ == "__main__":
    main()
