"""Sample a running RemoteWM controller without launching apps or generating input."""

import argparse
import json
import math
from pathlib import Path
import subprocess
import time


def read_metrics(cli):
    result = subprocess.run(
        [cli, "diagnostics", "metrics"],
        capture_output=True, timeout=20, check=True,
    )
    rows = json.loads(result.stdout)
    if not isinstance(rows, list) or any(not isinstance(row, dict) for row in rows):
        raise ValueError("Expected an array of session metrics")
    return rows


def sample(cli, seconds, interval, output, *, require_connected=False, require_progress=False, max_reconnects=None):
    start = time.monotonic()
    end = start + seconds
    reconnects = {}
    peaks = {}
    aliases = {}
    baseline = None
    disconnected = 0
    last_frames = {}
    advanced = set()
    missed = 0
    count = 0
    with output.open("x", encoding="utf-8") as stream:
        while True:
            elapsed = time.monotonic() - start
            sample = {"elapsed_seconds": round(elapsed, 3), "sessions": []}
            try:
                rows = read_metrics(cli)
                if not rows:
                    missed += 1
                present = {row["session_id"] for row in rows}
                if baseline is None and present:
                    baseline = present
                if (baseline and not baseline.issubset(present)) or any(
                    row["state"].lower().replace("-", "_") not in {"connected_focused", "connected_background", "output_suppressed"}
                    for row in rows
                ):
                    disconnected += 1
                for row in rows:
                    # Keep only the metrics needed for comparing runs. Replace stable IDs with run-local numbers.
                    sid = row["session_id"]
                    index = aliases.setdefault(sid, len(aliases) + 1)
                    stats = {key: value for key, value in row.items() if isinstance(value, (float, int))}
                    stats.update(session=index, state=row["state"], codec=row.get("video_codec", ""))
                    sample["sessions"].append(stats)
                    peaks[index] = max(peaks.get(index, 0), stats.get("worker_rss_bytes", 0))
                    frames = tuple(stats.get(key, 0) for key in ("frames_relayed", "frames_published", "frames_decoded"))
                    if index in last_frames and any(a > b for a, b in zip(frames, last_frames[index])):
                        advanced.add(index)
                    last_frames[index] = frames
                    changes = stats["reconnect_count"]
                    previous, total = reconnects.get(index, (changes, 0))
                    reconnects[index] = (changes, total + max(0, changes - previous))
            except (subprocess.SubprocessError, ValueError, KeyError, OSError, TypeError, AttributeError) as error:
                sample["error"] = type(error).__name__
                missed += 1
            print(json.dumps(sample, separators=(",", ":")), file=stream, flush=True)
            count += 1
            now = time.monotonic()
            if now >= end:
                break
            time.sleep(min(interval, end - now))
    totals = {index: pair[1] for index, pair in reconnects.items()}
    stalled = sorted(set(aliases.values()) - advanced)
    print(json.dumps({"samples": count, "missing_samples": missed, "peak_worker_rss_bytes": peaks,
                      "reconnects": totals, "disconnected_samples": disconnected, "no_frame_progress": stalled}))
    return int(bool(missed or not aliases or (require_connected and disconnected) or
                    (require_progress and stalled) or
                    (max_reconnects is not None and sum(totals.values()) > max_reconnects)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", default="remotewm")
    parser.add_argument("--hours", type=float, default=8)
    parser.add_argument("--interval", type=float, default=10)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--require-connected", action="store_true", help="Fail if an initial session disappears or a session is offline")
    parser.add_argument("--require-progress", action="store_true", help="Require advancing frame counters in every session")
    parser.add_argument("--max-reconnects", type=int, help="Total allowed reconnects across all sessions")
    args = parser.parse_args()
    if args.max_reconnects is not None and args.max_reconnects < 0:
        parser.error("Use a non-negative reconnect limit.")
    if not (0 < args.hours <= 168 and math.isfinite(args.interval) and args.interval >= 1):
        parser.error("Use a duration up to 168 hours and a sampling interval of at least one second.")
    return sample(args.cli, args.hours * 3600, args.interval, args.output, require_connected=args.require_connected,
                  require_progress=args.require_progress, max_reconnects=args.max_reconnects)


if __name__ == "__main__":
    raise SystemExit(main())
