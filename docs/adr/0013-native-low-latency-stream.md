# ADR 0013: RemoteWM native low-latency stream for hosts running `remotewm-host`

Status: accepted, integrated (2026-12-06; see "As built (integration)" at the end). Builds on ADR 0011 (tiers).
Measured by the latency lab (`docs/performance/latency.md`).

## Context

The user's experience, and the general one, is that RDP and VNC never feel as responsive as a local desktop:
neither was designed with input-to-photon latency as the primary target. Typical causes: one round trip per
frame (VNC FramebufferUpdateRequest), server-side batching and frame timers, codecs and encoders configured for
bandwidth rather than delay (B-frames, look-ahead, rate-control buffers), TCP head-of-line blocking and Nagle,
remote-drawn cursors, and client-side buffering before present. Game-streaming systems (the Moonlight/GameStream
family, Parsec) show that a LAN desktop can be streamed with roughly one display frame of added delay.

RDP/VNC stay the agentless path (ADR 0011 tier 0); their latency is bounded by servers we do not control. Where
`remotewm-host` is installed we control both ends and can do much better.

## Decision

`remotewm-host` (tier 1) offers a **RemoteWM stream** — a new display/input transport, selected automatically when
available, with RDP/VNC kept as fallback:

1. **Capture**, damage-driven (no change ⇒ no frame), at the display's refresh: Linux X11 XShm/XDamage first,
   then PipeWire/xdg-desktop-portal on Wayland; Windows DXGI Desktop Duplication (Windows.Graphics.Capture for
   per-window); macOS ScreenCaptureKit. Capture timestamps from the OS where available.
2. **Encode for delay, not bandwidth**: hardware H.264/HEVC/AV1 (VAAPI/AMF/NVENC/QSV/VideoToolbox, Media
   Foundation on Windows), one frame in flight, no B-frames, no look-ahead, low-delay rate control with a small VBV,
   periodic intra refresh instead of keyframes, slices emitted as soon as they are encoded. On a LAN, prefer
   quality: high bitrate ceilings, 4:4:4 where hardware allows (text), or a lossless/near-lossless mode for static
   regions. Software fallback without GPL code (e.g. OpenH264 or our own simple codec for screen content).
3. **Transport**: UDP, frames sliced into packets with forward error correction sized from measured loss, NACK
   retransmission only when RTT allows it within the frame deadline, no jitter buffer (decode and present as soon
   as a frame is complete; late frames are dropped, never queued), pacing to avoid bursts. Encrypted and
   authenticated with an AEAD (libsodium) keyed per session over the existing companion mTLS control channel; no
   unauthenticated packet is processed. Optional TCP/TLS fallback through the companion tunnel when UDP is blocked.
4. **Input** travels the other way on the same session: timestamped, sequence-numbered, sent immediately, made
   reliable by redundancy (each packet repeats unacknowledged key events) rather than retransmit timers; injected
   on the host as raw input (SendInput / uinput / CGEvent). Key repeat is generated locally on the host from
   press/release, not by the client.
5. **Cursor is local**: cursor shape and position travel as metadata; the controller draws the cursor itself so
   pointer motion has zero network latency. Absolute pointer in desktop use; relative mode for games/3D.
6. **Client path**: hardware decode (VAAPI/D3D11VA/VideoToolbox) with zero-copy import into the shell's scene
   graph (dmabuf/EGLImage on Linux), presenting on the next vsync or immediately when the compositor allows
   tearing for a fullscreen surface. The decoder runs in a sandboxed `remotewm-stream-worker` like the other workers.
7. **Per-window streams** (Desktop mode, ADR 0010) use the same pipeline per window, replacing zlib bitmaps.
8. **Measured, not assumed**: every frame carries capture, encode-done, send, receive, decode-done and present
   timestamps; RemoteWM shows live end-to-end latency per session, and CI holds a latency budget.

## Amendment (2026-12-06): QUIC as the session transport

Evaluate QUIC (RFC 9000) with the unreliable DATAGRAM extension (RFC 9221) as the transport instead of a
bespoke UDP protocol, and prefer it unless the prototype shows a latency cost on LAN:

- **Video** in QUIC DATAGRAM frames (unreliable, no retransmission delay, app-level FEC unchanged) — or one
  short-lived unidirectional stream per frame that is reset when the frame is stale; measure both.
- **Input, cursor, control, clipboard and file transfer (ADR 0012) as separate reliable streams**: no
  head-of-line blocking between them, so a large file transfer never delays a keystroke, and one connection
  replaces the companion's TCP tunnels for tier 1 hosts.
- **Security for free**: TLS 1.3 inside QUIC with mutual authentication using the companion's pinned
  certificates — no custom key exchange or AEAD session layer to get wrong.
