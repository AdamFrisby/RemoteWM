# Input-to-photon latency: method, baseline and Phase B plan

Status: Phase A (measurement only, no product code changed). Owner: latency stream.
Requirement (user, 2026-12-06): *"We need this to feel as responsive as a local desktop if possible. We need to
contribute effectively no additional latency. LAN is the primary target."*

Reproduce everything with `scripts/latency.sh` (full matrix, about 2 h) or `scripts/latency.sh quick`. Results
are written to `/mnt/data/RemoteWM/latency/<date>/` (`results/summary.csv|json`, `added.csv|json`,
`samples.csv`, PNG charts). The lab is in `tools/latency-lab/`.

<!-- RESULTS -->

## Method

### What is measured

*Input-to-photon* on the client machine: the time from an input event entering the client's X server to the
client having drawn the remote application's reaction into its window.

```
 client X server (Xvfb :50)                 lab container network namespace, lo + netem
 ┌──────────────────────────────┐          ┌──────────────────────────────────────────┐
 │ harness: XTEST inject  (t0)  │          │ Xvnc :51 / xrdp+Xorg :10 (+ seamless      │
 │   client under test ─────────┼── TCP ──►│ agent) ── rws-latency-probe: on the event │
 │   (local | vncviewer |       │          │   t_recv, repaint marker, XSync, t_paint  │
 │    xfreerdp3 | rws-shell+    │◄─ TCP ───┤                                           │
 │    rws-core+worker)          │          └──────────────────────────────────────────┘
 │ harness: XDamage + SHM read  │
 │   of the marker -> t1        │
 └──────────────────────────────┘
```

* **Probe** (`tools/latency-lab/probe.c`): an X11 window on the remote display. On each input event it
  increments a sequence number and paints it as a 6x4 grid of 20 px black/white cells: 12 data bits plus their 12
  complements, so a torn, half-updated or codec-smeared marker is rejected instead of misread (no mismatches were
  observed in any run). It logs `t_recv` (event dequeued) and `t_paint` (after `XSync`, i.e. the X server has
  executed the drawing and the remoting server can see it) on CLOCK_MONOTONIC. The window is outlined in magenta
  so the harness can find it inside any client window, whatever the scaling and letterboxing. Its pointer is a
  solid green 24x24 square so a remote-drawn cursor can be recognised in the client's pixels. Modes: `key` (only
  the changed marker cells are repainted: small damage, "key echo"), `motion` (crosshair at the pointer plus
  marker: remote-drawn pointer feedback), `full` (the whole window is repainted with a shifted, codec-unfriendly
  8x8-block texture: large damage), `anim` (free-running 60 fps moving square plus marker).
* **Harness** (`tools/latency-lab/harness.c`): runs on the client's X display. Calibrates (finds the magenta
  frame, maps remote to client coordinates, reads the marker), puts the pointer over the remote screen and
  focuses (clicks, for RWS's click-to-focus), then per sample waits a random 25-60 ms (decorrelates from any
  frame clock), reads the current marker value, injects one event with XTEST (`t0` taken just before), and reads
  the marker with MIT-SHM `XShmGetImage` on every XDamage notification of the root window and at least every
  1 ms, until the expected value appears. `t1` is the moment that read returned (an upper bound by the read time,
  about 20-70 us). `burst` injects 20 key presses 30 ms apart and records when each value appears; `anim`
  passively records every new marker value.
* **Clients**, each in the same 2560x1440 client Xvfb (4480x2520 for the 4K server), no window manager:
  `local` (the probe itself on the client display: the "local desktop" baseline), `vncviewer` (TigerVNC 1.15
  `xtigervncviewer`, defaults except `PointerEventInterval=0`, see below), `xfreerdp` (FreeRDP 3.33 `xfreerdp3
  +gfx`, defaults), `rws-tiles` (rws-core + rws-shell `--mode tiles`, xcb platform, one endpoint in slot 1),
  `rws-desktop` (rws-shell `--mode desktop`, the probe as an 800x600 window streamed by the seamless agent).
  RWS runs from a clean `git archive` of the measured commit (recorded in `commits.txt`), RelWithDebInfo, with
  an isolated state and runtime directory per run.
