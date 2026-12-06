# Input-to-photon latency: method, baseline and Phase B plan

Status: Phase A (measurement) and Phase B (first optimisation pass) done. Owner: latency stream.
Requirement (user, 2026-12-06): *"We need this to feel as responsive as a local desktop if possible. We need to
contribute effectively no additional latency. LAN is the primary target."*

Reproduce everything with `scripts/latency.sh` (full matrix, about 2 h) or `scripts/latency.sh quick`. Results
are written to `/mnt/data/RemoteWM/latency/<date>/` (`results/summary.csv|json`, `added.csv|json`,
`samples.csv`, PNG charts). The lab is in `tools/latency-lab/`.

## Native stream (ADR 0013) through remotewm-shell vs VNC and RDP, LAN (2026-12-06)

Run `2026-12-06_stream-integration-lan` (`/mnt/data/RemoteWM/latency/`), commit 28d5568 + the stream-int build
(`REMOTEWM_LATENCY_BASE=remotewm-stream REMOTEWM_LATENCY_BIN=/mnt/data/RemoteWM/build/stream-int/bin PROFILES=lan
SERVERS="vnc xrdp stream" CLIENTS="local vncviewer xfreerdp remotewm-tiles" SAMPLES=300 scripts/latency.sh run`).
`stream` is the **same Xvnc desktop** as `vnc`, plus `remotewm-companion` with the native stream; remotewm-core enrolled it
with scope `stream`, so the VNC endpoint's tile is shown through `remotewm-stream-worker` (lossless zstd tiles, bespoke
UDP keyed from the companion's TLS exporter; VNC is the fallback and was not used). Every RemoteWM number includes the
shell's own receive/upload/present; the native viewers draw themselves. Host load 9–19 during the run (shared).

![Native stream vs VNC vs RDP, LAN](latency-stream-lan.png)

| scenario (p50 / p95 ms) | **stream, remotewm-shell** | VNC, remotewm-shell | VNC, vncviewer | RDP xrdp, remotewm-shell | RDP xrdp, xfreerdp3 | local desktop |
|---|---|---|---|---|---|---|
| key echo | **6.6 / 7.7** | 14.6 / 15.5 | 9.1 / 9.4 | 12.1 / 41.6 | 7.4 / 37.7 | 0.13 / 0.21 |
| typing burst | **6.3 / 7.0** | 15.1 / 16.1 | 9.8 / 10.0 | 24.4 / 43.4 | 18.3 / 38.9 | 0.09 / 0.17 |
| pointer (remote-drawn) | **6.8 / 7.7** | 14.8 / 15.7 | 9.9 / 10.3 | 11.9 / 20.7 | 6.1 / 20.9 | 0.17 / 0.30 |
| full-screen change | **19.2 / 27.2** | 45.1 / 53.6 | 37.4 / 40.4 | 76.0 / 83.2 | 70.5 / 88.5 | 1.7 / 2.0 |
| 60 fps animation, per frame (dropped) | **5.7 / 6.5 (0 %)** | 10.3 / 14.2 (0 %) | 5.7 / 9.4 (0 %) | 14.7 / 22.7 (55 %) | 9.5 / 17.3 (54 %) | — |

Reading: through the same shell, the stream answers a keystroke in **6.6 ms vs 14.6 ms over VNC and 12.1 ms
(p95 41.6) over RDP**, and beats the native `vncviewer` (9.1 ms) and, at p95, `xfreerdp3`; full-screen changes
take 19 ms instead of 45 (VNC) / 76 (RDP), and the 60 fps animation is delivered complete at the native viewer's
per-frame latency. Of the 6.6 ms, the input leg is 0.7 ms (harness → core → worker → UDP → XTest) and the display
leg 5.8 ms; the prototype's damage → ring for such an update was ~0.6 ms (ADR 0013), so ~5 ms is the shell's
upload + present under Xvfb (the same ~5 ms that VNC through remotewm-shell pays over vncviewer, Phase B table below).
The shell's present path is now the dominant term for every protocol.

## Phase B results (2026-12-06)

Same lab, same LAN profile, 500 samples per cell; "before" = run `2026-12-06_1208` (commit 80e3733), "after" =
run `phaseb-after-lan` (working tree with the Phase B changes, build `/mnt/data/RemoteWM/build/latency-b`).
Added = RemoteWM minus the native client of the same server; negative = RemoteWM faster than the native client.

![Phase B before/after, LAN](latency-phaseb-lan.png)

| server | scenario | RemoteWM client | native p50 / p95 | RemoteWM before p50 / p95 | RemoteWM after p50 / p95 | added before (p50) | **added after (p50 / p95)** |
|---|---|---|---|---|---|---:|---:|
| vnc | key | remotewm-tiles | vncviewer 9.0 / 9.3 | 20.0 / 21.6 | 14.6 / 16.2 | +11.0 | **+5.6 / +6.9** |
| vnc | motion | remotewm-tiles | vncviewer 9.9 / 10.3 | 19.5 / 21.1 | 14.7 / 15.5 | +9.7 | **+4.8 / +5.2** |
| vnc | burst | remotewm-tiles | vncviewer 9.7 / 10.0 | 20.1 / 21.4 | 15.0 / 15.8 | +10.4 | **+5.3 / +5.8** |
| vnc | anim | remotewm-tiles | vncviewer 5.7 / 9.1 | 18.7 / 26.9 | 9.9 / 13.9 | +12.7 | **+4.3 / +4.8** |
| vnc | full | remotewm-tiles | vncviewer 37.5 / 40.3 | 48.9 / 54.7 | 44.3 / 51.3 | +11.7 | **+6.8 / +11.1** |
| xrdp | key | remotewm-tiles | xfreerdp 5.9 / 34.8 | 16.8 / 46.6 | 11.9 / 41.9 | +10.4 | **+6.0 / +7.1** |
| xrdp | motion | remotewm-tiles | xfreerdp 6.1 / 20.2 | 23.1 / 39.1 | 11.9 / 21.4 | +17.1 | **+5.8 / +1.1** |
| xrdp | burst | remotewm-tiles | xfreerdp 19.1 / 37.2 | 29.3 / 48.2 | 25.4 / 43.9 | +10.2 | **+6.2 / +6.7** |
| xrdp | anim | remotewm-tiles | xfreerdp 9.2 / 17.3 | 19.6 / 26.9 | 14.4 / 23.0 | +10.3 | **+5.2 / +5.7** |
| xrdp | full | remotewm-tiles | xfreerdp 70.4 / 78.1 | 107.9 / 191.7 | 76.0 / 82.9 | +29.7 | **+5.6 / +4.8** |
| vnc-agent | key | remotewm-desktop | vncviewer 9.0 / 9.3 | 52.5 / 56.6 | 5.8 / 6.5 | +43.5 | **-3.3 / -2.8** |
| vnc-agent | motion | remotewm-desktop | vncviewer 9.3 / 9.6 | 11.0 / 12.2 | 6.1 / 7.0 | +1.7 | **-3.2 / -2.6** |
| vnc-agent | burst | remotewm-desktop | vncviewer 9.7 / 10.0 | 18.3 / 41.1 | 5.5 / 6.4 | +8.4 | **-4.2 / -3.6** |
| vnc-agent | anim | remotewm-desktop | vncviewer 5.5 / 8.7 | 10.4 / 11.7 | 5.2 / 6.0 | +4.9 | **-0.3 / -2.7** |
| vnc-agent | full | remotewm-desktop | vncviewer 16.2 / 17.4 | 20.2 / 25.3 | 14.6 / 17.2 | +4.2 | **-1.6 / -0.2** |
| vnc4k | key | remotewm-tiles | vncviewer 9.1 / 9.3 | 29.8 / 37.2 | 23.0 / 24.5 | +20.8 | **+14.0 / +15.2** |
| vnc4k | full | remotewm-tiles | vncviewer 121.0 / 124.6 | 146.7 / 241.8 | 140.0 / 161.7 | +25.8 | **+19.0 / +37.1** |

Headline (LAN, p50): **VNC key echo +11.0 → +5.6 ms, RDP key echo +10.4 → +6.0 ms, VNC animation +12.7 → +4.3 ms
with 0 % dropped frames (was 4.1 %), RDP full-screen +29.7 → +5.6 ms, 4K key echo +20.8 → +14.0 ms; desktop mode
key echo +43.5 → -3.3 ms** (5.8 ms end to end, faster than vncviewer on the same server because the agent pushes
damage at once while Xvnc defers each update by 8.3 ms). **The pointer now shows the remote cursor shape drawn
locally in tiles and desktop mode for VNC, RDP and the seamless agent** (zero pointer latency, like the native
clients; before: no cursor at all in tiles mode, a local arrow in desktop mode):

![Cursor over the remote surface: native vncviewer, RemoteWM before and after](latency-cursor.png)