- Connection migration (Wi-Fi/Ethernet changes, laptop dock/undock) without reconnecting; 0-RTT/1-RTT resume.
- Watch-outs to measure: congestion control and pacing can delay large keyframe bursts on a fast LAN (tune the
  controller and initial window, or use intra refresh so there are no keyframe bursts); userspace crypto CPU cost
  at multi-hundred-Mbit rates (GSO/GRO); library maturity of DATAGRAM support.
- Library candidates, all permissively licensed: msquic (MIT; Windows, Linux, macOS; DATAGRAM support; Schannel
  on Windows), ngtcp2 + nghttp3-free use (MIT; with OpenSSL 3.5+ or another TLS backend), picoquic (MIT),
  lsquic (MIT). OpenSSL's own QUIC stack is not suitable while it lacks DATAGRAM support.

The bespoke UDP design above becomes the fallback the prototype is compared against.

## Licensing

No GPL code is linked into shipping targets (repository rule). FFmpeg may only be used as an LGPL-only build;
libva (MIT), OpenH264 (BSD), libsodium (ISC) are fine. Sunshine/Moonlight code (GPL) is not used; their published
behaviour may inform the design.

## Consequences

- A third display protocol to maintain, and a new network-facing attack surface (UDP parser) — fuzzing and a
  security review are required before it is enabled by default.
- Agentless endpoints keep RDP/VNC latency; the UI shows which transport a session uses and why.

## Prototype results (2026-12-06)

Prototype: `libs/stream` (wire format of record: `libs/stream/README.md`), `workers/stream` (`remotewm-stream-worker`,
`remotewm-stream-bench`), `tools/stream-host` (`remotewm-stream-host` Linux sender, `remotewm-stream-probe`, codec/transport
micro-benchmarks, `lab/`). Pipeline as built: X11 XDamage → XShm readback of the damaged rectangles only → encoder
(lossless 64×64 tiles with zstd -1 or LZ4, 4 threads; or H.264/HEVC/AV1 on VAAPI through an LGPL-only FFmpeg 8.0.1
build; or OpenH264) → Reed–Solomon packetiser → transport (bespoke UDP + AEAD, or QUIC/ngtcp2 with DATAGRAM video)
→ reassembler (FEC, NACK, no jitter buffer) → decoder → sealed-memfd frame ring, i.e. exactly where the RDP/VNC
workers deliver. Input returns on the same session (sequence-numbered, redundant until acked, XTest on the
sender); the cursor is metadata and drawn locally.

### Method

`tools/stream-host/lab/matrix.sh`: two containers on a private bridge — the *sender* runs one TigerVNC `Xvnc`
(the X server for everything), `freerdp-shadow-cli` (RDP, NLA) and `remotewm-stream-host` on that same display, plus
`remotewm-stream-probe`; the *client* runs `remotewm-stream-bench`, which plays remotewm-core for each worker binary
(`remotewm-stream-worker`, `remotewm-vnc-worker`, `remotewm-rdp-worker`: hello/token, `Connect`, one-shot credential,
memfd ring) and measures from handing an `InputEnvelope` to the worker until the first ring frame that shows the
probe's reaction (5 scenarios: key echo, remote-rendered pointer feedback, full-screen repaint, 60 fps full-screen
scroll, 40-key typing burst at 67 keys/s; 60 samples, randomised 150–250 ms gaps). Same app, same X server, same
hand-off point for every protocol. The shell's own upload/present (≤ 1 refresh, equal for all protocols) is not
included; the latency lab (`docs/performance/latency.md`) measures it. netem profiles are the latency lab's
(`lan` 0.2 ± 0.05 ms one-way, 1 Gbit/s; `wifi-good` 1.5 ± 1 ms, 0.1 % loss, 300 Mbit/s; `wifi-bad` 5 ± 4 ms,
1 % loss, 50 Mbit/s), applied to each container's egress. CLOCK_MONOTONIC is shared (`timens_offsets` zero;
host stamps bracket container stamps). **The host was shared with other agents and VMs: 1-min load 9–80 during
the runs** (recorded per cell). The LAN cells were run twice; H.264 cells moved by up to ±8 ms with load, tile
cells by < 0.5 ms at p50. Raw data: `/mnt/data/RemoteWM/stream/results/{full-1080p,lan-rep2,lossy-rep2,lan-4k}`
(`results.jsonl`, per-frame `timing-*.jsonl`).

### LAN, 1920×1080 (primary target) — latency ms p50 / p95 (timeouts)

