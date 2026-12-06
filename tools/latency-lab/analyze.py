#!/usr/bin/env python3
"""Latency lab analysis (docs/performance/latency.md).

    analyze.py <result dir>      (the directory scripts/latency.sh wrote: cells/<profile>/<server>/<client>/<scenario>/r<N>/)

Joins every harness sample with the probe log (same CLOCK_MONOTONIC on both sides, see clock.json) and writes
<dir>/results/: samples.csv (joined, per sample), summary.csv + summary.json (per cell percentiles),
added.csv (RemoteWM minus the native client of the same server/profile/scenario), and PNG charts.

Per sample (input scenarios):  total = t1 - t0          (XTEST inject -> client has drawn the response)
                               input = t_recv - t0      (-> probe received the event on the remote display)
                               remote = t_paint - t_recv (probe repaint incl. XSync; the "endpoint app")
                               display = t1 - t_paint   (remote pixels -> server encode -> net -> client draw)
anim: latency = t1 - t_paint per observed frame; drops = frames never observed; interval = present-to-present.
"""
import csv, json, math, os, sys
from collections import defaultdict

MOD = 4096


def pct(xs, p):
    if not xs:
        return float("nan")
    xs = sorted(xs)
    k = (len(xs) - 1) * p
    f, c = math.floor(k), math.ceil(k)
    return xs[f] if f == c else xs[f] + (xs[c] - xs[f]) * (k - f)


def stats(xs):
    return {"n": len(xs), "p50": pct(xs, .5), "p95": pct(xs, .95), "p99": pct(xs, .99),
            "max": max(xs) if xs else float("nan"), "mean": sum(xs) / len(xs) if xs else float("nan")}


def read_probe(path):
    recs = []
    if not os.path.exists(path):
        return recs
    for line in open(path):
        p = line.split()
        if len(p) >= 4:
            recs.append((int(p[0]), p[1], int(p[2]), int(p[3])))
    return recs


def analyze_cell(d):
    meta = json.load(open(os.path.join(d, "meta.json"))) if os.path.exists(os.path.join(d, "meta.json")) else {}
    hj = os.path.join(d, "harness.json")
    meta["harness"] = json.load(open(hj)) if os.path.exists(hj) else {}
    probe = read_probe(os.path.join(d, "probe.log"))
    by_mod = defaultdict(list)
    for r in probe:
        by_mod[r[0] % MOD].append(r)
    rows, out = [], []
    sp = os.path.join(d, "samples.csv")
    if os.path.exists(sp):
        rows = list(csv.DictReader(open(sp)))
    sc = meta.get("scenario")
    for r in rows:
        t0, t1, tc = int(r["t0_ns"]), int(r["t1_ns"]), int(r["tcursor_ns"])
        o = {"scenario": r["scenario"], "sample": int(r["sample"]), "status": r["status"]}
        if r["scenario"] == "anim":
            v = int(r["observed"])
            # the probe stamps t_paint after XSync returns; a fast reader can see the pixels a few us earlier
            cands = [p for p in by_mod.get(v, []) if p[3] <= t1 + 2_000_000]
            if cands:
                p = max(cands, key=lambda x: x[3])
                o.update(seq=p[0], t_paint=p[3], t1=t1, latency_ms=(t1 - p[3]) / 1e6)
            out.append(o)
            continue
        o.update(t0=t0, t1=t1)
        if r["status"] == "ok" and t1 > 0:
            o["total_ms"] = (t1 - t0) / 1e6
        if tc > 0:
            o["cursor_ms"] = (tc - t0) / 1e6
        exp = int(r["expected"])
        cands = [p for p in by_mod.get(exp, []) if p[2] >= t0 - 1000]
        if cands:
            p = min(cands, key=lambda x: x[2])
            if t1 <= 0 or p[2] <= t1 + 1000:
                o.update(t_recv=p[2], t_paint=p[3], input_ms=(p[2] - t0) / 1e6, remote_ms=(p[3] - p[2]) / 1e6)
                if "total_ms" in o:
                    o["display_ms"] = (t1 - p[3]) / 1e6
        out.append(o)
    res = {"meta": meta, "n_rows": len(rows)}
    if sc == "anim":
        lat = [o["latency_ms"] for o in out if "latency_ms" in o]
        seqs = sorted(o["seq"] for o in out if "seq" in o)
        painted = [p for p in probe if p[1] == "a"]
        if seqs and painted:
            first, last = seqs[0], seqs[-1]
            n_painted = sum(1 for p in painted if first <= p[0] <= last)
            res["frames_painted"] = n_painted
            res["frames_seen"] = len(set(seqs))
            res["dropped_frac"] = 1 - len(set(seqs)) / n_painted if n_painted else float("nan")
        t1s = sorted(o["t1"] for o in out if "t1" in o)
        iv = [(b - a) / 1e6 for a, b in zip(t1s, t1s[1:])]
        res["latency"] = stats(lat)
        res["interval"] = stats(iv)
        if iv:
            m = sum(iv) / len(iv)
            res["interval"]["stdev"] = math.sqrt(sum((x - m) ** 2 for x in iv) / len(iv))
            res["interval"]["over_25ms"] = sum(1 for x in iv if x > 25) / len(iv)
        res["fps_seen"] = (len(t1s) - 1) / ((t1s[-1] - t1s[0]) / 1e9) if len(t1s) > 1 else 0
    else:
        for k in ("total_ms", "input_ms", "remote_ms", "display_ms", "cursor_ms"):
            res[k.replace("_ms", "")] = stats([o[k] for o in out if k in o])
        res["timeouts"] = sum(1 for o in out if o["status"] != "ok")
    return res, out


