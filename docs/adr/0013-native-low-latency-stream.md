# ADR 0013: RemoteWM native low-latency stream for hosts running `rws-host`

Status: proposed (2026-12-06). Builds on ADR 0011 (tiers). Numbers to be confirmed by the latency lab
(`docs/performance/latency.md`).

## Context

The user's experience, and the general one, is that RDP and VNC never feel as responsive as a local desktop:
neither was designed with input-to-photon latency as the primary target. Typical causes: one round trip per
frame (VNC FramebufferUpdateRequest), server-side batching and frame timers, codecs and encoders configured for
bandwidth rather than delay (B-frames, look-ahead, rate-control buffers), TCP head-of-line blocking and Nagle,
remote-drawn cursors, and client-side buffering before present. Game-streaming systems (the Moonlight/GameStream
family, Parsec) show that a LAN desktop can be streamed with roughly one display frame of added delay.

RDP/VNC stay the agentless path (ADR 0011 tier 0); their latency is bounded by servers we do not control. Where
`rws-host` is installed we control both ends and can do much better.

## Decision

`rws-host` (tier 1) offers a **RemoteWM stream** — a new display/input transport, selected automatically when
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
   tearing for a fullscreen surface. The decoder runs in a sandboxed `rws-stream-worker` like the other workers.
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
