# Input-to-photon latency: method, baseline and Phase B plan

Status: Phase A (measurement only, no product code changed). Owner: latency stream.
Requirement (user, 2026-12-06): *"We need this to feel as responsive as a local desktop if possible. We need to
contribute effectively no additional latency. LAN is the primary target."*

Reproduce everything with `scripts/latency.sh` (full matrix, about 2 h) or `scripts/latency.sh quick`. Results
are written to `/mnt/data/RemoteWM/latency/<date>/` (`results/summary.csv|json`, `added.csv|json`,
`samples.csv`, PNG charts). The lab is in `tools/latency-lab/`.

## Headline (LAN profile, 1080p, p50 / p95, ms)

Run `2026-12-06_1208`, RWS at commit `80e3733` (clean archive), 500 samples per input cell, 20 s (1200 frames)
per animation cell. "Added" = RWS minus the native client of the same server, profile and scenario.

| Scenario | local (no remoting) | native client | RWS | **RWS added** |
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

1. **RWS adds about 10-11 ms at p50 to every update on a LAN**, for VNC and RDP alike, independent of the
   network profile (the same +10-11 ms on loopback). Native clients add 0.2-0.3 ms of their own between the
   last byte of an update arriving and the pixels being on screen; RWS takes 11-13 ms for the same step. The
   input direction is fine: RWS's input path is 0.3 ms slower than the native client's (three processes, two
   Unix sockets), which is noise at this scale.
2. **Almost all of it is in rws-shell**, between receiving `FrameReady` and the frame reaching the X server:
   12.8 ms p50. Worker decode plus the core relay costs 0.5 ms (VNC); the RDP worker needs ~5 ms (below).
3. **Desktop mode key echo costs +43 ms** because of a Nagle/delayed-ACK stall on the agent connection
   (`TCP_NODELAY` is not set on either end): the frame's first bytes leave immediately, the rest 41.6 ms later.
   Pointer motion and animation in desktop mode, whose frames fit one write, are close to native.
4. **The pointer is invisible in tiles mode.** RWS hides the local cursor over a tile (`Qt.BlankCursor`) and
   draws an overlay only at server-reported positions, which VNC never sends and RDP only sends on warps; the
   servers stop drawing the cursor into the framebuffer because RWS advertises cursor support. Native clients
   set the remote cursor shape as the local cursor (zero latency). This is a functional bug as much as a
   latency one; the perceived pointer latency of RWS is undefined today (there is nothing to see move).
5. **4K and large updates scale badly** (+21 ms on a 4K key echo, +26 ms p50 / +116 ms p95 on 4K full-screen
   changes): rws-shell re-creates and uploads the whole frame as a new texture on every update.

Native VNC itself spends 8.3 ms inside the TigerVNC 1.15 server between the probe's paint and the first byte of
the update (its update scheduling), identical for vncviewer and RWS. xrdp (xorgxrdp) is bimodal: 4.5 ms p50 but
~27 ms at p95, and it caps animation at about 25 fps for every client.

![Latency by client, LAN](latency-bars-lan.png)
![Key echo CDF, LAN](latency-cdf-key-lan.png)

## Where the time goes (hop attribution)

`tools/latency-lab/trace.sh` repeats a cell with tcpdump on `lo` (when the update leaves the server and arrives)
and strace on worker, core and shell (CLOCK_REALTIME stamps converted to CLOCK_MONOTONIC). 150 key-echo samples
per client, LAN profile, results in `/mnt/data/RemoteWM/latency/trace-20261206/`.

VNC key echo (p50 / p95, ms):

| Stage | vncviewer | RWS tiles |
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

| rws-shell configuration | key p50 | key p95 | anim p50 |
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
render loop *will* wait for vsync (and frame callbacks), so expect an additional 0-16.7 ms quantisation for RWS
that a native X11 client drawing with `XPutImage` does not pay, unless the presentation path is changed (Phase B
item 1).

RDP (xrdp) key echo: xfreerdp needs 0.29 ms from the last byte to the screen. RWS needs 5.1 ms (p95 10.6) from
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
  (`kLocalFpsCap = 60`, `libs/session/include/rws/session/policy.h:35`). ContinuousUpdates and Fence are not
  supported (`session.cpp:234-237, 1294-1310`). At idle this costs nothing (a request is outstanding when the key
  arrives); under animation it adds up to 1 RTT + 16.7 ms per frame and is why RWS drops 4 % of 60 fps frames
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
* RDP: GFX enabled, AVC off by default (`workers/rdp/engine/include/rws/rdp/types.h:101-102`), RemoteFX and
  NSCodec on, `CONNECTION_TYPE_LAN`; channels forced synchronous (`settings_apply.cpp:62-63`); `EndPaint` copies
  invalid rects from the GDI primary buffer into the ring (`workers/rdp/engine/src/engine.cpp:617-657`).
  `target_fps` is not applied to RDP.
* Seamless agent: frames only while the output buffer is empty and < 3 `sync` unacknowledged
  (`libs/seamless/include/rws/seamless/protocol.h:213`); focused window streams at the `Interactive` tier,
  60 fps, paced as `lastSent + 1000/fps` (`tools/seamless-agent/capture.cpp:255-262`), so the first update after
  idle goes out at once; zlib level 1 per rect. **No `TCP_NODELAY`** on the agent's accepted sockets
  (`tools/seamless-agent/main.cpp:414`) or `AgentClient`'s connection (`libs/seamless/src/agent_client.cpp:421`);
  the agent writes a frame as several `write()`s. Input injection syncs with a round trip per key/button and
  polls focus changes with `usleep(8000)` (`tools/seamless-agent/input.cpp:47-66,52-59,319-322`).
* Cursor: `Tile.qml:54` sets `Qt.BlankCursor` over a remote that owns input; the overlay
  (`remote_surface_item.cpp:268`) needs `m_cursor.visible`, set only from server position reports; the VNC worker
  sends the shape but never a position (`workers/vnc/worker/main.cpp:233-259`), the RDP worker a position only on
  server warps (`workers/rdp/worker/main.cpp:544-553`), desktop mode ignores the agent's cursor shape
  (`core_backend.cpp:733`). Measured: the client display's cursor over an RWS tile is a 16x16 fully transparent
  image; the remote cursor never appears in RWS's pixels.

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

Expected outcome of items 1-4 on the LAN key echo: RWS ≈ native + 1-2 ms on Xvfb (13.1 ms measured with the two
environment changes alone, versus 9.0 ms native), and pointer latency equal to native. Item 5 then decides
whether RWS keeps that on a real compositor. Item 2 alone fixes desktop mode typing.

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
* **Repeats.** Noisy cells were re-run (`/mnt/data/RemoteWM/latency/repeat-4k`, `repeat-lan`). The LAN VNC key
  echo reproduced within 0.6 ms (RWS 19.5 vs 20.0, vncviewer 9.3 vs 9.0) and the 4K key echo within 1.7 ms
  (31.5 vs 29.8); the matrix's loopback 4K key cell (84 ms p50) did not reproduce (30.0 ms on repeat, taken
  while the host load average was ~25) and is treated as an outlier. A LAN repeat taken while other jobs
  pushed the host load average to 40-70 shows that **RWS degrades much more under CPU contention than the
  native clients**: xrdp key echo RWS 38.1 ms p50 vs xfreerdp 8.5 ms (normally 16.8 vs 6.5), VNC animation
  28.3 vs 5.9 ms (normally 18.7 vs 5.9). RWS has more runnable threads per frame (worker, core, shell GUI and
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