(Each pair: the remote root window's arrow, then the probe window's solid green pointer, captured from the
client display with the pointer composited in by `tools/latency-lab/cursorshot.c`; after Phase B both are the
remote's shapes, scaled with the tile.)

What changed, and the measured effect of each step (LAN, VNC tiles key echo p50 unless noted):

| # | Change | Where | Effect |
|---|---|---|---|
| 1 | Local cursor: `RemoteSurface.localCursor` + `cursorTarget` set the remote shape (scaled with the image) as the pointer of the tile's / window's mouse area; hidden → blank, default → arrow, unknown (server-drawn) → blank; overlay only when not local. The agent's session-wide cursor is applied to every window surface of the session (and remembered for windows mapped later) | `libs/render/src/remote_surface_item.cpp` (`applyLocalCursor`), `libs/render/src/shm_frame_source.cpp` (`setCursorHidden`, `setCursorDefault`), `apps/shell/src/core_backend.cpp` (`kCursorChanged`), `Tile.qml`, `desktop/WindowFrame.qml`, `SeamlessWindow.qml` | pointer latency = local (0 ms); verified by screenshots and the harness's cursor check for vncviewer, xfreerdp, RemoteWM tiles (VNC, RDP) and desktop mode |
| 2 | `TCP_NODELAY` on both ends of the agent link | `libs/seamless/src/agent_client.cpp` (`connectOnce`), `tools/seamless-agent/main.cpp` (accept) | desktop key echo 52.5 → 5.7 ms |
| 3 | No Qt update throttle (`QT_QPA_UPDATE_IDLE_TIME=0` unless set), `FrameReady` on the GUI thread pulls the frame immediately (no queued hop) | `apps/shell/src/main.cpp`, `libs/render/src/frame_source_registry.cpp` | with 4: 20.0 → 16.1 ms |
| 4 | Persistent QRhi texture with dirty-rect uploads (BGRA8, RGBA8 fallback), no per-frame `createTextureFromImage`; software backend keeps the old path | `libs/render/src/remote_surface_item.cpp` (`DirtyUploadTexture`), `libs/render/CMakeLists.txt` | 4K key 29.8 → 23.0 ms; RDP full-screen 107.9 → 76.0 ms |
| 5 | Opt-in `REMOTEWM_PRESENT=low-latency` (swap interval 0). Not default: Xvfb has no vsync, so it cannot be measured here; must be qualified on real displays | `apps/shell/src/main.cpp` | not measurable in the lab |
| 6 | RDP worker hand-offs: investigated. The eventfd round trips are FreeRDP's codec thread pool; disabling it (`FreeRDP_ThreadingFlags`) did not change key echo (12.0 vs 12.3 ms) and made RDP full-screen updates 1.7x slower (130 vs 77 ms), so it was **not** changed. The RDP worker now needs ~1 ms from the last TLS byte to `FrameReady` | `workers/rdp/engine/src/settings_apply.cpp` (unchanged) | none (kept FreeRDP default) |
| 7 | VNC ContinuousUpdates + Fence for the focused tier at full rate: the server pushes updates, no request round trip per frame; other tiers go back to request pacing (frame caps); fences answered in order | `workers/vnc/engine/src/session.cpp` (`updateContinuous`, `sendEnableContinuous`, messages 150/248), synthetic server support | animation 14.2 → 11.3 ms, drops 3.8 % → 0 %; key 16.1 → 14.0 ms |
| 8 | VNC input never waits for the rest of a large update: the engine stops reading/decoding when a command is posted | `workers/vnc/engine/src/client.cpp` | protects keys typed during big updates; no change at idle |
| 11 | No idle repaint: the 50 ms safety poll no longer calls `update()` unless the overlay cursor changed | `libs/render/src/remote_surface_item.cpp` (`pullFrame`) | CPU at idle (was a full-window redraw 20 times a second per visible surface) |
| I | Instrumentation: per-frame `relay` (worker publish → shell pull), `render` (pull → frame swapped) and `total` histograms from the ring slot's publish timestamp; `REMOTEWM_LATENCY_STATS=1` logs a summary every 10 s | `libs/render/src/frame_latency.cpp`, `RemoteSurfaceItem::itemChange` (frameSwapped) | LAN VNC: relay 0.7 ms, render 4.7 ms, total 5.3 ms p50 |
| B | CI latency budget: `scripts/latency.sh budget` runs loopback+LAN × VNC/xrdp/agent × key/motion/anim and checks `tools/latency-lab/budget.json` (added p50/p95, input-path p95, dropped frames, local cursor); exit 1 over budget, 2 inconclusive when the host was loaded | `tools/latency-lab/budget.py`, `budget.json` | the after-run is within every limit |

First run on committed HEAD (`/mnt/data/RemoteWM/latency/budget-2026-12-06_1518`, clean archive build): **WITHIN BUDGET** on loopback and LAN for every rule; loopback/LAN added p50: VNC key/motion/anim about +4-5 ms, xrdp key +3.1 / +5.0 ms, desktop mode -3.3 ms; local cursor confirmed for all RemoteWM clients.

Where the remaining ~5-6 ms of the tiles path go (in-product histogram plus wire trace): 0.4-0.5 ms input path,
0.7 ms relay (worker → core → shell), ~4.7 ms render: the GUI → render-thread sync, the dirty upload, and
llvmpipe redrawing and `ShmPutImage`-ing the whole 2560x1440 window, which a GPU and a compositor do in a fraction
of that. Native X11 viewers draw only the damaged rectangle with `XPutImage`. The scaled 4K tile is the worst case
(+14 ms: llvmpipe filters 8 Mpixel per frame).

Remaining Phase B items (not done in this pass): 5 needs real-display measurement before it becomes the
default; 9 (eventfd wake straight from worker to shell, dedicated input channel; relay is 0.7 ms now) touches the
IPC contract that another stream is editing; 10 (decode straight into the ring, JPEG `FASTDCT`) is worth
0.5-3 ms only at 4K. On real hardware the next step is Wayland presentation feedback in `frame_latency` to see
the vsync wait.

## Phase A headline (before Phase B; LAN profile, 1080p, p50 / p95, ms)

Run `2026-12-06_1208`, RemoteWM at commit `80e3733` (clean archive), 500 samples per input cell, 20 s (1200 frames)
per animation cell. "Added" = RemoteWM minus the native client of the same server, profile and scenario.

| Scenario | local (no remoting) | native client | RemoteWM | **RemoteWM added** |
|---|---|---|---|---|
| Key echo, VNC (Xvnc) | 0.12 / 0.17 | vncviewer 9.0 / 9.2 | tiles 20.0 / 21.6 | **+11.0 / +12.4** |
| Key echo, RDP (xrdp) | 0.12 / 0.17 | xfreerdp 6.5 / 34.6 | tiles 16.8 / 46.6 | **+10.4 / +12.1** |
| Pointer motion, remote-drawn feedback, VNC | 0.15 / 0.23 | 9.8 / 10.3 | 19.5 / 21.1 | **+9.7 / +10.9** |
| Pointer motion, RDP | 0.15 / 0.23 | 6.1 / 21.0 | 23.1 / 39.1 | **+17.1 / +18.1** |
| Typing burst (20 keys @ 30 ms), VNC | 0.12 / 0.16 | 9.8 / 10.0 | 20.1 / 21.4 | **+10.4 / +11.4** |
| 60 fps animation, frame latency, VNC | 0.01 / 0.03 | 5.9 / 9.4 (0 % dropped) | 18.7 / 26.9 (4.1 % dropped) | **+12.7 / +17.5** |
| Full-screen change 1080p, VNC | 1.1 / 1.3 | 37.2 / 39.8 | 48.9 / 54.7 | **+11.7 / +14.9** |
| Key echo, 4K VNC | 0.11 / 0.16 | 9.0 / 9.3 | 29.8 / 37.2 | **+20.8 / +27.9** |
| Full-screen change 4K, VNC | 3.1 / 3.8 | 120.9 / 125.9 | 146.7 / 241.8 | **+25.8 / +116** |
| Desktop mode (seamless agent) key echo | 0.11 / 0.17 | vncviewer 9.0 / 9.2 | desktop 52.5 / 56.6 | **+43.5 / +47.4** |
| Desktop mode pointer motion | 0.16 / 0.22 | 9.2 / 9.6 | 11.0 / 12.2 | **+1.7 / +2.6** |
| Desktop mode 60 fps animation | 0.01 / 0.03 | 5.4 / 9.1 | 10.4 / 11.7 (0.8 % dropped) | **+4.9 / +2.6** |
| Pointer cursor | local cursor | **remote shape drawn locally, 0 ms** | **tiles: no cursor visible at all; desktop: local arrow, not the remote shape** | see below |

What this says:

1. **RemoteWM adds about 10-11 ms at p50 to every update on a LAN**, for VNC and RDP alike, independent of the
   network profile (the same +10-11 ms on loopback). Native clients add 0.2-0.3 ms of their own between the
   last byte of an update arriving and the pixels being on screen; RemoteWM takes 11-13 ms for the same step. The
   input direction is fine: RemoteWM's input path is 0.3 ms slower than the native client's (three processes, two
   Unix sockets), which is noise at this scale.
2. **Almost all of it is in remotewm-shell**, between receiving `FrameReady` and the frame reaching the X server:
   12.8 ms p50. Worker decode plus the core relay costs 0.5 ms (VNC); the RDP worker needs ~5 ms (below).
3. **Desktop mode key echo costs +43 ms** because of a Nagle/delayed-ACK stall on the agent connection
   (`TCP_NODELAY` is not set on either end): the frame's first bytes leave immediately, the rest 41.6 ms later.
   Pointer motion and animation in desktop mode, whose frames fit one write, are close to native.
4. **The pointer is invisible in tiles mode.** RemoteWM hides the local cursor over a tile (`Qt.BlankCursor`) and
   draws an overlay only at server-reported positions, which VNC never sends and RDP only sends on warps; the
   servers stop drawing the cursor into the framebuffer because RemoteWM advertises cursor support. Native clients
   set the remote cursor shape as the local cursor (zero latency). This is a functional bug as much as a
   latency one; the perceived pointer latency of RemoteWM is undefined today (there is nothing to see move).
5. **4K and large updates scale badly** (+21 ms on a 4K key echo, +26 ms p50 / +116 ms p95 on 4K full-screen
   changes): remotewm-shell re-creates and uploads the whole frame as a new texture on every update.

Native VNC itself spends 8.3 ms inside the TigerVNC 1.15 server between the probe's paint and the first byte of
the update (its update scheduling), identical for vncviewer and RemoteWM. xrdp (xorgxrdp) is bimodal: 4.5 ms p50 but
~27 ms at p95, and it caps animation at about 25 fps for every client.

Across network profiles the RemoteWM overhead is a constant, not a function of the network: key echo added p50 is
+10.7 (loopback), +11.0 (LAN), +10.9 (good Wi-Fi), +10.3 ms (bad Wi-Fi) for VNC and +8.9 / +10.4 / +9.5 / +9.3 ms
for RDP; pointer motion +9.5-11.5 ms everywhere. The network adds the same RTT to native and RemoteWM. Desktop-mode key
echo is +43-48 ms on every profile up to good Wi-Fi (the Nagle stall is a fixed ~40 ms delayed-ACK timer, not
an RTT) and +58 ms p50 / +230 ms p95 on bad Wi-Fi, where loss stacks retransmissions on top. On the other hand the
per-window stream beats VNC for large changes on a slow link: an 800x600 full-window repaint on bad Wi-Fi takes
95.9 ms through the agent versus 219 ms through VNC.

![Latency by client, LAN](latency-bars-lan.png)
![Key echo CDF, LAN](latency-cdf-key-lan.png)

## Where the time goes (hop attribution)

`tools/latency-lab/trace.sh` repeats a cell with tcpdump on `lo` (when the update leaves the server and arrives)
and strace on worker, core and shell (CLOCK_REALTIME stamps converted to CLOCK_MONOTONIC). 150 key-echo samples
per client, LAN profile, results in `/mnt/data/RemoteWM/latency/trace-20261206/`.

VNC key echo (p50 / p95, ms):

| Stage | vncviewer | RemoteWM tiles |
|---|---:|---:|
| XTEST inject → input on the wire | 0.31 / 0.42 | 0.58 / 1.99 (untraced run; 1.36 with strace) |
| wire → probe receives the event | 0.13 / 0.18 | 0.13 / 0.17 |
| probe repaint + XSync | 0.05 / 0.09 | 0.04 / 0.06 |
| probe painted → first byte of the update (Xvnc) | 8.32 / 8.48 | 8.34 / 8.71 |
| last byte → worker reads it | | 0.04 / 0.08 |
| worker decode → FrameReady sent to core | | 0.09 / 0.16 |
| core receives → relays to shell | | 0.30 / 0.59 |
| shell receives FrameReady → pixels on screen | | 12.8 / 15.5 |
| **last byte → pixels on screen (client side total)** | **0.20 / 0.33** | **13.3 / 16.0** |

Inside the shell (strace of its threads), per frame: the GUI thread reads `FrameReady` and wakes ~4 ms later
(the frame pull is a queued call, then `update()`); the scene graph's render thread starts its frame ~4 ms
after that and needs ~4 ms (llvmpipe) before its `ShmPutImage`. Experiments with the same build, environment
variables only (LAN, VNC, key echo p50; anim frame latency p50; 200 samples each, run-to-run spread ±1 ms):

| remotewm-shell configuration | key p50 | key p95 | anim p50 |
|---|---:|---:|---:|
| default (threaded render loop, OpenGL/llvmpipe) | 20.1 | 22.7 | 20.0 |
| `QSG_RENDER_LOOP=basic` | 20.3 | 24.9 | 20.9 |
| `vblank_mode=0` (no swap interval) | 19.6 | 22.7 | 19.5 |
| `QT_QUICK_BACKEND=software` (raster, dirty regions) | 17.8 | 19.2 | 17.4 |
| `QT_QPA_UPDATE_IDLE_TIME=0` (no 5 ms `requestUpdate` timer) | 19.5 | 27.9 | 15.9 |
| `QT_QPA_UPDATE_IDLE_TIME=0` + software backend | **13.1** | **14.5** | **12.2** |
| native vncviewer, for reference | 9.0 | 9.2 | 5.9 |

So of the ~11 ms the shell adds on Xvfb: ~5 ms is Qt's platform `requestUpdate()` timer (xcb has no frame
callbacks without a compositor that supports `_NET_WM_FRAME_DRAWN`, so Qt delays every update request by
`QT_QPA_UPDATE_IDLE_TIME`, default 5 ms; measured on the software backend: 17.8 → 13.1 ms). With the GL backend
and threaded render loop, removing the timer alone helps animation (-4 ms) but hardly key echo (-0.6 ms): the
GUI/render thread hand-off then waits instead, so items 3 and 4 below have to be done together. ~2-3 ms is
re-creating and uploading the full texture and redrawing the whole 2560x1440 window with the GL backend on a
software rasteriser, and ~3-4 ms remains (frame pull on the GUI thread, a queued hop, full redraw). Vsync is not a factor on Xvfb; on a real compositor the
render loop *will* wait for vsync (and frame callbacks), so expect an additional 0-16.7 ms quantisation for RemoteWM
that a native X11 client drawing with `XPutImage` does not pay, unless the presentation path is changed (Phase B
item 1).