| | key echo | pointer feedback | full-screen change | typing burst | 60 fps scroll (per frame) | fps | Mbit/s (scroll) | CPU % worker / sender (scroll) |
|---|---|---|---|---|---|---|---|---|
| **stream udp, tiles-zstd** | **1.4 / 2.0** | **1.3 / 3.1** | **8.8 / 14.1** | **1.0 / 1.7** | **10.0 / 12.3** | 57–63 | 128 | 53 / 91 |
| stream quic, tiles-zstd (CUBIC) | 1.2 / 2.3 | 1.3 / 2.7 | 9.2 / 16.5 | 1.2 / 2.5 | 10.4 / 12.0 | 62 | 126 | 57 / 94 |
| stream quic BBR, tiles-zstd | 1.2 / 1.6 | 1.4 / 1.9 | 9.3 / 14.4 | 1.1 / 1.3 | 10.6 / 16.5 | 63 | 128 | 57 / 98 |
| stream quic stream-per-frame, tiles-zstd | 1.4 / 4.9 | 1.2 / 3.3 | 9.4 / 14.2 | 1.1 / 2.0 | 10.0 / 11.1 | 62 | 126 | 58 / 91 |
| stream udp, tiles-lz4 | 1.1 / 1.5 | 1.3 / 6.9 | 18.5 / 28.5 | 2.9 / 5.2 | 20.5 / 34.3 | 50 | 344 | 47 / 88 |
| stream udp, H.264 VAAPI (CPU copies) | 13.2 / 17.0 | 14.5 / 20.9 | 16.7 / 35.7 | 11.9 / 14.7 | 13.0 / 20.4 | 63 | 12 | 46 / 37 |
| stream quic, H.264 VAAPI | 12.5 / 24.0 | 12.6 / 17.9 | 17.0 / 34.6 | 10.9 / 14.8 | 12.9 / 15.5 | 63 | 13 | 50 / 39 |
| stream udp, H.264 OpenH264 (software) | 10.4 / 18.3 | 9.1 / 13.5 | 38.8 / 49.5 | 8.6 / 10.1 | 20.9 / 36.7 | 63 | 32 | 65 / 104 |
| VNC (Xvnc → remotewm-vnc-worker) | 9.2 / 10.1 | 9.3 / 10.5 | 17.7 / 20.2 | 10.6 / 15.9 | 14.8 / 19.5 | 60 | 21 | 24 / 54 |
| RDP (freerdp-shadow → remotewm-rdp-worker) | 32.5 / 43.9 | 31.1 / 46.4 | 43.3 / 55.2 | 35.4 / 51.6 | 35.5 / 47.9 | 34 | 232 | 169 / 204 |