* **Servers**: TigerVNC `Xvnc` 1920x1080 (and 3840x2160 for `vnc4k`), security None (no TLS cost on either
  side), openbox; `xrdp` 0.10.1 + `xorgxrdp` 0.10.2 (Xorg backend, TLS), session 1920x1080; `vnc-agent` = the
  1080p Xvnc plus `rws-seamless-agent --listen-tcp` (direct loopback TCP, no Python forwarder). xrdp and FreeRDP
  are built without H.264 in this distribution (`WITH_GFX_H264=OFF`), and RWS disables AVC by default, so both
  RDP clients negotiate the same GFX codecs.
* **Network**: everything runs in one container (`rws-latency-lab`, its own network namespace, `NET_ADMIN` on
  that container only); client-to-server traffic is TCP over its `lo`, where netem applies the profile (each
  packet crosses `lo` once, so the configured delay is one-way and RTT = 2x). X11, core and worker IPC are Unix
  sockets and are not delayed. For the non-loopback profiles `lo` gets MTU 1500 so loss and rate apply per
  Ethernet-sized packet.

| Profile | netem on lo (one-way) | RTT |
|---|---|---|
| `loopback` | none, MTU 65536 | ~0.02 ms |
| `lan` (primary) | delay 0.2 ms ± 0.05 ms normal, rate 1 Gbit/s | ~0.4 ms |
| `wifi-good` | delay 1.5 ms ± 1 ms normal, loss 0.1 %, rate 300 Mbit/s | ~3 ms |
| `wifi-bad` | delay 5 ms ± 4 ms normal, loss 1 %, rate 50 Mbit/s | ~10 ms |

(`rate` is added to the requested delay/jitter/loss so netem keeps packets in order and to model the link
capacity; the Wi-Fi rates are assumptions.)

Per sample the probe log gives a split: **input path** = `t_recv - t0` (client input handling, client→server
send, network, server input injection, probe wake-up), **remote app** = `t_paint - t_recv`, **display path** =
`t1 - t_paint` (server notices damage, encodes, network, client receives, decodes, presents).

### Clock validation

All timestamps are CLOCK_MONOTONIC. Docker containers share the host kernel's clock unless a time namespace is
used. Verified twice per run (`scripts/latency.sh clock`, `clock.json`):

* `/proc/self/timens_offsets` inside the container: `monotonic 0 0`, `boottime 0 0` (no time-namespace offset).
* `rws-latency-clockcheck`: a host process sends a byte at `t1` over a Unix socket bind-mounted into the
  container, the container answers with its CLOCK_MONOTONIC `tc`, the host reads at `t2`. 5000 exchanges:
  **0 bracket violations** (`t1 <= tc <= t2` every time), median `tc - (t1+t2)/2` = -0.8 us, median round trip
  5.2 us. The clocks are the same clock; host and container stamps subtract directly.
* Additionally, the X server timestamps the probe logs (Xvfb/Xvnc `GetTimeInMillis`) equal CLOCK_MONOTONIC in ms.

In the matrix every process runs inside the one lab container, so the cross-namespace question only matters for
running the harness on the host against a containerised server, which the check shows is valid too.

### Caveats

* **Machine load.** The host (32 threads) was shared with other agents' builds and running VMs; load averages
  during the runs were 9-20. Each cell records the 1-minute load average and the host CPU busy fraction over the
  cell (`summary.csv`: `loadavg_before`, `host_cpu_busy`). Some RWS cells showed tails (p99/max) that did not
  reproduce; they are flagged where relevant. p50 values were stable within about ±1 ms across repeats.
* **No GPU, no compositor.** The client display is Xvfb: Qt renders with Mesa llvmpipe (software GL), there is no
  vblank and no compositor. A real desktop adds the compositor's own frame of latency to every client equally
  (local apps included) and makes vsync waits real; see the analysis of the RWS render loop below. Numbers here
  are therefore a lower bound for "client drawing", and the RWS-minus-native difference is the meaningful one.
* **Software cursors.** Xvfb draws the cursor in software and `GetImage` hides it, so a locally drawn cursor is
  invisible to the harness by construction. The harness records instead which cursor the client display shows
  over the remote screen (XFixes) and whether the remote cursor appears in the client's pixels.
* **Not measured**: Windows/macOS endpoints, real Wi-Fi, H.264/AVC (not available in this FreeRDP build),
  multi-session load (several visible tiles), HiDPI scaling, Wayland clients, audio/video sync.

