#!/usr/bin/env python3
"""Before/after comparison of two lab runs (docs/performance/latency.md, "Phase B results").

    compare.py <before dir> <after dir> <out prefix> [profile]

Writes <out prefix>.md (table: native, RemoteWM before, RemoteWM after, added before/after, p50 and p95) and
<out prefix>.png (bars of p50 with p95 whiskers per server/scenario).
"""
import json, os, sys


def load(d):
    return {(a["profile"], a["server"], a["scenario"], a["client"]): a for a in json.load(open(os.path.join(d, "results", "added.json")))}


def main():
    before, after, out = load(sys.argv[1]), load(sys.argv[2]), sys.argv[3]
    prof = sys.argv[4] if len(sys.argv) > 4 else "lan"
    keys = sorted(k for k in after if k[0] == prof and k in before)
    order = {"key": 0, "motion": 1, "burst": 2, "anim": 3, "full": 4}
    keys.sort(key=lambda k: ({"vnc": 0, "xrdp": 1, "vnc-agent": 2, "vnc4k": 3}.get(k[1], 9), order.get(k[2], 9)))
    lines = ["| server | scenario | RemoteWM client | native p50 / p95 | RemoteWM before p50 / p95 | RemoteWM after p50 / p95 | added before (p50) | **added after (p50 / p95)** |",
             "|---|---|---|---|---|---|---:|---:|"]
    for k in keys:
        b, a = before[k], after[k]
        lines.append(f"| {k[1]} | {k[2]} | {k[3]} | {a['native']} {a['native_p50']:.1f} / {a['native_p95']:.1f} | "
                     f"{b['remotewm_p50']:.1f} / {b['remotewm_p95']:.1f} | {a['remotewm_p50']:.1f} / {a['remotewm_p95']:.1f} | "
                     f"+{b['added_p50']:.1f} | **{a['added_p50']:+.1f} / {a['added_p95']:+.1f}** |")
    open(out + ".md", "w").write("\n".join(lines) + "\n")
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        return
    fig, ax = plt.subplots(figsize=(max(7, 0.9 * len(keys) + 2), 4), dpi=90)
    w = 0.27
    for i, k in enumerate(keys):
        b, a = before[k], after[k]
        for j, (v, p95, c, lab) in enumerate([(a["native_p50"], a["native_p95"], "#2a78b5", "native client"),
                                              (b["remotewm_p50"], b["remotewm_p95"], "#e8a07a", "RemoteWM before"),
                                              (a["remotewm_p50"], a["remotewm_p95"], "#d9622b", "RemoteWM after")]):
            x = i + (j - 1) * w
            ax.bar(x, v, w, color=c, label=lab if i == 0 else None)
            ax.plot([x, x], [v, p95], color="black", lw=1)
    ax.set_xticks(range(len(keys)))
    ax.set_xticklabels([f"{k[1]}\n{k[2]}" for k in keys], fontsize=7)
    ax.set_ylabel("input-to-photon ms (bar p50, line to p95)")
    ax.set_title(f"Phase B before/after, profile {prof}")
    ax.legend(fontsize=8, frameon=False)
    ax.spines[["top", "right"]].set_visible(False)
    top = max(max(before[k]["remotewm_p95"], after[k]["remotewm_p95"], after[k]["native_p95"]) for k in keys)
    ax.set_ylim(0, min(top * 1.05, 120))
    fig.tight_layout()
    fig.savefig(out + ".png")


if __name__ == "__main__":
    main()
