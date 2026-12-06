#!/usr/bin/env python3
"""Per-stage breakdown of remotewm-stream-worker timing logs (stream.timing_log JSONL), medians and p95 in ms.
   timing.py LOG [--min-bytes N] [--max-bytes N]"""
import json, sys, statistics as st

def pct(v, p):
    v = sorted(v)
    if not v: return float('nan')
    k = (len(v) - 1) * p / 100
    f = int(k); c = min(f + 1, len(v) - 1)
    return v[f] + (v[c] - v[f]) * (k - f)

def main():
    args = sys.argv[1:]
    path = args[0]
    lo = int(args[args.index('--min-bytes') + 1]) if '--min-bytes' in args else 0
    hi = int(args[args.index('--max-bytes') + 1]) if '--max-bytes' in args else 1 << 62
    rows = [json.loads(l) for l in open(path) if l.strip()]
    rows = [r for r in rows if lo <= r['bytes'] <= hi and r['capture']]
    stages = [
        ('damage->capture', 'damage', 'capture'),
        ('capture->encoded', 'capture', 'encoded'),
        ('encoded->first send', 'encoded', 'send_first'),
        ('first->last send', 'send_first', 'send_last'),
        ('last send->complete', 'send_last', 'complete'),
        ('complete->decode start', 'complete', 'decode_start'),
        ('decode', 'decode_start', 'decoded'),
        ('decoded->published', 'decoded', 'published'),
        ('TOTAL damage->published', 'damage', 'published'),
    ]
    print(f"{len(rows)} frames, bytes p50 {pct([r['bytes'] for r in rows],50):.0f}, convert p50 {pct([r['convert_ns']/1e6 for r in rows],50):.3f} ms")
    for name, a, b in stages:
        v = [(r[b] - r[a]) / 1e6 for r in rows if r[a] and r[b]]
        print(f"  {name:26s} p50 {pct(v,50):8.3f}  p95 {pct(v,95):8.3f}  ms")

if __name__ == '__main__':
    main()