Context from the latency lab on the same host (its harness includes the client's own drawing): local desktop key
echo 0.12 ms; native `vncviewer` 9.0 ms; native `xfreerdp3` against xrdp 6.5 ms (p95 34.6); RemoteWM shell + core +
VNC worker 20.0 ms. Loopback (no netem) moves every stream tile cell down by ~0.3–0.4 ms (key echo 0.8 ms).

**Reading.** On a LAN the stream with lossless tiles answers a keystroke in ~1.2 ms (p95 ≤ 2.3 ms): ~7× faster
than VNC and ~25× faster than the RDP shadow server, with pixel-exact text. Of those ~1.2 ms, ~0.6 ms is the
whole capture→encode→network→decode→ring pipeline (table below), ~0.4 ms the two netem hops, the rest the probe and
input injection — i.e. RemoteWM's own contribution is a fraction of a millisecond. Full-screen changes and
sustained full-screen motion are bandwidth/CPU bound (~9–10 ms; a lossless 1080p text page is ~145–240 KB). The
hardware video path is *slower* for interaction in this prototype (12–13 ms) because of CPU copies and VCN's
~4 ms per-frame encode, but uses 10× less bandwidth.

### 3840×2160, LAN — p50 / p95 ms

| | key echo | pointer | full screen | typing | 60 fps scroll | fps | Mbit/s |
|---|---|---|---|---|---|---|---|
| stream udp tiles-zstd | 1.2 / 2.6 | 1.4 / 4.7 | 40.9 / 106.5 | 1.4 / 3.8 | 59.6 / 69.9 | 36 | 341 |
| stream quic tiles-zstd | 1.3 / 2.7 | 1.3 / 9.7 | 33.8 / 42.3 | 1.2 / 1.8 | 49.7 / 58.1 | 46 | 425 |
| stream udp H.264 VAAPI | 39.0 / 58.8 | 33.2 / 48.8 | 42.7 / 113.9 | 40.8 / 50.2 | 56.9 / 142.9 | 52 | 37 |
| VNC | 9.2 / 10.1 | 9.3 / 10.2 | 46.6 / 52.7 | 11.0 / 16.5 | 47.0 / 56.0 | 23 | 33 |
| RDP shadow | 139 / 193 | 138 / 188 | 199 / 279 | 493 / 1015 | 164 / 183 | 23 | 626 |

At 4K small damage stays at ~1.2 ms; full-screen motion becomes CPU- and bandwidth-bound for lossless tiles
(36–46 fps at 340–425 Mbit/s, 1.7–2 cores on each side) — the case for the hybrid codec below.

### Lossy profiles, 1080p — p50 / p95 ms (timeouts)

| | key echo | pointer | full screen | typing | 60 fps scroll | fps | Mbit/s |
|---|---|---|---|---|---|---|---|
| **wifi-good** udp tiles-zstd | 4.9 / 7.8 | 5.1 / 8.7 | 20.0 / 26.0 | 5.0 / 6.8 | 22.8 / 29.2 | 62 | 133 |
| wifi-good udp H.264 VAAPI | 18.9 / 26.4 | 20.4 / 28.7 | 23.5 / 57.8 | 17.9 / 21.1 | 15.9 / 20.0 | 61 | 14 |
| wifi-good quic tiles-zstd (CUBIC) | 5.0 / 7.2 | 5.3 / 8.4 | 31.0 / 222 | 8.5 / 73.7 (1) | 50.7 / 91.5 | 27 | 70 |
| wifi-good quic BBR tiles-zstd | 4.8 / 7.9 | 5.6 / 8.5 | 24.7 / 128 (6) | 82 / 153 | stalled | 0 | 9 |
| wifi-good VNC | 12.1 / 15.0 | 13.3 / 17.0 | 30.0 / 33.6 | 14.0 / 20.5 | 30.5 / 38.8 | 37 | 13 |
| wifi-good RDP | 53 / 113 | 65 / 124 | 174 / 254 | 57 / 91 | 103 / 131 | 16 | 111 |
| **wifi-bad** udp tiles-zstd | 15.6 / 25.4 | 17.2 / 25.4 | 67.4 / 90.5 | 16.7 / 21.6 | 77 / 133 | 19 | 46 |
| wifi-bad udp H.264 VAAPI | 43.0 / 67.0 | 46.8 / 60.9 | 69.1 / 93.4 | 46.6 / 56.0 | 52 / 94 | 37 | 24 |
| wifi-bad udp H.264 OpenH264 | 27.1 / 44.5 | 26.0 / 38.3 | 101 / 147 | 23.7 / 41.1 | 48 / 132 | 41 | 26 |
| wifi-bad quic tiles-zstd (CUBIC) | 90 / 870 (3) | 19.5 / 38.7 | 321 / 1858 (16) | 220 / 416 | stalled | 0 | 7 |
| wifi-bad quic BBR tiles-zstd | 15.5 / 24.6 | 18.6 / 26.3 | (29 of 30 timed out) | 182 / 386 | stalled | 0 | 3 |
| wifi-bad VNC | 20.5 / 27.5 | 19.9 / 44.3 | 63.8 / 90.5 | 23.0 / 229 | 50 / 68 | 17 | 6 |
| wifi-bad RDP | 49 / 71 | 60 / 78 | 429 / 772 | 552 / 816 | 898 / 952 | 3 | 22 |

The bespoke transport (rate configured per profile: 900 / 280 / 45 Mbit/s, FEC sized from measured loss, NACK
repair) degrades gracefully and stays ahead of VNC and far ahead of RDP. **QUIC with ngtcp2's standard congestion
controllers collapses under netem's independent random loss**: CUBIC/Reno/BBRv2 read 0.1–1 % random loss as
congestion, the window shrinks to a few packets, large video frames cannot be delivered within any useful deadline
and the reliable input stream waits for window behind them. Mitigations already in the prototype (video dropped
when queued > max(60 ms, 3 RTT) or two frames stale; one packet of window reserved for control) fix key echo with
BBR but not large frames. (netem's i.i.d. loss is harsher than real Wi-Fi, where the MAC retransmits and loss shows
up mostly as jitter; still, the failure mode is real.)

### Transport costs (loopback, `remotewm-stream-transport-bench`, 1 GB of 1176-byte video fragments)

| | sender CPU-s / GB | receiver CPU-s / GB | 600 KB burst after 200 ms idle |
|---|---|---|---|
| bespoke UDP, AES-256-GCM, unpaced | 1.91 | 1.69 | 1.35 ms |
| bespoke UDP, paced 900 Mbit/s | 2.73 | 2.09 | 5.36 ms (the pace) |
| QUIC DATAGRAM, CUBIC | 1.84 | 1.55 | 2.48 ms |
| QUIC DATAGRAM, BBRv2 | 1.89 | 1.59 | 2.48 ms |
| QUIC DATAGRAM, Reno | 1.86 | 1.58 | 2.01 ms |

At 1 Gbit/s that is ≈ 0.25 of a core per side for either transport — userspace QUIC crypto costs no more than our
own AEAD loop (both without GSO/GRO). After idle, QUIC's window restart costs ~1 ms on a 600 KB keyframe-sized
burst on loopback; on the LAN cells the full-screen change was within noise of the bespoke transport (9.2 vs 8.8 ms
p50). Stream-per-frame QUIC video worked but adds tail latency (key echo p95 4.9 ms) and failed on the lossy
profiles (retransmitted stale data); DATAGRAM + app FEC is the better mapping.

### Where the remaining milliseconds go (LAN, 1080p, udp + tiles-zstd; per-frame medians from the timing log)

| stage | small damage (key/typing, ~1.9 KB) | full-screen frame (~240 KB) | H.264 VAAPI small frame (~13 KB) |
|---|---|---|---|
| damage seen → pixels read back (XShm) | 0.13 | 1.34 | 0.96 |
| encode | 0.10 | 2.98 | 5.78 (BGRX→NV12 ~1–2, upload ~1, VCN ~4) |
| queue → first datagram | 0.02 | 0.13 | 0.03 |
| first → last datagram (pacing) | 0.01 | 1.90 | 0.04 |
| last datagram → frame complete (wire + netem) | 0.28 | 0.48 | 0.36 |
| reassembly → decode start | 0.02 | 0.52 | 0.01 |
| decode (+ readback + NV12→BGRX for video) | 0.06 | 1.83 | 4.82 |
| publish into the ring | 0.003 | 0.009 | 0.002 |
| **damage → published** | **0.62** | **9.2** | **12.1** |

Per codec on this machine (`remotewm-stream-codec-bench`, 1080p, ms/frame, loaded host): tiles-zstd full repaint
145 KB, encode 2.9, decode 1.8; VCN H.264 encode ≈ 4 ms regardless of the VA quality preset; hardware decode +
`vaGetImage`/derive readback 3–4.5 ms on the APU; colour conversions 1–2 ms each with 4 threads. AV1 VAAPI works
(encoder pads to 64 lines; decoder crops). Zero-copy at both ends would remove ≈ 5 ms of the H.264 path; VCN's
~4 ms encode + ~1–2 ms decode would remain.

### Recommendation

1. **Session: QUIC** (ngtcp2 MIT + OpenSSL 3.5; TLS 1.3 with the companion's pinned certificates; reliable
   streams for input, cursor, config, clipboard and files; connection migration). On the LAN it measured equal to
   the bespoke transport (key echo 1.2 vs 1.4 ms, full screen 9.2 vs 8.8 ms, same CPU per GB), and it removes the
   hand-rolled handshake from the attack surface.
2. **Video: DATAGRAM + app-level FEC/NACK** (not stream-per-frame), **but not under QUIC's loss-based congestion
   control as shipped.** On the lossy profiles ngtcp2's CUBIC/BBRv2 throttled video to a standstill while the
   bespoke flow (configured rate + FEC) kept working. Before enabling the stream on Wi-Fi either
   (a) give ngtcp2 an application-controlled rate for DATAGRAMs (pluggable CC upstream, or a loss-tolerant
   controller) driven by an app-level delay-based estimator (GCC/SCReAM-style, from the per-fragment send/receive
   timestamps the wire format already carries), or
   (b) carry video on the bespoke AEAD UDP flow — which already exists, is fuzzed and measured — keyed from the
   QUIC connection (`SSL_export_keying_material("EXPORTER-remotewm-stream-video", ...)`), with the same app-level rate
   controller, while everything else stays on QUIC. (b) is the low-risk path; (a) is cleaner if upstream accepts it.
   msquic (MIT) was not evaluated: it is not packaged here and needs its own TLS build; ngtcp2 was packaged and
   built cleanly against the system OpenSSL 3.5. msquic's DATAGRAM path is also under CUBIC/BBR, so the same
   question would apply.
3. **Codec: hybrid, lossless tiles first.** Interaction is small damage, where lossless zstd tiles give ~1 ms and
   exact text; LZ4 is faster per tile but its 2–3× larger output costs more on a 1 Gbit/s link than it saves. Hand
   regions with sustained large motion (scrolling, video, 4K full-screen changes) and low-bandwidth links to
   hardware video, and refine them losslessly with tiles when they stop moving. The envelope already carries the
   codec per frame; the next step is an encoder-side selector plus a `refFrameId` in the envelope so tile and
   video frames interleave without breaking the video reference chain.
4. **Zero copy** before hardware video is used for interaction (design below), and libva directly (instead of
   FFmpeg's wrapper) for rolling intra refresh and slice-level output.

**What the numbers mean for the requirement.** On a LAN the stream adds well under a millisecond of its own
(~0.6 ms damage→ring for typing-sized updates, of which ~0.3 ms is the wire); key echo p95 ≤ 2.3 ms against
VNC's 9–10 ms and RDP's 30–45 ms. The shell's present (≤ 1 refresh) is now the dominant term and is the same for
every protocol — that is where the next milliseconds are (latency lab Phase B).

### Integration plan

**Core (owned elsewhere; exact patch in `workers/stream/README.md` "Core integration").** `PROTOCOL_REMOTEWM_STREAM = 4`
in `common.proto` (the worker already sends 4); launcher maps it to `remotewm-stream-worker`; `Connect` gets the
endpoint's stream port and companion pin, `stream.transport=quic`, the controller's companion client identity;
for the bespoke transport core answers `AuthenticationRequested(PASSWORD)` with a TLS-exporter-derived session key
over the one-shot descriptor. Fallback to the endpoint's RDP/VNC profile when the stream fails to connect.

**remotewm-host (hosts/, owned elsewhere).** Move `tools/stream-host` behind the remotewm-host backend interface as three
pluggable pieces — capture, encoder, transport+session (the last is platform-independent `libs/stream`):

| OS | Capture | Encode (hardware / software) | Input |
|---|---|---|---|
| Linux X11 | XDamage + XShm (prototype), DRI3/`xcb_present` dmabuf later | VAAPI via LGPL FFmpeg (or libva directly for intra refresh + slices); tiles; OpenH264 | XTest (prototype), uinput for raw input |
| Linux Wayland | PipeWire ScreenCast via xdg-desktop-portal (dmabuf, damage via `SPA_META_VideoDamage`) | same | libei / RemoteDesktop portal |
| Windows | DXGI Desktop Duplication (dirty + move rects, GPU texture), Windows.Graphics.Capture per window | Media Foundation / AMF / NVENC / QSV on the captured texture; tiles | SendInput |
| macOS | ScreenCaptureKit (IOSurface, dirty rects) | VideoToolbox (low-latency mode); tiles | CGEvent |

The companion advertises the stream capability and port, arms a session on request (authorised by the
controller's enrolled certificate and a new `stream` scope) and hands the stream process the session key /
certificate; nothing new is exposed unauthenticated (QUIC requires the pinned client certificate before any
application data; the bespoke transport drops every datagram that fails AEAD before parsing).

**Shell zero-copy (owned elsewhere).** Today the worker reads the decoded VAAPI surface back and converts to BGRX
in the ring (measured above). Design for the shell:
1. Worker: `vaExportSurfaceHandle(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, READ_ONLY | SEPARATE_LAYERS)` for each
   decoded surface; announce a small pool (3–4 surfaces) once with a new `FrameSurfaceCreated` variant carrying
   the dmabuf fds (≤ 4 per message: one message per surface, 2 planes each), DRM fourcc (NV12) and modifier; per
   frame `FrameReady.buffer_index` names the surface. Surfaces are recycled only after the shell's release
   (the existing control-page acknowledgement, or a sync-file fence passed back).
2. Core: relays the descriptors like the memfd ring today (validates count/type: `checkDmabuf`, no mapping).
3. Shell: imports each plane with `EGL_EXT_image_dma_buf_import(_modifiers)` into a `QSGTexture` (Qt RHI on GL:
   `QNativeInterface::QSGOpenGLTexture::fromNative`; Vulkan: `VK_EXT_external_memory_dma_buf`), samples NV12 with
   a BT.709 limited-range shader in the tile's material; no CPU touches the pixels. The tile codec keeps the
   memfd ring (CPU-produced pixels).
4. Present on the next vsync, or immediately with tearing allowed for a fullscreen tile.

### Security notes

* Every datagram is authenticated before parsing (bespoke: AEAD with a 1024-packet replay window; QUIC: TLS 1.3).
  Pre-auth surface of the bespoke transport: a fixed 1200-byte hello whose keyed BLAKE2b MAC is checked before
  any field is used; replies are smaller than requests (no amplification); replayed hellos are refused; a new
  hello cannot displace a live session (1 s quiet rule).
* Post-auth parsers are strict and mutation-tested (`remotewm_stream_fuzz_smoke_tests`, 20 000 mutations, clean under
  ASan + UBSan; the libFuzzer target `remotewm_stream_fuzzer` exists but could not be linked in the dev image, which lacks
  clang's compiler-rt — a real fuzzing campaign is still to do):
  exact lengths, caps on every count, frame ≤ 24 MiB, ≤ 8 in-flight frames, tile decoders decompress into
  exact-size buffers (LZ4 `decompress_safe`, zstd with exact capacity). A peer that is authenticated but hostile
  can still make the worker decode attacker-chosen H.264/HEVC — the decoder runs in the sandboxed worker
  (ADR 0002) and FFmpeg's decoders are the attack surface there, as for any video client.
* Keys: PSK / private keys are 0600 files under `/mnt/data/RemoteWM/stream/keys` in the prototype (never argv);
  the worker accepts the session secret only over the one-shot credential descriptor (inline secrets refused).
  Ephemeral X25519 gives the bespoke transport forward secrecy; QUIC has TLS 1.3's.
* Not done: security review, fuzzing campaigns beyond the smoke run, DoS limits on hello rate, key rotation for
  very long sessions (AEAD counter is 64-bit; no practical wrap), QUIC connection migration policy.

## As built (integration, 2026-12-06)

The prototype became a connection type of RemoteWM. What exists, how it is keyed, and where it departs from the
decision above.

### Shape

```
remotewm-core ──(1) start_stream, scope `stream`, on a fresh pinned mTLS connection──► companion (remotewm-companion / remotewm-host)
   │            both ends: PSK = TLS-Exporter("EXPORTER-remotewm-stream-v1", ctx = session id, 32)        │ (2) sender with the PSK
   │ (3) Connect{companion host, UDP port}, PSK over the one-shot descriptor                         ▼     (fd 3 / memory)
remotewm-stream-worker ◄════ bespoke AEAD UDP (X25519 + PSK handshake, AES-GCM/ChaCha20) ════► remotewm-stream-host (X11) / DXGI (remotewm-host)
   │ sealed-memfd ring, FrameReady, CursorChanged (local cursor)
remotewm-shell (unchanged except the transport label)
```

* **Protocol**: `PROTOCOL_REMOTEWM_STREAM = 4`; core's launcher runs `remotewm-stream-worker` (same argv / token / hello /
  one-shot-credential contract as the RDP/VNC workers). The worker publishes frames into the ordinary ring and
  `CursorChanged` (shape, hidden) for the shell's local cursor (`RemoteSurface.localCursor`,
  `ShmFrameSource::setCursorHidden/Default`): the shell needed no stream-specific code path, only a label.
* **Selection (decision 1)**: an endpoint whose companion granted this controller scope `stream` shows its
  desktop through the stream, unless its profile says `stream=off` (or `desktop_session=off`). For a tier-1
  Windows host with an RDP profile this means a console desktop **and** the remotewm-host windows, instead of the
  windows only (the stream mirrors the console; no RDP login takes it over).
* **Fallback**: anything that fails before the stream is up (companion refusal or timeout, sender start,
  handshake, worker exit, 12 s deadline) switches that connection to the profile's own transport at once (RDP /
  VNC, or the tier-1 agent-only path for an RDP profile), with a notification; the stream is tried again at the
  next explicit connect. A stream that drops after it was up reconnects through the stream first.
* **Visibility**: `EndpointStatus.display_transport` (`remotewm_stream | rdp | vnc | agent_only | …`),
  `display_transport_detail` ("RemoteWM stream (connected): udp, tiles-zstd, x11-xdamage-xshm, 1920x1080", or
  "fell back from the RemoteWM stream to VNC: companion: …"), `stream_available`, `stream_state`; shown by
  `remotewm endpoint show`, the shell's inspector ("Display") and the tile chip (STREAM).
* **Endpoint side**: scope `stream` (13) and `start_stream` in the companion protocol; shared request handler
  (`apps/companion/server/stream_service.*`). Linux `remotewm-companion`: one `remotewm-stream-host` per session (`--psk-fd
  3 --ready-fd 4 --session`), X11 XDamage + XShm capture, XTest input. Windows `remotewm-host`: in-process sender with
  DXGI Desktop Duplication capture (dirty + move rects, GDI fallback) and desktop-level `SendInput` of set-1
  scancodes on their own injector thread, paced around modifier changes (Windows 11 Notepad loses a Shift that
  arrives bunched with its key) (`hosts/remotewm-host/windows/stream_*`). Both serve one client per session and end it
  after 6 s of silence; revoking the scope ends the session within ~2 s. The worker carries the physical key as a
  scancode next to the keysym, and reports a retryable disconnect when the sender has been silent for 5 s (core
  then re-arms a session).
* **Ports**: `stream.udp_port` 0 = ephemeral (Linux default); a fixed port (needed behind a NAT forward or a
  per-port firewall rule; the test VM uses 7445 forwarded 1:1) serves one session at a time. The UDP flow goes to
  the companion's address.
* **Sender loop** extracted from the prototype into `libs/stream/sender.h` (`runSender`, `CaptureSource`,
  `Waker`), shared by the X11 and DXGI senders; libs/stream builds for Windows (mingw) with the tile codecs and
  the UDP transport (no FFmpeg, no QUIC there).

### Keying, and the deviation from the recommendation

Recommendation 1–2 above was "QUIC session (ngtcp2) for control, video on the bespoke AEAD UDP flow keyed from the
QUIC connection's exporter". **As built, the authenticated session that keys the stream is the existing companion
mTLS channel (TLS 1.3 over TCP, mutually pinned certificates from enrolment), and everything — video, input,
cursor, config — runs on the bespoke AEAD UDP transport keyed from that channel's exporter.** No QUIC connection
is opened in the product path. Why:

* It needs no new trust decision and no new listening TLS endpoint: the pins already exist, scope `stream` is
  granted at enrolment like the others, and authorisation (enrolled → scope → session limit) and keying happen on
  the same connection, so there is no bearer token to steal or replay. The exporter binds the PSK to that TLS
  session; the UDP handshake adds forward secrecy (ephemeral X25519) and liveness.
* The prototype measured the bespoke transport equal to QUIC on the LAN and clearly better on lossy links, where
  ngtcp2's CUBIC/BBRv2 stalled video and starved the reliable input stream behind it. Input on UDP already has
  redundancy-until-acked.
* One transport on both platforms: the Windows build needs only libsodium + zstd + lz4 (cross-built statically
  into the mingw image), not ngtcp2 with a QUIC-capable OpenSSL.
* Secrets never touch argv, the environment or files: core → worker over the one-shot credential descriptor;
  companion → `remotewm-stream-host` over an inherited pipe; in-process on Windows. The prototype's PSK files remain
  for the lab only.

What this gives up for now (still the target of the amendment): reliable independent streams for clipboard and
file transfer on the stream session (they stay on RDP/VNC/agent channels), connection migration, and QUIC's
congestion control (the UDP flow's rate is configured; an app-level delay-based rate controller is still to do
before Wi-Fi use). Re-introducing QUIC for the control plane later does not change the worker/core contract.

### Measured through the product (latency lab, LAN profile, 1920x1080, 300 samples per cell)

Same Xvnc desktop served three ways and shown by the same remotewm-shell (`docs/performance/latency.md`, run
`2026-12-06_stream-integration-lan`); p50 / p95 ms from input to pixels on the client display:

| | stream (remotewm-shell) | VNC (remotewm-shell) | VNC (vncviewer) | RDP xrdp (remotewm-shell) | RDP (xfreerdp3) |
|---|---|---|---|---|---|
| key echo | **6.6 / 7.7** | 14.6 / 15.5 | 9.1 / 9.4 | 12.1 / 41.6 | 7.4 / 37.7 |
| typing burst | **6.3 / 7.0** | 15.1 / 16.1 | 9.8 / 10.0 | 24.4 / 43.4 | 18.3 / 38.9 |
| pointer feedback | **6.8 / 7.7** | 14.8 / 15.7 | 9.9 / 10.3 | 11.9 / 20.7 | 6.1 / 20.9 |
| full-screen change | **19.2 / 27.2** | 45.1 / 53.6 | 37.4 / 40.4 | 76.0 / 83.2 | 70.5 / 88.5 |
| 60 fps anim per frame (dropped) | **5.7 / 6.5 (0 %)** | 10.3 / 14.2 (0 %) | 5.7 / 9.4 (0 %) | 14.7 / 22.7 (55 %) | 9.5 / 17.3 (54 %) |

The stream halves key echo against VNC through the same shell and is faster than the native VNC viewer; ~5 ms of
its 6.6 ms is the shell's own upload/present under Xvfb (the prototype's damage → ring was ~0.6 ms), so the next
milliseconds are in the shell (zero-copy, present timing), not the transport. Windows (DXGI in remotewm-host) works
end to end on the test VM (frames, pointer, exact typing incl. Shift and punctuation); its latency was not
measured (QEMU user-mode UDP would dominate).

### Not done yet (integration)

* QUIC control session (reliable clipboard / file streams, connection migration) — deferred, see above.
* A rate / congestion controller for the UDP flow (needed before Wi-Fi/WAN); TCP/TLS fallback through the
  companion when UDP is blocked.
* Codec selection beyond lossless tiles in the product path (hardware video on Linux exists in the library;
  Windows has tiles only: no Media Foundation / AMF / NVENC / QSV); hybrid tiles + video.
* Zero-copy in the shell (the dmabuf design above); resize, multi-monitor, audio over the stream; Wayland capture
  (PipeWire); macOS (ScreenCaptureKit).
* remotewm-host's awareness banner/tray count seamless controllers only, not stream viewers; secure desktop (UAC/lock)
  stops DXGI capture until duplication can be re-created — both solved by the optional host service (ADR 0014),
  whose SYSTEM helper follows the secure desktop and shows its own banner.
* Fallback rule refined by ADR 0014: a stream that was up in a session keeps reconnecting through the stream (a host
  rebooting) instead of falling back to the profile's transport.
* Security review and a real fuzzing campaign of the UDP parsers before the stream is relied on outside a LAN.
