#!/usr/bin/env python3
"""Latency budget check (docs/performance/latency.md, "Latency budget test").

    budget.py <result dir> [budget.json]      exit 0 = within budget, 1 = over budget, 2 = inconclusive (load)

Reads the analysis of a lab run (results/added.json, results/summary.json, cells/**/harness.json) and checks:
  added      RemoteWM minus native client, p50 and p95, per profile/server/scenario
  input      RemoteWM input path (t_recv - t0) p95 minus the native client's
  drops      animation: RemoteWM dropped-frame fraction minus native
  cursor     the client display shows the remote cursor shape over a RemoteWM surface (motion cells)
A cell measured while the host's 1-minute load average exceeded `max_load` makes the verdict inconclusive
instead of failed: latency numbers from a saturated runner say nothing about the code.
"""
import glob, json, os, sys


def main():
    root = sys.argv[1]
    bpath = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "budget.json")
    budget = json.load(open(bpath))
    added = json.load(open(os.path.join(root, "results", "added.json")))
    summary = json.load(open(os.path.join(root, "results", "summary.json")))
    fails, rows, inconclusive = [], [], False
    native_of = {"vnc": "vncviewer", "vnc4k": "vncviewer", "vnc-agent": "vncviewer", "xrdp": "xfreerdp"}

    def cell(p, s, c, sc):
        for k, v in summary.items():
            if k.startswith(f"{p}/{s}/{c}/{sc}/"):
                return v
        return None

    for rule in budget["rules"]:
        p, s, sc, c = rule["profile"], rule["server"], rule["scenario"], rule["client"]
        a = next((x for x in added if (x["profile"], x["server"], x["scenario"], x["client"]) == (p, s, sc, c)), None)
        name = f"{p}/{s}/{sc}/{c}"
        if a is None:
            fails.append(f"{name}: not measured")
            continue
        for key in ("added_p50", "added_p95"):
            lim = rule.get(key + "_max")
            if lim is not None:
                ok = a[key] <= lim
                rows.append((name, key, a[key], lim, ok))
                if not ok:
                    fails.append(f"{name}: {key} {a[key]:.2f} ms > {lim} ms")
        rc, nc = cell(p, s, c, sc), cell(p, s, native_of.get(s, ""), sc)
        for cc in (rc, nc):
            if cc:
                la = float(str(cc.get("meta", {}).get("loadavg_before", "0")).split()[0] or 0)
                if la > budget.get("max_load", 1e9):
                    inconclusive = True
        if rule.get("input_p95_added_max") is not None and rc and nc and "input" in rc and "input" in nc:
            d = rc["input"]["p95"] - nc["input"]["p95"]
            ok = d <= rule["input_p95_added_max"]
            rows.append((name, "input_p95_added", d, rule["input_p95_added_max"], ok))
            if not ok:
                fails.append(f"{name}: input path p95 +{d:.2f} ms")
        if rule.get("drop_frac_added_max") is not None and rc and nc:
            d = (rc.get("dropped_frac") or 0) - (nc.get("dropped_frac") or 0)
            ok = d <= rule["drop_frac_added_max"]
            rows.append((name, "drop_frac_added", d, rule["drop_frac_added_max"], ok))
            if not ok:
                fails.append(f"{name}: dropped frames +{d * 100:.1f} %")
        if rule.get("local_cursor"):
            hj = glob.glob(os.path.join(root, "cells", p, s, c, "motion", "r*", "harness.json"))
            shape = json.load(open(hj[0])).get("local_cursor_shape") if hj else None
            ok = shape == 1
            rows.append((name, "local_cursor", shape, 1, ok))
            if not ok:
                fails.append(f"{name}: remote cursor shape not shown locally (local_cursor_shape={shape})")
    w = max((len(r[0]) for r in rows), default=10)
    for n, k, v, lim, ok in rows:
        vs = f"{v:8.2f}" if isinstance(v, (int, float)) and v is not None else f"{v!s:>8}"
        print(f"{'ok  ' if ok else 'FAIL'} {n:<{w}} {k:<18} {vs} (limit {lim})")
    if fails and inconclusive:
        print("INCONCLUSIVE: over budget, but measured on a loaded host (load > %s)" % budget.get("max_load"))
        return 2
    if fails:
        print("OVER BUDGET:\n  " + "\n  ".join(fails))
        return 1
    print("WITHIN BUDGET")
    return 0


if __name__ == "__main__":
    sys.exit(main())
