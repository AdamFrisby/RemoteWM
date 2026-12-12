# Performance and soak sanity (PERF-006 / PERF-007)

`remotewm_perf_tests` drives the real `remotewm-core` binary with eight `remotewm-mock-worker` sessions and a shell-like API
client. It is a **sanity harness for core** (session supervision, frame-notification relay, input routing,
recovery), not the qualified-hardware benchmark of §33: the workers paint a test pattern instead of decoding
RDP/VNC, and no renderer is attached. PERF-006 / PERF-007 proper still need real protocol workers, the shell
and an eight-hour run.

## Workload

One workspace with eight 1280x720 sessions, connected by `workspace.activate` (persistence policy), then:

| Sessions | Tier | Core frame target |
|---|---|---|
| 1 | focused | 60 fps |
| 3 | visible | 20 fps |
| 2 | thumbnail | 2 fps |
| 2 | hidden-persistent | suppressed |

The client subscribes with `frame_notifications` (as the shell does) and sends 125 Hz pointer moves plus a key
press/release pair every eighth tick to the focused session, each stamped with `monotonic_time_ns`.

| ctest | What | Knobs |
|---|---|---|
| `remotewm_perf_workload` | CPU / RSS of `remotewm-core` (`/proc`), frame notifications per second, input routing latency (core counter: client timestamp -> written to the worker socket) and end-to-end latency (mock worker: client timestamp -> received). Asserts no input lost, focused session not starved, hidden sessions at 0 fps, loose CPU / RSS / latency ceilings. | `REMOTEWM_PERF_SECONDS` (default 10) |
| `remotewm_perf_soak` | Same workload while one worker is `SIGKILL`ed every interval (round-robin). Asserts every kill is one recovered session, exactly one frame ring (a sealed memfd held by `remotewm-core`; a named `/dev/shm` object with `REMOTEWM_MOCK_WORKER_FLAGS=--legacy-rings`) and one worker process per session, no fd / thread growth in core, bounded RSS, and after shutdown no worker process and no ring left. | `REMOTEWM_SOAK_SECONDS` (default 120), `REMOTEWM_SOAK_KILL_INTERVAL_MS` (default 4000) |

    scripts/dev.sh ctest --test-dir /mnt/data/RemoteWM/build/<stream> -L performance -V
    scripts/dev.sh bash -c 'cd /mnt/data/RemoteWM/build/<stream>/bin && REMOTEWM_SOAK_SECONDS=28800 ./remotewm_perf_tests --gtest_filter=PerfSoak.*'

The `[perf]` / `[soak]` lines on stdout are the measurements; the assertions are deliberately loose so the
tests stay green on shared machines.

## Measured

Machine: AMD Ryzen AI Max+ 395 (32 threads), `remotewm-dev` container, GCC 15 RelWithDebInfo, 2026-12-05.

### `remotewm_perf_workload` (10 s)

| Metric | Value |
|---|---|
| `remotewm-core` CPU | 1.2 % of one core |
| `remotewm-core` RSS / peak | 32.6 MB / 32.6 MB |
| `remotewm-core` fds / threads | 36 / 6 |
| Frame notifications relayed to the client | 126.5 /s (focused session 62.5 fps) |
| Input events sent / forwarded / dropped | 1564 / 1564 / 0 (156 Hz) |
| Input routing latency (client -> worker socket) | avg 45 µs, max 193 µs |
| Input end-to-end latency (client -> worker) | avg 70 µs, worst 1 s average 76 µs |
| Mock workers, total (not a decoder) | 4.7 CPU-s, 239.7 MB RSS |

### `remotewm_perf_soak` (120 s, one kill every 4 s: each session dies every 32 s)

| Metric | Baseline (after warm-up) | End |
|---|---|---|
| `remotewm-core` RSS | 32.3 MB | 32.3 MB (peak 32.3 MB, flat in every 10 s sample) |
| `remotewm-core` fds | 36 | 36 |
| `remotewm-core` threads | 6 | 6 |
| frame rings of the eight sessions (memfd descriptors in core; named shm in legacy mode) | 8 | 8 (0 after shutdown) |
| worker processes | 8 | 8 (0 after shutdown; 37 workers lived in total) |

29 kills, 29 worker restarts, 29 recovered sessions; all eight sessions connected at every 10 s sample.

Crash-loop variants (a session is killed again before the 30 s "stable connection" interval, so its reconnect
backoff escalates up to 60 s as designed and fewer sessions are up at any moment):

| Run | Kills = recoveries | RSS baseline -> end | fds baseline -> end | Leaks |
|---|---|---|---|---|
| 120 s, kill every 2 s | 56 | 32.6 -> 32.6 MB | 37 -> 37 | none |
| 60 s, kill every 1 s | 51 | 32.7 -> 32.7 MB | 36 -> 36 | none |

## Not covered

Real RDP/VNC decode load, the renderer, audio, an eight-hour duration (set `REMOTEWM_SOAK_SECONDS=28800`), and
worker-side memory growth (workers are replaced by design in the soak).

## Observe a live Windows or Linux controller

Connect to the test machines and play the workload you want to measure. The following commands read
metrics from the local core. The first prints a JSON snapshot. The second samples for eight hours
by default, using Python 3 and the installed CLI.

    remotewm diagnostics metrics
    python tests/performance/session_soak.py --output session-samples.jsonl

Use `--cli PATH` for a specific build, `--hours 0.01` for a short check or `--interval 30` for
30-second samples. Use a new output path for each run. Samples contain run-local session numbers,
connection states, codecs and numeric metrics. The summary reports missed samples, observed reconnects
and peak worker RSS where supplied. Missing samples produce a nonzero exit status. Check that frames
and input advance during the workload. A connected but idle session may have unchanged counters.

For a controlled workload with continuous frame changes, run

    python tests/performance/session_soak.py --output active.jsonl --require-connected --require-progress --max-reconnects 0

The connection check flags disconnected states and missing initial sessions. The progress check requires
at least one increase in a published, decoded or relayed frame counter for every observed session over
the run. It can fail for a static desktop or a window-only transport without these counters. The reconnect
limit counts increases observed after each session's first sample. These checks don't generate activity.
Run the sampler tests locally with `python3 -B tests/performance/test_session_soak.py`.

Native stream intervals use timestamps from one clock at a time. Damage to capture includes waiting
for the frame deadline. Receive span measures first packet to complete frame. Input acknowledgement
and render latency are separate measurements. Measuring physical input to display latency still
requires a timed stimulus and observation of the resulting pixels.
