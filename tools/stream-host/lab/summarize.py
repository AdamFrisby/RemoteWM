#!/usr/bin/env python3
"""results.jsonl (remotewm-stream-bench) -> markdown tables. summarize.py FILE... [--profile P]"""
import json, sys, collections

def f(x, d=1):
    return '–' if x is None else f"{x:.{d}f}"

def main():
    argv = sys.argv[1:]
    files = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] != '--profile')]
    prof_filter = sys.argv[sys.argv.index('--profile') + 1] if '--profile' in sys.argv else None
    cells = collections.OrderedDict()
    for fn in files:
        for line in open(fn):
            if not line.strip(): continue
            d = json.loads(line)
            name, prof, geom, load = (d['label'].split('|') + ['', '', ''])[:4]
            if prof_filter and prof != prof_filter: continue
            # Repeated cells: keep the run recorded at the lowest host load (the machine is shared; see the ADR).
            cur = cells.setdefault((prof, geom, name), {}).get(d['scenario'])
            lv = float(load.replace('load=', '') or 99)
            if cur is None or lv < float(cur['load'].replace('load=', '') or 99):
                cells[(prof, geom, name)][d['scenario']] = d | {'load': load}
    sc = [('key_echo', 'key echo'), ('pointer', 'pointer'), ('fullscreen', 'full screen'), ('typing_burst', 'typing'), ('anim60', '60 fps anim')]
    cur = None
    for (prof, geom, name), r in cells.items():
        if (prof, geom) != cur:
            cur = (prof, geom)
            print(f"\n**{prof}, {geom}** — latency ms p50 / p95 (timeouts); anim: per-frame paint→seen, delivered fps; Mbit/s during anim; CPU % (worker / sender side) during anim\n")
            print('| config | ' + ' | '.join(s[1] for s in sc) + ' | fps | Mbit/s | CPU w/s | load |')
            print('|---|' + '---|' * (len(sc) + 4))
        cols = []
        for k, _ in sc:
            x = r.get(k)
            if not x: cols.append('–'); continue
            l = x['latency_ms']
            t = f" ({x['timeouts']})" if x['timeouts'] else ''
            cols.append(f"{f(l['p50'])} / {f(l['p95'])}{t}")
        a = r.get('anim60', {})
        cpu = a.get('cpu_pct', {})
        sender = sum(v for k, v in cpu.items() if k != 'worker')
        print(f"| {name} | " + ' | '.join(cols) + f" | {f(a.get('delivered_fps'),0)} | {f(a.get('rx_mbps'),0)} | {f(cpu.get('worker'),0)} / {f(sender,0)} | {r[next(iter(r))]['load'].replace('load=','')} |")

if __name__ == '__main__':
    main()