RDP (xrdp) key echo: xfreerdp needs 0.29 ms from the last byte to the screen. RemoteWM needs 5.1 ms (p95 10.6) from
the last byte to the shell receiving `FrameReady`, then 13.1 ms in the shell. In the RDP worker the TLS read is
followed by four eventfd round trips between the FreeRDP transport thread and a second thread (~0.6 ms each)
before `FrameReady` is sent: the cost of `FreeRDP_SynchronousDynamicChannels`/`SynchronousStaticChannels`
(`workers/rdp/engine/src/settings_apply.cpp:62-63`), which marshal every GFX PDU to the engine thread.

Desktop mode key echo (wire capture on the agent port): the probe's repaint reaches the agent's socket in
0.16 ms, the first segment leaves at once, the last one 41.6 ms later (p95 42.3), then 9.7 ms in the shell.
Pointer motion frames (one write) show no stall: 0.4 ms to the wire, 9.8 ms in the shell.

## Findings with code references (static analysis, commit 80e3733)

Input (shell → core → worker), measured +0.3 ms over native:
* Shell `CoreBackend::sendPointer`/`sendKey` (`apps/shell/src/core_backend.cpp:2805-2814`) stamp
  `monotonic_time_ns` and write immediately (`libs/ipc/src/connection.cpp:220-260`, raw `sendmsg`
  `MSG_DONTWAIT`, no batching, no timers). Core routes on its main thread (`apps/core/src/core.cpp:1010,1380`,
  `apps/core/src/sessions.cpp:1385-1425`), same immediate send. Input shares the core main thread and the
  socket queue with every `FrameReady` relay (PERF-002 is only partial): under many sessions an input message
  can wait behind frame relays.
* VNC worker: engine thread drains commands only at the top of its loop and decodes up to 64 x 64 KiB per
  iteration synchronously (`workers/vnc/engine/src/client.cpp:150-231`): a key typed during a large update waits
  for the decode (5-30 ms at 4K). `TCP_NODELAY` is set (`workers/vnc/engine/src/transport.cpp:72`).
* RDP worker: input is posted to the engine thread, which waits in `WaitForMultipleObjects(..., 250)`
  (`workers/rdp/engine/src/engine.cpp:1806-1835`) - woken by an event, so no added delay when idle, but it
  queues behind `freerdp_check_event_handles` processing (as xfreerdp does).
* No pointer-motion coalescing on the tile path; the seamless path coalesces to the latest position
  (`libs/seamless/src/agent_client.cpp:212-215`), which is right.

Frames (worker → ring → core → shell → screen):
* VNC: one outstanding `FramebufferUpdateRequest`; the next is sent from `Session::frameDone`
  (`workers/vnc/engine/src/session.cpp:1007-1024`) no earlier than 1/60 s after the previous *request*
  (`kLocalFpsCap = 60`, `libs/session/include/remotewm/session/policy.h:35`). ContinuousUpdates and Fence are not
  supported (`session.cpp:234-237, 1294-1310`). At idle this costs nothing (a request is outstanding when the key
  arrives); under animation it adds up to 1 RTT + 16.7 ms per frame and is why RemoteWM drops 4 % of 60 fps frames
  that vncviewer shows.
* JPEG decodes into a scratch buffer and is copied (`session.cpp:1954-1958`, `TJFLAG_ACCURATEDCT`); every
  received byte is appended to `in_` first (`session.cpp:372`).
* Ring: 3 slots, latest-wins, damage rects carried (`libs/frame`); copy of the damaged rects into the slot plus
  the `PreserveLatest` catch-up copy (`libs/frame/src/frame_ring.cpp:324-330`). Notification is a protobuf
  `FrameReady` relayed by core (`apps/core/src/sessions.cpp:726-738`), plus a second queued hop in the shell
  (`libs/render/src/frame_source_registry.cpp:24-29`) and a 50 ms safety poll (`apps/shell/src/core_backend.cpp:300-306`) that
  also calls `update()` on every visible surface 20 times a second at idle.
* Shell: `RemoteSurfaceItem::pullFrame` (`libs/render/src/remote_surface_item.cpp:141-200`) copies the dirty
  rects into a CPU `QImage`, then `updatePaintNode` creates a **new texture from the whole image on every frame**
  (`remote_surface_item.cpp:260`, `createTextureFromImage`): 8 MB per frame at 1080p, 33 MB at 4K, regardless
  of damage, plus a new GPU allocation. No render loop, swap interval or update-timer configuration anywhere
  (`apps/shell/src/main.cpp`).
* RDP: GFX enabled, AVC off by default (`workers/rdp/engine/include/remotewm/rdp/types.h:101-102`), RemoteFX and
  NSCodec on, `CONNECTION_TYPE_LAN`; channels forced synchronous (`settings_apply.cpp:62-63`); `EndPaint` copies
  invalid rects from the GDI primary buffer into the ring (`workers/rdp/engine/src/engine.cpp:617-657`).
  `target_fps` is not applied to RDP.
* Seamless agent: frames only while the output buffer is empty and < 3 `sync` unacknowledged
  (`libs/seamless/include/remotewm/seamless/protocol.h:213`); focused window streams at the `Interactive` tier,
  60 fps, paced as `lastSent + 1000/fps` (`tools/seamless-agent/capture.cpp:255-262`), so the first update after
  idle goes out at once; zlib level 1 per rect. **No `TCP_NODELAY`** on the agent's accepted sockets
  (`tools/seamless-agent/main.cpp:414`) or `AgentClient`'s connection (`libs/seamless/src/agent_client.cpp:421`);
  the agent writes a frame as several `write()`s. Input injection syncs with a round trip per key/button and
  polls focus changes with `usleep(8000)` (`tools/seamless-agent/input.cpp:47-66,52-59,319-322`).
* Cursor: `Tile.qml:54` sets `Qt.BlankCursor` over a remote that owns input; the overlay
  (`remote_surface_item.cpp:268`) needs `m_cursor.visible`, set only from server position reports; the VNC worker
  sends the shape but never a position (`workers/vnc/worker/main.cpp:233-259`), the RDP worker a position only on
  server warps (`workers/rdp/worker/main.cpp:544-553`), desktop mode ignores the agent's cursor shape
  (`core_backend.cpp:733`). Measured: the client display's cursor over a RemoteWM tile is a 16x16 fully transparent
  image; the remote cursor never appears in RemoteWM's pixels.