def main():
    root = sys.argv[1]
    resdir = os.path.join(root, "results")
    os.makedirs(resdir, exist_ok=True)
    cells = {}
    all_rows = []
    base = os.path.join(root, "cells")
    for dp, dn, fn in os.walk(base):
        if "meta.json" in fn:
            rel = os.path.relpath(dp, base).split(os.sep)
            if len(rel) != 5:
                continue
            res, out = analyze_cell(dp)
            cells["/".join(rel)] = res
            for o in out:
                all_rows.append(dict(zip(("profile", "server", "client", "scenario_dir", "rep"), rel), **o))
    # joined samples
    keys = ["profile", "server", "client", "scenario_dir", "rep", "scenario", "sample", "status", "t0", "t1",
            "t_recv", "t_paint", "seq", "total_ms", "input_ms", "remote_ms", "display_ms", "cursor_ms", "latency_ms"]
    with open(os.path.join(resdir, "samples.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=keys, extrasaction="ignore")
        w.writeheader()
        for r in all_rows:
            w.writerow(r)
    json.dump(cells, open(os.path.join(resdir, "summary.json"), "w"), indent=1, default=str)
    # flat summary
    hdr = ["profile", "server", "client", "scenario", "rep", "n", "timeouts", "p50", "p95", "p99", "max", "mean",
           "input_p50", "input_p95", "display_p50", "display_p95", "remote_p50", "cursor_p50", "drop_frac",
           "interval_p50", "interval_p95", "interval_stdev", "fps_seen", "loadavg_before", "host_cpu_busy"]
    flat = []
    for k, r in sorted(cells.items()):
        p, s, c, sc, rep = k.split("/")
        m = r["meta"]
        row = dict(profile=p, server=s, client=c, scenario=sc, rep=rep, loadavg_before=m.get("loadavg_before", ""),
                   host_cpu_busy=m.get("host_cpu_busy", ""))
        if sc == "anim":
            L = r.get("latency", {})
            I = r.get("interval", {})
            row.update(n=L.get("n"), p50=L.get("p50"), p95=L.get("p95"), p99=L.get("p99"), max=L.get("max"),
                       mean=L.get("mean"), drop_frac=r.get("dropped_frac"), interval_p50=I.get("p50"),
                       interval_p95=I.get("p95"), interval_stdev=I.get("stdev"), fps_seen=r.get("fps_seen"))
        else:
            T = r.get("total", {})
            row.update(n=T.get("n"), timeouts=r.get("timeouts"), p50=T.get("p50"), p95=T.get("p95"),
                       p99=T.get("p99"), max=T.get("max"), mean=T.get("mean"),
                       input_p50=r.get("input", {}).get("p50"), input_p95=r.get("input", {}).get("p95"),
                       display_p50=r.get("display", {}).get("p50"), display_p95=r.get("display", {}).get("p95"),
                       remote_p50=r.get("remote", {}).get("p50"), cursor_p50=r.get("cursor", {}).get("p50"))
        flat.append(row)

    def fmt(v):
        return "" if v is None else (f"{v:.3f}" if isinstance(v, float) else v)
    with open(os.path.join(resdir, "summary.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(hdr)
        for row in flat:
            w.writerow([fmt(row.get(h)) for h in hdr])
    # RemoteWM added latency: remotewm-* minus the native client on the same profile/server/scenario (rep 1 .. pooled)
    native = {"vnc": "vncviewer", "vnc4k": "vncviewer", "vnc-agent": "vncviewer", "xrdp": "xfreerdp"}
    pooled = defaultdict(lambda: defaultdict(list))
    for r in all_rows:
        v = r.get("latency_ms") if r["scenario"] == "anim" else r.get("total_ms")
        if v is not None:
            pooled[(r["profile"], r["server"], r["scenario"])][r["client"]].append(v)
    added = []
    for (p, s, sc), byc in sorted(pooled.items()):
        nat = byc.get(native.get(s, ""), [])
        loc = byc.get("local", [])
        for c, xs in byc.items():
            if not c.startswith("remotewm") or not nat:
                continue
            added.append(dict(profile=p, server=s, scenario=sc, client=c, native=native[s],
                              remotewm_p50=pct(xs, .5), native_p50=pct(nat, .5), added_p50=pct(xs, .5) - pct(nat, .5),
                              remotewm_p95=pct(xs, .95), native_p95=pct(nat, .95), added_p95=pct(xs, .95) - pct(nat, .95),
                              remotewm_p99=pct(xs, .99), native_p99=pct(nat, .99)))
    with open(os.path.join(resdir, "added.csv"), "w", newline="") as f:
        h = ["profile", "server", "scenario", "client", "native", "remotewm_p50", "native_p50", "added_p50", "remotewm_p95",
             "native_p95", "added_p95", "remotewm_p99", "native_p99"]
        w = csv.writer(f)
        w.writerow(h)
        for a in added:
            w.writerow([fmt(a[k]) for k in h])
    json.dump(added, open(os.path.join(resdir, "added.json"), "w"), indent=1)
    charts(resdir, pooled, all_rows)
    tables_md(resdir, flat, added)
    print(f"{len(cells)} cells -> {resdir}")


def charts(resdir, pooled, rows):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        print("matplotlib missing: no charts")
        return
    colours = {"local": "#7f7f7f", "vncviewer": "#2a78b5", "xfreerdp": "#6aaee0", "remotewm-tiles": "#d9622b",
               "remotewm-desktop": "#b8a12a"}
    profiles = sorted({k[0] for k in pooled}, key=lambda p: ["lan", "loopback", "wifi-good", "wifi-bad"].index(p)
                      if p in ["lan", "loopback", "wifi-good", "wifi-bad"] else 9)
    for prof in profiles:
        groups = [(s, sc) for (p, s, sc) in sorted(pooled) if p == prof]
        if not groups:
            continue
        fig, ax = plt.subplots(figsize=(max(6, 1.1 * len(groups) + 2), 4), dpi=90)
        xt, xl, x = [], [], 0
        for s, sc in groups:
            byc = pooled[(prof, s, sc)]
            cs = [c for c in ("local", "vncviewer", "xfreerdp", "remotewm-tiles", "remotewm-desktop") if c in byc]
            for i, c in enumerate(cs):
                xs = byc[c]
                ax.bar(x + i * 0.8 / len(cs), pct(xs, .5), 0.8 / len(cs), color=colours[c], label=c)
                ax.plot([x + i * 0.8 / len(cs)] * 2, [pct(xs, .5), pct(xs, .95)], color="black", lw=1)
            xt.append(x + 0.4 - 0.4 / max(1, len(cs)))
            xl.append(f"{s}\n{sc}")
            x += 1
        h, l = ax.get_legend_handles_labels()
        uniq = dict(zip(l, h))
        ax.legend(uniq.values(), uniq.keys(), fontsize=8, frameon=False)
        ax.set_xticks(xt)
        ax.set_xticklabels(xl, fontsize=7)
        ax.set_ylabel("input-to-photon ms (bar p50, line to p95)")
        ax.set_title(f"Latency by client, profile {prof}")
        ax.spines[["top", "right"]].set_visible(False)
        fig.tight_layout()
        fig.savefig(os.path.join(resdir, f"bars-{prof}.png"))
        plt.close(fig)
    # CDFs for the key scenario per profile
    for prof in profiles:
        sel = [(s, c, xs) for (p, s, sc), byc in pooled.items() if p == prof and sc == "key" for c, xs in byc.items()]
        if not sel:
            continue
        fig, ax = plt.subplots(figsize=(6.5, 3.6), dpi=90)
        for s, c, xs in sorted(sel):
            xs = sorted(xs)
            ax.plot(xs, [(i + 1) / len(xs) for i in range(len(xs))], label=f"{c} ({s})",
                    color=colours.get(c), ls="-" if s == "vnc" else "--")
        ax.set_xlabel("key echo input-to-photon, ms")
        ax.set_ylabel("fraction of samples")
        ax.set_title(f"Key echo CDF, profile {prof}")
        ax.legend(fontsize=7, frameon=False)
        ax.spines[["top", "right"]].set_visible(False)
        fig.tight_layout()
        fig.savefig(os.path.join(resdir, f"cdf-key-{prof}.png"))
        plt.close(fig)


def tables_md(resdir, flat, added):
    """Markdown tables for docs/performance/latency.md."""
    order = ["lan", "loopback", "wifi-good", "wifi-bad"]
    cl = ["local", "vncviewer", "xfreerdp", "remotewm-tiles", "remotewm-desktop"]
    def f(v, d=1):
        try:
            return f"{float(v):.{d}f}"
        except (TypeError, ValueError):
            return "-"
    out = []
    for prof in order + sorted({r["profile"] for r in flat} - set(order)):
        rows = [r for r in flat if r["profile"] == prof]
        if not rows:
            continue
        out.append(f"\n#### Profile `{prof}` (ms; input = t_recv - t0, display = t1 - t_paint)\n")
        out.append("| server | scenario | client | n | p50 | p95 | p99 | max | input p50 | display p50 | load |")
        out.append("|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|")
        rows.sort(key=lambda r: (r["server"], r["scenario"], cl.index(r["client"]) if r["client"] in cl else 9, r["rep"]))
        for r in rows:
            extra = ""
            if r["scenario"] == "anim":
                extra = f" (drop {f(r.get('drop_frac'), 3)}, interval p95 {f(r.get('interval_p95'))})"
            out.append(f"| {r['server']} | {r['scenario']}{extra} | {r['client']} | {r.get('n') or '-'} | {f(r.get('p50'))} | "
                       f"{f(r.get('p95'))} | {f(r.get('p99'))} | {f(r.get('max'))} | {f(r.get('input_p50'), 2)} | "
                       f"{f(r.get('display_p50'))} | {(r.get('loadavg_before') or '-').split(' ')[0]} |")
    out.append("\n#### RemoteWM added latency (RemoteWM minus native client, same server/profile/scenario; ms)\n")
    out.append("| profile | server | scenario | client | native | native p50 | RemoteWM p50 | **added p50** | native p95 | RemoteWM p95 | **added p95** |")
    out.append("|---|---|---|---|---|---:|---:|---:|---:|---:|---:|")
    added = sorted(added, key=lambda a: (order.index(a["profile"]) if a["profile"] in order else 9, a["server"], a["scenario"], a["client"]))
    for a in added:
        out.append(f"| {a['profile']} | {a['server']} | {a['scenario']} | {a['client']} | {a['native']} | {f(a['native_p50'])} | "
                   f"{f(a['remotewm_p50'])} | **{f(a['added_p50'])}** | {f(a['native_p95'])} | {f(a['remotewm_p95'])} | **{f(a['added_p95'])}** |")
    open(os.path.join(resdir, "tables.md"), "w").write("\n".join(out) + "\n")


if __name__ == "__main__":
    main()
