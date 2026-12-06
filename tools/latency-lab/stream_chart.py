#!/usr/bin/env python3
"""ADR 0013 integration chart: the RemoteWM native stream vs VNC vs RDP through the same shell, one profile.

    python3 stream_chart.py <result dir> <out.png> [profile=lan]

Reads <dir>/results/summary.csv (scripts/latency.sh analyze) and draws p50 bars with p95 whiskers per scenario for
remotewm-tiles over the native stream, remotewm-tiles over VNC and RDP, the native viewers, and the local desktop baseline.
"""
import csv
import os
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

resdir, out = sys.argv[1], sys.argv[2]
profile = sys.argv[3] if len(sys.argv) > 3 else "lan"
rows = list(csv.DictReader(open(os.path.join(resdir, "results", "summary.csv"))))

series = [  # (server, client, label, colour)
    ("stream", "remotewm-tiles", "RemoteWM stream (remotewm-shell)", "#1b9e77"),
    ("vnc", "remotewm-tiles", "VNC (remotewm-shell)", "#7570b3"),
    ("vnc", "vncviewer", "VNC (vncviewer)", "#b3b0d9"),
    ("xrdp", "remotewm-tiles", "RDP xrdp (remotewm-shell)", "#d95f02"),
    ("xrdp", "xfreerdp", "RDP xrdp (xfreerdp3)", "#f2b27d"),
    ("vnc", "local", "local desktop", "#999999"),
]
scenarios = [("key", "key echo"), ("burst", "typing burst"), ("motion", "pointer"), ("full", "full-screen change"),
             ("anim", "60 fps anim (per frame)")]


def pick(server, client, scenario):
    for r in rows:
        if r["profile"] == profile and r["server"] == server and r["client"] == client and r["scenario"] == scenario:
            try:
                return float(r["p50"]), float(r["p95"])
            except ValueError:
                return None
    return None


fig, ax = plt.subplots(figsize=(12, 5.2))
width = 0.8 / len(series)
for i, (srv, cli, label, colour) in enumerate(series):
    xs, p50s, errs = [], [], []
    for j, (sc, _) in enumerate(scenarios):
        v = pick(srv, cli, sc)
        if v is None:
            continue
        xs.append(j + (i - (len(series) - 1) / 2) * width)
        p50s.append(v[0])
        errs.append(max(0.0, v[1] - v[0]))
    if not xs:
        continue
    ax.bar(xs, p50s, width * 0.95, label=label, color=colour, yerr=[[0] * len(errs), errs], capsize=2,
           error_kw={"elinewidth": 0.8, "alpha": 0.7})
    for x, v, e in zip(xs, p50s, errs):
        ax.text(x, v + e + 0.6, f"{v:.1f}", ha="center", va="bottom", fontsize=6.5, rotation=90)
ax.set_xticks(range(len(scenarios)))
ax.set_xticklabels([s[1] for s in scenarios])
ax.set_ylabel("input → pixels on the client display, ms (bar p50, whisker p95)")
ax.set_title(f"Native stream vs VNC vs RDP through remotewm-shell, {profile} profile (1920x1080, latency lab)")
ax.legend(fontsize=8, ncol=3, loc="upper left")
ax.grid(axis="y", alpha=0.3)
fig.tight_layout()
fig.savefig(out, dpi=130)
print(out)