## Phase B plan (ranked by expected gain for the primary target: LAN, focused tile)

| # | Change | Where | Expected gain (LAN) | Evidence |
|---|---|---|---|---|
| 1 | **Local cursor**: set the remote cursor shape as the tile's/window's `QCursor` (VNC `Cursor` pseudo-encoding, RDP pointer callbacks, agent `Cursor` message), stop using `BlankCursor`; keep the overlay only for server-side warps | `apps/shell/qml/Tile.qml:54`, `libs/render/src/remote_surface_item.cpp:262-312`, `apps/shell/src/core_backend.cpp:730-745`, desktop window frames | perceived pointer latency from "nothing visible" / remote-drawn (≥ 20 ms) to **0 ms**, like every native client | harness cursor check; native clients show the remote shape locally |
| 2 | **Agent link `TCP_NODELAY`** on both ends, and write each frame (header + rects + sync) with one `writev` | `libs/seamless/src/agent_client.cpp:421`, `tools/seamless-agent/main.cpp:414` (accept) and its frame writer | desktop-mode key echo **-40 ms** (52.5 → ~12 ms p50), removes the 41 ms p95 tail of typing bursts | wire capture: last segment 41.6 ms after the first |
| 3 | **Present without Qt's update throttle**: render as soon as a frame is pulled - call `QQuickWindow::update()` from the frame wake directly and set the platform update idle time to 0 for shell windows (or drive a dedicated render-on-demand path), drop the extra queued hop in `frame_source_registry.cpp`; on Wayland use frame callbacks only to *pace*, not to *delay*, the first frame after idle | `apps/shell/src/main.cpp`, `libs/render/src/frame_source_registry.cpp:24-29`, `libs/render/src/remote_surface_item.cpp:141-200` | **-5 ms** p50 on every update (measured with `QT_QPA_UPDATE_IDLE_TIME=0` on the software backend; needs the render-thread hand-off fixed too on GL) | env experiment table |
| 4 | **Persistent texture, dirty-rect upload** straight from the pinned ring slot (QRhi `uploadTexture` with subresource rects, or a custom `QSGTexture`), no per-frame `createTextureFromImage`, no CPU `QImage` copy | `libs/render/src/remote_surface_item.cpp:170-191,260` | **-2-3 ms** at 1080p on llvmpipe, and most of the **+21 ms (4K key) / +26 ms (4K full)**; on a GPU 1-2 ms at 1080p and 4-8 ms at 4K per frame | software-backend experiment; 4K cells |
| 5 | **Low-latency presentation path**: a remote surface that owns the whole window (focused, full-window tile, desktop-mode window) is presented with the swap interval 0 / mailbox present mode when the platform allows tearing-free async flips, or as a Wayland subsurface fed directly from the ring (`wp_presentation` feedback for timing) bypassing the scene graph | `apps/shell/src/window_manager.cpp`, `libs/render` | removes the vsync wait a real compositor will add: **0-16.7 ms (avg ~8 ms)** at 60 Hz, not measurable on Xvfb | render-loop analysis; native X11 clients draw with `XPutImage` and pay no swap wait |
| 6 | **RDP worker hand-offs**: stop marshalling every GFX PDU between threads (process the GFX channel on the transport thread, or batch the hand-off) | `workers/rdp/engine/src/settings_apply.cpp:62-63`, engine channel glue | **-3-4 ms** on RDP (5.1 → ~1 ms from last byte to `FrameReady`) | strace: four eventfd round trips per update |
| 7 | **VNC streaming**: ContinuousUpdates + Fence (fall back to sending the next incremental request as soon as an update's header is parsed), no request pacing for the focused tile | `workers/vnc/engine/src/session.cpp:234-237,981-1024,1294-1310`, `libs/session/src/policy.cpp:20-21` | animation **0 % dropped frames (from 4 %)** and up to 1 RTT + 16.7 ms less per frame under continuous motion; 0 at idle | anim cells: 4.1 % dropped vs 0 % native |
| 8 | **Input never waits for decode**: check the command queue between rects / decode on a separate thread (VNC), keep the RDP input wake independent of event-handle processing | `workers/vnc/engine/src/client.cpp:150-231`, `workers/rdp/engine/src/engine.cpp:1806-1835` | up to 5-30 ms on keys typed during large (4K) updates; 0 at idle | static analysis; 4K full-screen tails (p95 +116 ms) |
| 9 | **Direct frame wake-up**: an eventfd per ring passed with the memfd so the shell wakes on the worker's publish, core keeps only the metadata; and a dedicated input channel/thread in core (finish PERF-002) | `apps/core/src/sessions.cpp:726-738`, `libs/frame`, `libs/ipc` | -0.3-0.5 ms idle, several ms with many busy sessions | trace: core relay 0.30 ms p50 / 0.59 p95 |
| 10 | Worker copies: decode straight into the ring slot, JPEG straight into the framebuffer with `TJFLAG_FASTDCT`, no append copy of received bytes; agent: no zlib on LAN for small rects, input served between capture batches, no 8 ms focus polling | `workers/vnc/engine/src/session.cpp:372,1954-1958`, `tools/seamless-agent/main.cpp:987-995`, `input.cpp:52-59` | 0.5-3 ms per frame at 4K; agent tails | static analysis |
| 11 | Stop the 20 Hz idle `update()` of every visible surface | `apps/shell/src/core_backend.cpp:300-306`, `remote_surface_item.cpp:161-164` | power, not latency; avoids the render thread being busy when a real frame arrives | static analysis |

Expected outcome of items 1-4 on the LAN key echo: RemoteWM ≈ native + 1-2 ms on Xvfb (13.1 ms measured with the two
environment changes alone, versus 9.0 ms native), and pointer latency equal to native. Item 5 then decides
whether RemoteWM keeps that on a real compositor. Item 2 alone fixes desktop mode typing.

## Method

### What is measured

*Input-to-photon* on the client machine: the time from an input event entering the client's X server to the
client having drawn the remote application's reaction into its window.

```
 client X server (Xvfb :50)                 lab container network namespace, lo + netem
 ┌──────────────────────────────┐          ┌──────────────────────────────────────────┐
 │ harness: XTEST inject  (t0)  │          │ Xvnc :51 / xrdp+Xorg :10 (+ seamless      │
 │   client under test ─────────┼── TCP ──►│ agent) ── remotewm-latency-probe: on the event │
 │   (local | vncviewer |       │          │   t_recv, repaint marker, XSync, t_paint  │
 │    xfreerdp3 | remotewm-shell+    │◄─ TCP ───┤                                           │
 │    remotewm-core+worker)          │          └──────────────────────────────────────────┘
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
  focuses (clicks, for RemoteWM's click-to-focus), then per sample waits a random 25-60 ms (decorrelates from any
  frame clock), reads the current marker value, injects one event with XTEST (`t0` taken just before), and reads
  the marker with MIT-SHM `XShmGetImage` on every XDamage notification of the root window and at least every
  1 ms, until the expected value appears. `t1` is the moment that read returned (an upper bound by the read time,
  about 20-70 us). `burst` injects 20 key presses 30 ms apart and records when each value appears; `anim`
  passively records every new marker value.
* **Clients**, each in the same 2560x1440 client Xvfb (4480x2520 for the 4K server), no window manager:
  `local` (the probe itself on the client display: the "local desktop" baseline), `vncviewer` (TigerVNC 1.15
  `xtigervncviewer`, defaults except `PointerEventInterval=0`, see below), `xfreerdp` (FreeRDP 3.33 `xfreerdp3
  +gfx`, defaults), `remotewm-tiles` (remotewm-core + remotewm-shell `--mode tiles`, xcb platform, one endpoint in slot 1),
  `remotewm-desktop` (remotewm-shell `--mode desktop`, the probe as an 800x600 window streamed by the seamless agent).
  RemoteWM runs from a clean `git archive` of the measured commit (recorded in `commits.txt`), RelWithDebInfo, with
  an isolated state and runtime directory per run.
* **Servers**: TigerVNC `Xvnc` 1920x1080 (and 3840x2160 for `vnc4k`), security None (no TLS cost on either
  side), openbox; `xrdp` 0.10.1 + `xorgxrdp` 0.10.2 (Xorg backend, TLS), session 1920x1080; `vnc-agent` = the
  1080p Xvnc plus `remotewm-seamless-agent --listen-tcp` (direct loopback TCP, no Python forwarder). xrdp and FreeRDP
  are built without H.264 in this distribution (`WITH_GFX_H264=OFF`), and RemoteWM disables AVC by default, so both
  RDP clients negotiate the same GFX codecs.
* **Network**: everything runs in one container (`remotewm-latency-lab`, its own network namespace, `NET_ADMIN` on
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
* `remotewm-latency-clockcheck`: a host process sends a byte at `t1` over a Unix socket bind-mounted into the
  container, the container answers with its CLOCK_MONOTONIC `tc`, the host reads at `t2`. 5000 exchanges:
  **0 bracket violations** (`t1 <= tc <= t2` every time), median `tc - (t1+t2)/2` = -0.8 us, median round trip
  5.2 us. The clocks are the same clock; host and container stamps subtract directly.
* Additionally, the X server timestamps the probe logs (Xvfb/Xvnc `GetTimeInMillis`) equal CLOCK_MONOTONIC in ms.

In the matrix every process runs inside the one lab container, so the cross-namespace question only matters for
running the harness on the host against a containerised server, which the check shows is valid too.

### Caveats

* **Machine load.** The host (32 threads) was shared with other agents' builds and running VMs; load averages
  during the runs were 9-20. Each cell records the 1-minute load average and the host CPU busy fraction over the
  cell (`summary.csv`: `loadavg_before`, `host_cpu_busy`). Some RemoteWM cells showed tails (p99/max) that did not
  reproduce; they are flagged where relevant. p50 values were stable within about ±1 ms across repeats.
* **Repeats.** Noisy cells were re-run (`/mnt/data/RemoteWM/latency/repeat-4k`, `repeat-lan`). The LAN VNC key
  echo reproduced within 0.6 ms (RemoteWM 19.5 vs 20.0, vncviewer 9.3 vs 9.0) and the 4K key echo within 1.7 ms
  (31.5 vs 29.8); the matrix's loopback 4K key cell (84 ms p50) did not reproduce (30.0 ms on repeat, taken
  while the host load average was ~25) and is treated as an outlier. A LAN repeat taken while other jobs
  pushed the host load average to 40-70 shows that **RemoteWM degrades much more under CPU contention than the
  native clients**: xrdp key echo RemoteWM 38.1 ms p50 vs xfreerdp 8.5 ms (normally 16.8 vs 6.5), VNC animation
  28.3 vs 5.9 ms (normally 18.7 vs 5.9). RemoteWM has more runnable threads per frame (worker, core, shell GUI and
  render threads, llvmpipe's rasteriser threads) and each hand-off pays a scheduling delay; the hop
  instrumentation of Phase B should report run-queue waits separately.
* **Concurrent lab work.** Some hop traces and the render experiments ran while the matrix's Wi-Fi profiles
  were running (separate containers, separate network namespaces). The LAN and loopback matrix cells ran
  alone.
* **GSO on `lo`.** The matrix run's image lacked `ethtool`, so `lo` kept GSO/TSO: netem then delays and drops
  up to 64 KiB super-packets as one unit, which makes the Wi-Fi loss profiles harsher than per-1500-byte loss.
  The image now carries `ethtool` and `lab.sh` disables GSO/TSO/GRO on `lo`; LAN numbers (no loss) are not
  affected.
* **No GPU, no compositor.** The client display is Xvfb: Qt renders with Mesa llvmpipe (software GL), there is no
  vblank and no compositor. A real desktop adds the compositor's own frame of latency to every client equally
  (local apps included) and makes vsync waits real; see the analysis of the RemoteWM render loop below. Numbers here
  are therefore a lower bound for "client drawing", and the RemoteWM-minus-native difference is the meaningful one.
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
   (`remotewm diagnostics`, §34.1); nothing per event is logged (hot-path logging is a latency source itself).
4. **Probe mode for endpoints.** Ship `remotewm-latency-probe` with the test endpoints so the lab and the end-to-end
   tests can measure input-to-photon against any endpoint image, and a `--latency-overlay` in the shell showing
   the live p50/p95 of each hop for manual testing on real hardware.

### Latency budget test (CI)

Implemented in Phase B as `scripts/latency.sh budget` (`tools/latency-lab/budget.py`, limits in
`tools/latency-lab/budget.json`). The limits there are regression guards ~2-3 ms above the Phase B measurement
on the lab's software-rendered client display; the table below gives the targets they are meant to converge to.
The rule `local_cursor` is enforced already. CI wiring needs a runner with Docker and `NET_ADMIN` for the lab
container (not added to `.github`, owned by another stream).

Run `scripts/latency.sh` restricted to the `loopback` and `lan` profiles, the `vnc` and `xrdp` servers and the
`key`, `motion` and `anim` scenarios (about 15 minutes, 300 samples per cell) on a dedicated runner that is
otherwise idle (load average < 2, recorded; fail the job as "inconclusive", not "failed", when the load
recorded in `meta.json` is higher). Thresholds, on RemoteWM minus the native client of the same server and
profile, pooled over 3 repetitions:

| Metric | Threshold | Why this number |
|---|---|---|
| key echo added p50, loopback/LAN | ≤ 1 ms | the IPC hops cost ~0.3 ms (measured input-path delta) and the relay ~0.2 ms; anything above 1 ms means a queue or timer crept in |
| key echo added p95, loopback/LAN | ≤ 2 ms (excluding vsync quantisation: measured with the swap interval forced to 0 on Xvfb) | p95 absorbs scheduler noise on a busy runner (measured spread of native p95-p50 is ~0.5-1 ms); 2 ms is an eighth of a 60 Hz frame |
| pointer motion added p50 / p95 | ≤ 1 ms / ≤ 2 ms | same hops as keys |
| anim (60 fps) added p50 | ≤ 2 ms; dropped frames ≤ native + 0.5 %; inter-frame interval p95 ≤ native + 2 ms | a dropped frame is +16.7 ms of judder; the bound allows run-to-run noise only |
| input path (t_recv - t0) added p95 | ≤ 0.5 ms | three processes and two Unix sockets idle cost ~0.1-0.3 ms |
| local cursor | the client display's cursor over a remote surface has the remote's shape and moves locally | the only way pointer latency is zero |

On real hardware with a compositor, the release qualification adds a vsync-aware budget: RemoteWM-added
input-to-present ≤ 1 refresh interval at p95 versus the native client, measured with Wayland presentation
feedback (instrumentation 1) rather than the harness.

## Appendix: full results, run 2026-12-06_1208

Generated by `tools/latency-lab/analyze.py` (`results/tables.md`). 500 samples per input cell, 1200 frames per
animation cell; `load` is the host's 1-minute load average when the cell started (32 hardware threads).

Not run: `wifi-bad` × `vnc4k` (a 4K full-screen change is 8-33 MB per frame, bandwidth-bound at 50 Mbit/s and
not informative about RemoteWM). The `wifi-bad` × `vnc-agent` cells were run afterwards with GSO disabled on `lo`.

<!-- TABLES:BEGIN -->

#### Profile `lan` (ms; input = t_recv - t0, display = t1 - t_paint)

| server | scenario | client | n | p50 | p95 | p99 | max | input p50 | display p50 | load |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| vnc | anim (drop 0.000, interval p95 17.2) | local | 1201 | 0.0 | 0.0 | 0.0 | 3.9 | - | - | 11.84 |
| vnc | anim (drop 0.000, interval p95 24.2) | vncviewer | 1201 | 5.9 | 9.4 | 10.1 | 11.1 | - | - | 15.16 |
| vnc | anim (drop 0.041, interval p95 22.2) | remotewm-tiles | 1152 | 18.7 | 26.9 | 28.0 | 29.2 | - | - | 13.89 |
| vnc | burst | local | 500 | 0.1 | 0.2 | 0.2 | 1.1 | 0.07 | 0.0 | 12.66 |
| vnc | burst | vncviewer | 500 | 9.8 | 10.0 | 10.1 | 10.7 | 0.38 | 9.3 | 14.55 |
| vnc | burst | remotewm-tiles | 500 | 20.1 | 21.4 | 22.2 | 23.6 | 0.67 | 19.4 | 15.27 |
| vnc | full | local | 500 | 1.1 | 1.3 | 1.4 | 1.5 | 0.06 | 0.0 | 13.09 |
| vnc | full | vncviewer | 500 | 37.2 | 39.8 | 40.7 | 43.6 | 0.48 | 35.5 | 11.60 |
| vnc | full | remotewm-tiles | 500 | 48.9 | 54.7 | 57.5 | 61.8 | 0.71 | 47.2 | 11.00 |
| vnc | key | local | 500 | 0.1 | 0.2 | 0.2 | 1.7 | 0.07 | 0.0 | 12.02 |
| vnc | key | vncviewer | 500 | 9.0 | 9.2 | 9.3 | 9.7 | 0.44 | 8.5 | 12.73 |
| vnc | key | remotewm-tiles | 500 | 20.0 | 21.6 | 22.4 | 24.3 | 0.73 | 19.3 | 12.57 |
| vnc | motion | local | 500 | 0.1 | 0.2 | 0.3 | 0.3 | 0.07 | 0.0 | 13.47 |
| vnc | motion | vncviewer | 500 | 9.8 | 10.3 | 10.4 | 12.1 | 0.46 | 9.3 | 13.05 |
| vnc | motion | remotewm-tiles | 500 | 19.5 | 21.1 | 22.4 | 23.0 | 0.79 | 18.6 | 12.63 |
| vnc-agent | anim (drop 0.000, interval p95 17.2) | local | 1201 | 0.0 | 0.0 | 0.1 | 15.2 | - | - | 14.02 |
| vnc-agent | anim (drop 0.000, interval p95 24.2) | vncviewer | 1201 | 5.4 | 9.1 | 9.5 | 10.6 | - | - | 7.60 |
| vnc-agent | anim (drop 0.008, interval p95 18.4) | remotewm-desktop | 1191 | 10.4 | 11.7 | 12.5 | 13.4 | - | - | 10.22 |
| vnc-agent | burst | local | 500 | 0.1 | 0.2 | 0.2 | 0.3 | 0.06 | 0.0 | 12.36 |
| vnc-agent | burst | vncviewer | 500 | 9.9 | 10.3 | 10.8 | 12.4 | 0.48 | 9.4 | 13.14 |
| vnc-agent | burst | remotewm-desktop | 500 | 18.3 | 41.1 | 63.7 | 65.5 | 0.72 | 17.6 | 11.84 |
| vnc-agent | full | local | 500 | 0.4 | 0.5 | 0.5 | 0.6 | 0.06 | 0.0 | 15.46 |
| vnc-agent | full | vncviewer | 500 | 16.0 | 16.9 | 17.8 | 19.3 | 0.44 | 15.2 | 8.20 |
| vnc-agent | full | remotewm-desktop | 500 | 20.2 | 25.3 | 28.2 | 30.2 | 0.73 | 18.9 | 11.39 |
| vnc-agent | key | local | 500 | 0.1 | 0.2 | 0.2 | 9.1 | 0.07 | 0.0 | 22.46 |
| vnc-agent | key | vncviewer | 500 | 9.0 | 9.2 | 9.3 | 11.1 | 0.44 | 8.6 | 11.38 |
| vnc-agent | key | remotewm-desktop | 500 | 52.5 | 56.6 | 58.5 | 59.5 | 0.75 | 51.4 | 14.08 |
| vnc-agent | motion | local | 500 | 0.2 | 0.2 | 0.3 | 0.3 | 0.07 | 0.0 | 18.57 |
| vnc-agent | motion | vncviewer | 500 | 9.2 | 9.6 | 10.3 | 11.4 | 0.46 | 8.7 | 10.62 |
| vnc-agent | motion | remotewm-desktop | 500 | 11.0 | 12.2 | 13.5 | 53.4 | 0.84 | 10.0 | 14.83 |
| vnc4k | full | local | 500 | 3.1 | 3.8 | 4.0 | 4.4 | 0.06 | 0.0 | 16.97 |
| vnc4k | full | vncviewer | 500 | 120.9 | 125.9 | 143.9 | 169.3 | 0.50 | 117.5 | 14.39 |
| vnc4k | full | remotewm-tiles | 500 | 146.7 | 241.8 | 522.1 | 645.7 | 0.81 | 141.6 | 14.70 |
| vnc4k | key | local | 500 | 0.1 | 0.2 | 0.2 | 0.2 | 0.07 | 0.0 | 20.72 |
| vnc4k | key | vncviewer | 500 | 9.0 | 9.3 | 9.6 | 13.7 | 0.43 | 8.5 | 14.95 |
| vnc4k | key | remotewm-tiles | 500 | 29.8 | 37.2 | 40.9 | 44.9 | 0.76 | 28.8 | 14.23 |
| xrdp | anim (drop 0.552, interval p95 45.0) | xfreerdp | 538 | 9.2 | 16.4 | 18.1 | 37.3 | - | - | 15.17 |
| xrdp | anim (drop 0.593, interval p95 47.8) | remotewm-tiles | 489 | 19.6 | 26.9 | 28.7 | 42.5 | - | - | 35.18 |
| xrdp | burst | xfreerdp | 500 | 19.0 | 38.4 | 40.3 | 40.6 | 0.46 | 18.5 | 13.54 |
| xrdp | burst | remotewm-tiles | 500 | 29.3 | 48.2 | 50.9 | 53.1 | 0.75 | 28.4 | 27.37 |
| xrdp | full | xfreerdp | 500 | 78.2 | 112.1 | 132.8 | 150.6 | 0.65 | 76.5 | 11.64 |
| xrdp | full | remotewm-tiles | 500 | 107.9 | 191.7 | 212.8 | 298.8 | 1.01 | 105.1 | 33.99 |
| xrdp | key | xfreerdp | 500 | 6.5 | 34.6 | 40.4 | 41.0 | 0.59 | 5.8 | 12.65 |
| xrdp | key | remotewm-tiles | 500 | 16.8 | 46.6 | 53.0 | 57.2 | 0.87 | 15.7 | 12.04 |
| xrdp | motion | xfreerdp | 499 | 6.1 | 21.0 | 23.8 | 24.9 | 0.61 | 5.4 | 11.23 |
| xrdp | motion | remotewm-tiles | 500 | 23.1 | 39.1 | 46.5 | 76.2 | 1.15 | 21.7 | 17.24 |

#### Profile `loopback` (ms; input = t_recv - t0, display = t1 - t_paint)

| server | scenario | client | n | p50 | p95 | p99 | max | input p50 | display p50 | load |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| vnc | anim (drop 0.000, interval p95 24.2) | vncviewer | 1200 | 5.6 | 9.3 | 9.6 | 10.2 | - | - | 12.10 |
| vnc | anim (drop 0.043, interval p95 22.2) | remotewm-tiles | 1148 | 21.7 | 29.0 | 30.6 | 32.9 | - | - | 14.84 |
| vnc | burst | vncviewer | 500 | 9.5 | 9.8 | 11.9 | 13.3 | 0.23 | 9.2 | 11.03 |
| vnc | burst | remotewm-tiles | 500 | 20.2 | 23.6 | 25.7 | 30.9 | 0.54 | 19.6 | 19.88 |
| vnc | full | vncviewer | 500 | 27.9 | 33.3 | 34.9 | 37.2 | 0.25 | 26.6 | 8.36 |
| vnc | full | remotewm-tiles | 500 | 46.2 | 53.1 | 58.1 | 59.4 | 0.51 | 44.5 | 11.98 |
| vnc | key | vncviewer | 500 | 8.6 | 8.8 | 8.8 | 9.2 | 0.22 | 8.3 | 9.48 |
| vnc | key | remotewm-tiles | 500 | 19.3 | 21.7 | 22.8 | 25.3 | 0.51 | 18.7 | 9.79 |
| vnc | motion | vncviewer | 500 | 9.4 | 9.9 | 10.1 | 10.2 | 0.27 | 9.1 | 8.92 |
| vnc | motion | remotewm-tiles | 500 | 19.3 | 22.2 | 23.8 | 25.4 | 0.60 | 18.6 | 10.36 |
| vnc-agent | anim (drop 0.000, interval p95 24.2) | vncviewer | 1201 | 5.3 | 8.5 | 8.7 | 9.1 | - | - | 14.33 |
| vnc-agent | anim (drop 0.008, interval p95 17.9) | remotewm-desktop | 1191 | 10.0 | 11.0 | 11.5 | 15.6 | - | - | 17.18 |
| vnc-agent | burst | vncviewer | 500 | 9.4 | 9.5 | 9.6 | 9.7 | 0.18 | 9.2 | 12.40 |
| vnc-agent | burst | remotewm-desktop | 500 | 19.8 | 26.0 | 42.4 | 45.3 | 0.62 | 19.0 | 15.84 |
| vnc-agent | full | vncviewer | 500 | 13.8 | 15.4 | 16.0 | 17.1 | 0.23 | 13.2 | 13.26 |
| vnc-agent | full | remotewm-desktop | 500 | 18.3 | 22.3 | 24.1 | 26.0 | 0.49 | 17.2 | 16.26 |
| vnc-agent | key | vncviewer | 500 | 8.6 | 8.8 | 8.9 | 9.7 | 0.23 | 8.3 | 28.29 |
| vnc-agent | key | remotewm-desktop | 500 | 52.0 | 57.1 | 58.9 | 61.4 | 0.56 | 51.3 | 10.34 |
| vnc-agent | motion | vncviewer | 500 | 8.9 | 9.3 | 9.9 | 11.8 | 0.26 | 8.5 | 20.16 |
| vnc-agent | motion | remotewm-desktop | 500 | 10.6 | 11.8 | 12.4 | 13.2 | 0.65 | 9.8 | 13.58 |
| vnc4k | full | vncviewer | 500 | 93.3 | 227.3 | 329.1 | 530.7 | 0.36 | 90.2 | 16.74 |
| vnc4k | full | remotewm-tiles | 500 | 147.2 | 194.9 | 226.5 | 300.7 | 0.60 | 142.7 | 73.64 |
| vnc4k | key | vncviewer | 500 | 8.6 | 8.8 | 10.0 | 10.3 | 0.22 | 8.3 | 18.53 |
| vnc4k | key | remotewm-tiles | 500 | 84.3 | 185.9 | 210.6 | 221.3 | 2.00 | 78.7 | 43.89 |
| xrdp | anim (drop 0.556, interval p95 44.9) | xfreerdp | 532 | 9.3 | 17.1 | 18.2 | 18.4 | - | - | 19.77 |
| xrdp | anim (drop 0.599, interval p95 48.6) | remotewm-tiles | 482 | 17.4 | 26.7 | 28.7 | 60.4 | - | - | 20.17 |
| xrdp | burst | xfreerdp | 500 | 18.7 | 36.9 | 39.8 | 40.0 | 0.31 | 18.3 | 18.16 |
| xrdp | burst | remotewm-tiles | 500 | 29.5 | 48.6 | 50.9 | 52.2 | 0.59 | 28.7 | 18.97 |
| xrdp | full | xfreerdp | 500 | 64.6 | 116.5 | 131.7 | 141.3 | 0.41 | 63.2 | 16.19 |
| xrdp | full | remotewm-tiles | 500 | 72.6 | 81.4 | 85.0 | 88.7 | 0.66 | 70.9 | 27.42 |
| xrdp | key | xfreerdp | 500 | 7.3 | 36.0 | 40.1 | 40.3 | 0.38 | 6.8 | 19.06 |
| xrdp | key | remotewm-tiles | 500 | 16.2 | 45.3 | 50.4 | 51.9 | 0.67 | 15.4 | 16.36 |
| xrdp | motion | xfreerdp | 499 | 5.5 | 20.4 | 23.5 | 24.5 | 0.40 | 5.0 | 17.73 |
| xrdp | motion | remotewm-tiles | 500 | 16.2 | 20.8 | 24.4 | 28.6 | 0.76 | 15.3 | 16.49 |

#### Profile `wifi-good` (ms; input = t_recv - t0, display = t1 - t_paint)

| server | scenario | client | n | p50 | p95 | p99 | max | input p50 | display p50 | load |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| vnc | anim (drop 0.000, interval p95 24.3) | vncviewer | 1201 | 6.9 | 11.2 | 12.4 | 31.1 | - | - | 15.33 |
| vnc | anim (drop 0.065, interval p95 22.1) | remotewm-tiles | 1123 | 20.8 | 27.7 | 29.4 | 246.4 | - | - | 32.87 |
| vnc | burst | vncviewer | 500 | 12.0 | 14.4 | 15.5 | 45.0 | 1.86 | 10.3 | 13.36 |
| vnc | burst | remotewm-tiles | 500 | 22.6 | 25.8 | 27.2 | 54.7 | 2.05 | 20.6 | 27.45 |
| vnc | full | vncviewer | 500 | 109.2 | 127.7 | 144.8 | 193.7 | 2.76 | 105.0 | 20.80 |
| vnc | full | remotewm-tiles | 500 | 120.3 | 144.4 | 190.8 | 335.8 | 2.56 | 116.6 | 19.20 |
| vnc | key | vncviewer | 500 | 11.7 | 13.9 | 14.5 | 16.2 | 1.76 | 9.9 | 17.70 |
| vnc | key | remotewm-tiles | 500 | 22.6 | 26.0 | 27.1 | 234.2 | 2.02 | 20.5 | 13.65 |
| vnc | motion | vncviewer | 500 | 12.8 | 15.2 | 16.5 | 239.0 | 1.86 | 10.8 | 17.60 |
| vnc | motion | remotewm-tiles | 500 | 22.3 | 25.1 | 26.7 | 226.7 | 2.13 | 20.1 | 13.37 |
| vnc-agent | anim (drop 0.000, interval p95 24.1) | vncviewer | 1200 | 6.6 | 11.1 | 12.2 | 16.4 | - | - | 31.95 |
| vnc-agent | anim (drop 0.043, interval p95 22.1) | remotewm-desktop | 1148 | 15.9 | 28.0 | 32.1 | 205.3 | - | - | 22.67 |
| vnc-agent | burst | vncviewer | 500 | 12.1 | 14.8 | 15.8 | 50.7 | 1.81 | 10.3 | 32.42 |
| vnc-agent | burst | remotewm-desktop | 500 | 25.2 | 90.8 | 146.1 | 255.0 | 2.82 | 22.1 | 24.52 |
| vnc-agent | full | vncviewer | 500 | 37.5 | 45.8 | 51.9 | 76.6 | 2.14 | 34.7 | 28.12 |
| vnc-agent | full | remotewm-desktop | 500 | 38.1 | 50.2 | 60.7 | 276.8 | 3.00 | 33.4 | 24.82 |
| vnc-agent | key | vncviewer | 500 | 12.0 | 14.4 | 16.2 | 223.8 | 1.87 | 10.0 | 42.17 |
| vnc-agent | key | remotewm-desktop | 500 | 59.9 | 66.5 | 72.5 | 291.4 | 2.64 | 57.1 | 29.70 |
| vnc-agent | motion | vncviewer | 500 | 12.1 | 14.4 | 16.3 | 221.0 | 1.78 | 10.2 | 37.95 |
| vnc-agent | motion | remotewm-desktop | 500 | 16.5 | 20.0 | 52.8 | 226.1 | 2.26 | 14.0 | 26.44 |
| vnc4k | full | vncviewer | 499 | 350.2 | 439.0 | 467.1 | 717.2 | 2.83 | 402.6 | 69.57 |
| vnc4k | full | remotewm-tiles | 500 | 446.3 | 595.6 | 710.7 | 806.2 | 7.35 | 432.4 | 31.58 |
| vnc4k | key | vncviewer | 500 | 12.3 | 15.2 | 17.6 | 222.3 | 2.03 | 10.2 | 70.02 |
| vnc4k | key | remotewm-tiles | 500 | 44.6 | 75.3 | 168.4 | 263.4 | 2.53 | 41.2 | 29.94 |
| xrdp | anim (drop 0.542, interval p95 45.4) | xfreerdp | 550 | 12.0 | 20.2 | 21.3 | 38.9 | - | - | 17.85 |
| xrdp | anim (drop 0.594, interval p95 61.0) | remotewm-tiles | 487 | 50.5 | 86.1 | 98.2 | 126.1 | - | - | 60.37 |
| xrdp | burst | xfreerdp | 500 | 22.0 | 41.3 | 44.2 | 45.0 | 1.78 | 19.8 | 17.16 |
| xrdp | burst | remotewm-tiles | 491 | 61.2 | 139.5 | 183.6 | 233.3 | 4.54 | 54.4 | 63.58 |
| xrdp | full | xfreerdp | 500 | 125.3 | 147.3 | 166.0 | 226.7 | 1.97 | 122.0 | 24.59 |
| xrdp | full | remotewm-tiles | 500 | 167.1 | 276.3 | 327.0 | 451.5 | 2.63 | 163.0 | 13.19 |
| xrdp | key | xfreerdp | 500 | 11.1 | 39.3 | 44.8 | 52.0 | 1.99 | 8.3 | 25.55 |
| xrdp | key | remotewm-tiles | 500 | 20.6 | 47.9 | 53.7 | 55.1 | 2.24 | 17.9 | 15.43 |
| xrdp | motion | xfreerdp | 499 | 11.3 | 21.3 | 25.8 | 223.9 | 2.08 | 8.3 | 23.25 |
| xrdp | motion | remotewm-tiles | 500 | 20.4 | 23.4 | 24.9 | 28.9 | 2.35 | 18.0 | 14.22 |

#### Profile `wifi-bad` (ms; input = t_recv - t0, display = t1 - t_paint)

| server | scenario | client | n | p50 | p95 | p99 | max | input p50 | display p50 | load |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| vnc | anim (drop 0.000, interval p95 26.9) | vncviewer | 1202 | 10.8 | 19.1 | 31.3 | 51.6 | - | - | 14.65 |
| vnc | anim (drop 0.264, interval p95 31.7) | remotewm-tiles | 887 | 28.4 | 39.3 | 44.9 | 261.5 | - | - | 30.45 |
| vnc | burst | vncviewer | 500 | 19.8 | 29.9 | 49.7 | 67.5 | 5.69 | 14.0 | 15.01 |
| vnc | burst | remotewm-tiles | 500 | 37.8 | 122.2 | 242.3 | 258.5 | 7.13 | 30.1 | 31.45 |
| vnc | full | vncviewer | 166 | 627.0 | 968.5 | 1091.4 | 1280.6 | 13.68 | 1036.7 | 19.11 |
| vnc | full | remotewm-tiles | 492 | 701.9 | 1118.4 | 1421.9 | 1628.9 | 7.02 | 756.2 | 8.74 |
| vnc | key | vncviewer | 500 | 19.4 | 30.9 | 245.9 | 263.3 | 5.45 | 13.8 | 27.23 |
| vnc | key | remotewm-tiles | 500 | 29.6 | 40.7 | 253.5 | 287.0 | 5.66 | 23.7 | 13.77 |
| vnc | motion | vncviewer | 500 | 19.9 | 31.2 | 246.9 | 259.0 | 5.70 | 13.7 | 21.91 |
| vnc | motion | remotewm-tiles | 500 | 29.7 | 40.1 | 127.0 | 269.7 | 5.82 | 24.0 | 11.08 |
| vnc-agent | anim (drop 0.006, interval p95 26.2) | vncviewer | 1193 | 10.7 | 18.6 | 23.6 | 44.1 | - | - | 13.40 |
| vnc-agent | anim (drop 0.217, interval p95 28.7) | remotewm-desktop | 941 | 19.8 | 39.2 | 220.8 | 257.6 | - | - | 11.41 |
| vnc-agent | burst | vncviewer | 500 | 20.8 | 30.4 | 54.5 | 66.3 | 6.14 | 14.2 | 13.84 |
| vnc-agent | burst | remotewm-desktop | 500 | 50.8 | 245.0 | 286.0 | 308.0 | 15.66 | 31.2 | 15.30 |
| vnc-agent | full | vncviewer | 500 | 219.0 | 389.3 | 502.8 | 656.3 | 9.62 | 209.0 | 15.85 |
| vnc-agent | full | remotewm-desktop | 500 | 95.9 | 196.7 | 334.7 | 577.5 | 22.40 | 70.7 | 9.31 |
| vnc-agent | key | vncviewer | 500 | 19.2 | 29.1 | 234.5 | 246.3 | 5.55 | 13.4 | 9.49 |
| vnc-agent | key | remotewm-desktop | 500 | 76.8 | 259.2 | 326.9 | 497.7 | 11.90 | 64.8 | 16.02 |
| vnc-agent | motion | vncviewer | 500 | 20.0 | 29.6 | 241.9 | 261.7 | 5.08 | 13.9 | 18.07 |
| vnc-agent | motion | remotewm-desktop | 500 | 24.3 | 35.5 | 240.6 | 260.0 | 5.84 | 18.0 | 13.63 |
| xrdp | anim (drop 0.550, interval p95 55.7) | xfreerdp | 543 | 24.6 | 41.7 | 64.2 | 715.9 | - | - | 8.09 |
| xrdp | anim (drop 0.560, interval p95 54.1) | remotewm-tiles | 527 | 33.7 | 47.0 | 52.9 | 80.7 | - | - | 10.09 |
| xrdp | burst | xfreerdp | 500 | 33.9 | 56.6 | 64.7 | 75.5 | 6.45 | 27.4 | 9.40 |
| xrdp | burst | remotewm-tiles | 500 | 47.2 | 70.3 | 175.9 | 300.1 | 6.77 | 39.8 | 10.27 |
| xrdp | full | xfreerdp | 444 | 424.5 | 680.8 | 891.6 | 1510.2 | 3.40 | 775.9 | 12.73 |
| xrdp | full | remotewm-tiles | 500 | 445.3 | 849.1 | 977.0 | 1093.9 | 5.60 | 707.9 | 8.52 |
| xrdp | key | xfreerdp | 500 | 22.1 | 50.9 | 239.9 | 264.5 | 5.69 | 15.6 | 27.07 |
| xrdp | key | remotewm-tiles | 500 | 31.5 | 54.1 | 71.0 | 264.5 | 5.64 | 24.8 | 14.75 |
| xrdp | motion | xfreerdp | 499 | 22.5 | 40.6 | 69.2 | 272.0 | 4.94 | 16.5 | 22.36 |
| xrdp | motion | remotewm-tiles | 500 | 34.0 | 52.2 | 263.7 | 321.4 | 6.16 | 27.3 | 11.68 |

#### RemoteWM added latency (RemoteWM minus native client, same server/profile/scenario; ms)

| profile | server | scenario | client | native | native p50 | RemoteWM p50 | **added p50** | native p95 | RemoteWM p95 | **added p95** |
|---|---|---|---|---|---:|---:|---:|---:|---:|---:|
| lan | vnc | anim | remotewm-tiles | vncviewer | 5.9 | 18.7 | **12.7** | 9.4 | 26.9 | **17.5** |
| lan | vnc | burst | remotewm-tiles | vncviewer | 9.8 | 20.1 | **10.4** | 10.0 | 21.4 | **11.4** |
| lan | vnc | full | remotewm-tiles | vncviewer | 37.2 | 48.9 | **11.7** | 39.8 | 54.7 | **14.9** |
| lan | vnc | key | remotewm-tiles | vncviewer | 9.0 | 20.0 | **11.0** | 9.2 | 21.6 | **12.4** |
| lan | vnc | motion | remotewm-tiles | vncviewer | 9.8 | 19.5 | **9.7** | 10.3 | 21.1 | **10.9** |
| lan | vnc-agent | anim | remotewm-desktop | vncviewer | 5.4 | 10.4 | **4.9** | 9.1 | 11.7 | **2.6** |
| lan | vnc-agent | burst | remotewm-desktop | vncviewer | 9.9 | 18.3 | **8.4** | 10.3 | 41.1 | **30.8** |
| lan | vnc-agent | full | remotewm-desktop | vncviewer | 16.0 | 20.2 | **4.2** | 16.9 | 25.3 | **8.4** |
| lan | vnc-agent | key | remotewm-desktop | vncviewer | 9.0 | 52.5 | **43.5** | 9.2 | 56.6 | **47.4** |
| lan | vnc-agent | motion | remotewm-desktop | vncviewer | 9.2 | 11.0 | **1.7** | 9.6 | 12.2 | **2.6** |
| lan | vnc4k | full | remotewm-tiles | vncviewer | 120.9 | 146.7 | **25.8** | 125.9 | 241.8 | **116.0** |
| lan | vnc4k | key | remotewm-tiles | vncviewer | 9.0 | 29.8 | **20.8** | 9.3 | 37.2 | **27.9** |
| lan | xrdp | anim | remotewm-tiles | xfreerdp | 9.2 | 19.6 | **10.3** | 16.4 | 26.9 | **10.5** |
| lan | xrdp | burst | remotewm-tiles | xfreerdp | 19.0 | 29.3 | **10.2** | 38.4 | 48.2 | **9.9** |
| lan | xrdp | full | remotewm-tiles | xfreerdp | 78.2 | 107.9 | **29.7** | 112.1 | 191.7 | **79.6** |
| lan | xrdp | key | remotewm-tiles | xfreerdp | 6.5 | 16.8 | **10.4** | 34.6 | 46.6 | **12.1** |
| lan | xrdp | motion | remotewm-tiles | xfreerdp | 6.1 | 23.1 | **17.1** | 21.0 | 39.1 | **18.1** |
| loopback | vnc | anim | remotewm-tiles | vncviewer | 5.6 | 21.7 | **16.0** | 9.3 | 29.0 | **19.7** |
| loopback | vnc | burst | remotewm-tiles | vncviewer | 9.5 | 20.2 | **10.7** | 9.8 | 23.6 | **13.8** |
| loopback | vnc | full | remotewm-tiles | vncviewer | 27.9 | 46.2 | **18.3** | 33.3 | 53.1 | **19.8** |
| loopback | vnc | key | remotewm-tiles | vncviewer | 8.6 | 19.3 | **10.7** | 8.8 | 21.7 | **12.9** |
| loopback | vnc | motion | remotewm-tiles | vncviewer | 9.4 | 19.3 | **9.9** | 9.9 | 22.2 | **12.3** |
| loopback | vnc-agent | anim | remotewm-desktop | vncviewer | 5.3 | 10.0 | **4.7** | 8.5 | 11.0 | **2.5** |
| loopback | vnc-agent | burst | remotewm-desktop | vncviewer | 9.4 | 19.8 | **10.4** | 9.5 | 26.0 | **16.5** |
| loopback | vnc-agent | full | remotewm-desktop | vncviewer | 13.8 | 18.3 | **4.5** | 15.4 | 22.3 | **7.0** |
| loopback | vnc-agent | key | remotewm-desktop | vncviewer | 8.6 | 52.0 | **43.4** | 8.8 | 57.1 | **48.3** |
| loopback | vnc-agent | motion | remotewm-desktop | vncviewer | 8.9 | 10.6 | **1.7** | 9.3 | 11.8 | **2.4** |
| loopback | vnc4k | full | remotewm-tiles | vncviewer | 93.3 | 147.2 | **53.9** | 227.3 | 194.9 | **-32.5** |
| loopback | vnc4k | key | remotewm-tiles | vncviewer | 8.6 | 84.3 | **75.7** | 8.8 | 185.9 | **177.1** |
| loopback | xrdp | anim | remotewm-tiles | xfreerdp | 9.3 | 17.4 | **8.1** | 17.1 | 26.7 | **9.5** |
| loopback | xrdp | burst | remotewm-tiles | xfreerdp | 18.7 | 29.5 | **10.8** | 36.9 | 48.6 | **11.7** |
| loopback | xrdp | full | remotewm-tiles | xfreerdp | 64.6 | 72.6 | **8.1** | 116.5 | 81.4 | **-35.2** |
| loopback | xrdp | key | remotewm-tiles | xfreerdp | 7.3 | 16.2 | **8.9** | 36.0 | 45.3 | **9.4** |
| loopback | xrdp | motion | remotewm-tiles | xfreerdp | 5.5 | 16.2 | **10.7** | 20.4 | 20.8 | **0.4** |
| wifi-good | vnc | anim | remotewm-tiles | vncviewer | 6.9 | 20.8 | **13.8** | 11.2 | 27.7 | **16.5** |
| wifi-good | vnc | burst | remotewm-tiles | vncviewer | 12.0 | 22.6 | **10.6** | 14.4 | 25.8 | **11.4** |
| wifi-good | vnc | full | remotewm-tiles | vncviewer | 109.2 | 120.3 | **11.1** | 127.7 | 144.4 | **16.7** |
| wifi-good | vnc | key | remotewm-tiles | vncviewer | 11.7 | 22.6 | **10.9** | 13.9 | 26.0 | **12.1** |
| wifi-good | vnc | motion | remotewm-tiles | vncviewer | 12.8 | 22.3 | **9.5** | 15.2 | 25.1 | **10.0** |
| wifi-good | vnc-agent | anim | remotewm-desktop | vncviewer | 6.6 | 15.9 | **9.3** | 11.1 | 28.0 | **16.8** |
| wifi-good | vnc-agent | burst | remotewm-desktop | vncviewer | 12.1 | 25.2 | **13.0** | 14.8 | 90.8 | **75.9** |
| wifi-good | vnc-agent | full | remotewm-desktop | vncviewer | 37.5 | 38.1 | **0.7** | 45.8 | 50.2 | **4.4** |
| wifi-good | vnc-agent | key | remotewm-desktop | vncviewer | 12.0 | 59.9 | **47.8** | 14.4 | 66.5 | **52.1** |
| wifi-good | vnc-agent | motion | remotewm-desktop | vncviewer | 12.1 | 16.5 | **4.4** | 14.4 | 20.0 | **5.6** |
| wifi-good | vnc4k | full | remotewm-tiles | vncviewer | 350.2 | 446.3 | **96.1** | 439.0 | 595.6 | **156.7** |
| wifi-good | vnc4k | key | remotewm-tiles | vncviewer | 12.3 | 44.6 | **32.3** | 15.2 | 75.3 | **60.2** |
| wifi-good | xrdp | anim | remotewm-tiles | xfreerdp | 12.0 | 50.5 | **38.5** | 20.2 | 86.1 | **66.0** |
| wifi-good | xrdp | burst | remotewm-tiles | xfreerdp | 22.0 | 61.2 | **39.2** | 41.3 | 139.5 | **98.2** |
| wifi-good | xrdp | full | remotewm-tiles | xfreerdp | 125.3 | 167.1 | **41.8** | 147.3 | 276.3 | **129.0** |
| wifi-good | xrdp | key | remotewm-tiles | xfreerdp | 11.1 | 20.6 | **9.5** | 39.3 | 47.9 | **8.6** |
| wifi-good | xrdp | motion | remotewm-tiles | xfreerdp | 11.3 | 20.4 | **9.1** | 21.3 | 23.4 | **2.1** |
| wifi-bad | vnc | anim | remotewm-tiles | vncviewer | 10.8 | 28.4 | **17.6** | 19.1 | 39.3 | **20.2** |
| wifi-bad | vnc | burst | remotewm-tiles | vncviewer | 19.8 | 37.8 | **18.0** | 29.9 | 122.2 | **92.3** |
| wifi-bad | vnc | full | remotewm-tiles | vncviewer | 627.0 | 701.9 | **74.9** | 968.5 | 1118.4 | **150.0** |
| wifi-bad | vnc | key | remotewm-tiles | vncviewer | 19.4 | 29.6 | **10.3** | 30.9 | 40.7 | **9.8** |
| wifi-bad | vnc | motion | remotewm-tiles | vncviewer | 19.9 | 29.7 | **9.8** | 31.2 | 40.1 | **8.9** |
| wifi-bad | vnc-agent | anim | remotewm-desktop | vncviewer | 10.7 | 19.8 | **9.1** | 18.6 | 39.2 | **20.6** |
| wifi-bad | vnc-agent | burst | remotewm-desktop | vncviewer | 20.8 | 50.8 | **30.1** | 30.4 | 245.0 | **214.6** |
| wifi-bad | vnc-agent | full | remotewm-desktop | vncviewer | 219.0 | 95.9 | **-123.2** | 389.3 | 196.7 | **-192.6** |
| wifi-bad | vnc-agent | key | remotewm-desktop | vncviewer | 19.2 | 76.8 | **57.6** | 29.1 | 259.2 | **230.1** |
| wifi-bad | vnc-agent | motion | remotewm-desktop | vncviewer | 20.0 | 24.3 | **4.3** | 29.6 | 35.5 | **5.9** |
| wifi-bad | xrdp | anim | remotewm-tiles | xfreerdp | 24.6 | 33.7 | **9.1** | 41.7 | 47.0 | **5.2** |
| wifi-bad | xrdp | burst | remotewm-tiles | xfreerdp | 33.9 | 47.2 | **13.3** | 56.6 | 70.3 | **13.6** |
| wifi-bad | xrdp | full | remotewm-tiles | xfreerdp | 424.5 | 445.3 | **20.8** | 680.8 | 849.1 | **168.3** |
| wifi-bad | xrdp | key | remotewm-tiles | xfreerdp | 22.1 | 31.5 | **9.3** | 50.9 | 54.1 | **3.2** |
| wifi-bad | xrdp | motion | remotewm-tiles | xfreerdp | 22.5 | 34.0 | **11.5** | 40.6 | 52.2 | **11.6** |

<!-- TABLES:END -->