## Proposed internal instrumentation (Phase B, so regressions are caught in CI)

The black-box lab answers "how much"; Phase B needs "where" in every build without strace. Proposal, all
timestamps CLOCK_MONOTONIC ns (one clock across processes on one host, see the clock validation):

1. **Per-frame trace through the ring.** Extend the ring slot header (`libs/frame`) with a fixed array of stage
   stamps written by whoever owns the stage, no extra IPC: `t_net_first_byte` (worker: first byte of the
   update read from the socket), `t_net_last_byte`, `t_decoded` (last rect decoded), `t_published` (slot
   published), plus the server-side frame id when the protocol has one (RDP GFX `frameId`, VNC Fence id). The
   shell stamps `t_acquired` (pullFrame), `t_uploaded` (texture upload done on the render thread),
   `t_swap` (after `QQuickWindow::afterRendering`/`frameSwapped`) and, on Wayland, `t_presented` from
   `wp_presentation_feedback.presented` (the real photon time, with the refresh interval and `VSYNC/HW_CLOCK`
   flags). The core-relayed `FrameReady` already carries the sequence; add `t_published` to it so the relay
   hop is measurable.
2. **Input timestamps end to end.** `InputEvent` already carries `monotonic_time_ns` set in the shell
   (`core_backend.cpp` `sendPointer`/`sendKey`). Add `t_core_routed` (core) and `t_worker_sent` (worker, just after
   the `send()`/`freerdp_input_send_*`), and keep the Qt event's own timestamp (`QInputEvent::timestamp()`, the
   X/Wayland server time) as `t_os`. The worker echoes the last input sequence it sent in the next frame's slot
   header, so the shell can pair "input N sent" with "first frame published after input N" - an in-product
   input-to-present estimate without a probe (it overestimates when the remote app is slow, which is fine for
   a regression signal).
3. **Histograms, not logs.** Each process keeps HDR-style histograms per hop (input routing, relay, decode,
   upload, swap, presentation) per session and exposes them through the existing metrics/diagnostics surface
   (`rws diagnostics`, §34.1); nothing per event is logged (hot-path logging is a latency source itself).
4. **Probe mode for endpoints.** Ship `rws-latency-probe` with the test endpoints so the lab and the end-to-end
   tests can measure input-to-photon against any endpoint image, and a `--latency-overlay` in the shell showing
   the live p50/p95 of each hop for manual testing on real hardware.

### Latency budget test (CI)

Run `scripts/latency.sh` restricted to the `loopback` and `lan` profiles, the `vnc` and `xrdp` servers and the
`key`, `motion` and `anim` scenarios (about 15 minutes, 300 samples per cell) on a dedicated runner that is
otherwise idle (load average < 2, recorded; fail the job as "inconclusive", not "failed", when the load
recorded in `meta.json` is higher). Thresholds, on RWS minus the native client of the same server and
profile, pooled over 3 repetitions:

| Metric | Threshold | Why this number |
|---|---|---|
| key echo added p50, loopback/LAN | ≤ 1 ms | the IPC hops cost ~0.3 ms (measured input-path delta) and the relay ~0.2 ms; anything above 1 ms means a queue or timer crept in |
| key echo added p95, loopback/LAN | ≤ 2 ms (excluding vsync quantisation: measured with the swap interval forced to 0 on Xvfb) | p95 absorbs scheduler noise on a busy runner (measured spread of native p95-p50 is ~0.5-1 ms); 2 ms is an eighth of a 60 Hz frame |
| pointer motion added p50 / p95 | ≤ 1 ms / ≤ 2 ms | same hops as keys |
| anim (60 fps) added p50 | ≤ 2 ms; dropped frames ≤ native + 0.5 %; inter-frame interval p95 ≤ native + 2 ms | a dropped frame is +16.7 ms of judder; the bound allows run-to-run noise only |
| input path (t_recv - t0) added p95 | ≤ 0.5 ms | three processes and two Unix sockets idle cost ~0.1-0.3 ms |
| local cursor | the client display's cursor over a remote surface has the remote's shape and moves locally | the only way pointer latency is zero |

On real hardware with a compositor, the release qualification adds a vsync-aware budget: RWS-added
input-to-present ≤ 1 refresh interval at p95 versus the native client, measured with Wayland presentation
feedback (instrumentation 1) rather than the harness.
