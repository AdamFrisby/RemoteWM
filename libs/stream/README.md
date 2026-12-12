# remotewm::stream — RemoteWM native low-latency stream (ADR 0013), wire format of record

Prototype status (2026-12-06). Qt-free C++23. Used by `tools/stream-host` (sender, will move into `remotewm-host`) and
`workers/stream` (`remotewm-stream-worker`, client). Measured results: `docs/adr/0013-native-low-latency-stream.md`
"Prototype results".

```
 sender (remotewm-host)                                                  client (remotewm-stream-worker)
 X damage ─► XShm readback (damaged rects only) ─► encoder ─► packetiser+FEC ─► transport ═══► reassembler ─► decoder ─► frame ring ─► shell
                                    ▲                                              │                     │
 XTest ◄── input (seq, redundant) ◄─┴──────────── Feedback (NACK, loss, keyframe, RTT) ◄─────────────────┘
```

## Modules

| File | What |
|---|---|
| `wire.h` | app messages, strict parsers, limits |
| `fec.h` | systematic Reed–Solomon, GF(2^8), Cauchy generator |
| `packetizer.h` | frame → shards + parity; reassembler with NACK collection and loss estimate |
| `transport.h` | pluggable transport interface; `udp_transport.h` (bespoke), `quic_transport.h` (ngtcp2), `transport_factory.h` |
| `session.h` | `SenderSession` / `ReceiverSession`: frame ordering, repair, keyframe/resync, input redundancy, cursor, RTT |
| `codec.h` | `tile_codec.cpp` (lossless 64×64 tiles, LZ4 / zstd), `ffmpeg_codec.cpp` (H.264/HEVC/AV1 VAAPI, OpenH264), `color.h` |

## App messages (identical on every transport)

All integers little-endian; every message starts with `u8 type`. Largest message 1240 bytes (`kMaxMessageBytes`).
Parsers reject: wrong length (exact, including trailing bytes), reserved bits/padding non-zero, out-of-range values,
counts above the caps. Nothing allocates from an unchecked length.

| type | name | dir | layout |
|---|---|---|---|
| 1 | Video | S→C | `codec u8, flags u8 (1 key, 2 retransmit), blockK u8, blockM u8, index u8, block u16, frameId u32, frameBytes u32, sendNs u64` (24 B) + shard |
| 2 | Feedback | C→S | `flags u8 (1 want-key), nNack u8, nLost u8, lastComplete u32, keyRequestSerial u32, cursorSerialAck u32, lossPpm u32, clientNs u64, echoServerNs u64, echoHoldNs u64` + nNack × `{frameId u32, block u16, need u8, 0 u8}` + nLost × `frameId u32` |
| 3 | Input | C→S | `count u8 (1..32)` + count × `{seq u64, tNs u64, kind u8 (1 key, 2 pointer-abs, 3 wheel, 4 release-all), pressed u8, 0 u16, a i32, b i32, c u32}`; seq strictly increasing |
| 4 | Status | S→C | `flags u8 (1 cursor visible), 0 u16, cursorX i32, cursorY i32, cursorSerial u32, configSerial u32, width u32, height u32, fecPermille u32, inputAckSeq u64, inputAckInjectNs u64, serverNs u64, echoClientNs u64, echoHoldNs u64` |
| 5 | CursorShape | S→C | `0 u8, w u16, h u16, hotX u16, hotY u16, 0 u16, serial u32, offset u32` + chunk (≤ 1152 B of premultiplied BGRA, w,h ≤ 128) |
| 6 | Config | C→S | `codec u8 (0 = sender's choice), maxFps u16, bitrateKbps u32, serial u32` |

**Frames.** An encoded frame is `FrameEnvelope` (56 B: magic `RWMV`, version 1, codec, flags, width, height,
damageNs, captureNs, encodeDoneNs, inputSeq, inputInjectNs) + codec payload, cut into 1152-byte data shards. Shard
`i` belongs to block `i / 32`; a block has `k = min(32, remaining)` data shards; indices `≥ k` are parity. Only the
frame's last data shard may be short. `frameBytes ≤ 24 MiB`, dimensions ≤ 8192. The envelope is inside the FEC
domain; timestamps are the sender's CLOCK_MONOTONIC (directly comparable only when both ends share a clock, as in
the lab).

**FEC.** Parity `P_j = Σ C[j][i]·D_i`, `C[j][i] = 1/((32+j) XOR i)` over GF(2^8)/0x11D. Every square sub-matrix of
a Cauchy matrix is invertible, so *any* k shards of a block recover it, and a NACK is answered with fresh parity
indices (no bookkeeping of which data shard was lost). Proactive parity per block =
`clamp(ceil(2·(k+1)·loss + 0.5), 1, k)` when the receiver's smoothed loss is non-zero, 0 on a clean link.

**Repair and ordering (why there is no jitter buffer).**
* A block that has been quiet for max(0.3 ms, RTT/2) (or overtaken by a newer frame) is NACKed with the number of
  shards it still needs; repeated every max(1 ms, 1.5 RTT); the sender answers with new parity immediately.
* Tile codecs: every tile is absolute, so a complete frame is applied the moment it is complete; earlier unfinished
  frames are given up and reported in `Feedback.lostFrames`, and the sender re-sends *their tiles* with current
  content in its next frame. No keyframe, no waiting.
* Video codecs: frames are decoded strictly in order. A gap is waited for (NACK repair) for
  `clamp(4·RTT + 4 ms, 8 ms, 60 ms)`; then the receiver asks for a keyframe (`keyRequestSerial`++) and drops
  P-frames until it arrives. Late frames are dropped, never queued.
* Decoded frames go straight into the frame ring (latest wins); nothing is held for smoothing.

**Input.** Each event carries a session sequence number and the worker's timestamp. On the bespoke transport every
Input message repeats all unacknowledged events (≤ 32, oldest first) and is resent after max(1 ms, 1.25 RTT + 0.5 ms)
without an ack; the sender injects each sequence number once, in order, and acks in a Status sent immediately after
injection. On QUIC, Input is a reliable stream (option: DATAGRAM + the same redundancy). Key repeat is generated by
the sender's X server from the held key; the worker drops `repeat` events.

**Cursor.** Shape travels as CursorShape chunks, resent every 50 ms until `Feedback.cursorSerialAck` matches; the
position rides in every Status. The client draws the cursor locally (`CursorChanged` to core), so pointer motion
itself never waits for the network.

## Transports

**Bespoke UDP** (`udp_transport.h`).
* Handshake: `ClientHello = 0xA1 | "RWMH" ver=1 role=1 aeadOffer 0 | X25519 epk(32) | nonce(32) | MAC(32)` padded
  to 1200 B (the reply is smaller: no amplification). `ServerHello = 0xA2 | "RWMH" 1 2 aeadChoice 0 | connId u32 |
  epk | nonce | MAC`. `hsKey = BLAKE2b-256(key=PSK, "remotewm-stream-v1 handshake")`; client MAC over its body, server MAC
  over ClientHello‖its body. Keys: `BLAKE2b-512(key=PSK, "remotewm-stream-v1 keys" ‖ X25519(esk, peer epk) ‖ bodies)`
  → c→s ‖ s→c. Ephemeral secrets are wiped after derivation (forward secrecy); the PSK authenticates both sides.
* Data: `0xD0 | 0 0 0 | connId u32 | counter u64` (16 B, AAD) ‖ AEAD(app message) ‖ tag 16. Nonce = direction u32 ‖
  counter. AES-256-GCM when both ends have AES-NI, else ChaCha20-Poly1305-IETF (libsodium). 1024-packet replay
  window. Datagrams that fail authentication are counted and dropped before any parsing.
* A replayed ClientHello is refused (nonce cache); a new one replaces an established session only after 1 s without
  traffic from the old peer.
* Pacing: token bucket for Video only (`--pace-mbps`, burst 32 packets); Feedback/Status/Input/Cursor bypass the
  queue. No congestion controller: the rate is configured (see "Remaining work").

**QUIC** (`quic_transport.h`, ngtcp2 1.16 + OpenSSL 3.5 QUIC TLS API).
* TLS 1.3 only, ALPN `remotewm-stream/1`, mutual authentication with self-signed certificates; the peer's DER SHA-256
  fingerprint must equal the pin (checked in `handshake_completed`, the connection fails closed otherwise).
* Video/Feedback/Status: DATAGRAM frames (RFC 9221). Video older than two frames behind the newest is dropped
  before transmission. Option `videoStreams`: one unidirectional stream per frame, `RESET_STREAM` when two frames
  stale.
* Input, Config (client uni streams) and Cursor (server uni stream): reliable, independent, length-prefixed
  (`u16 len` + message; a length of 0 or > 1240 closes the connection).
* CC: CUBIC (default), BBRv2 or Reno; ngtcp2 pacing; `max_ack_delay` 1 ms; UDP payload 1400 from the start (LAN; a
  real deployment relies on PMTUD).

## Keying in the product (companion mTLS, as built)

* **Bespoke UDP (used by the product).** remotewm-core sends `start_stream` (scope `stream`) on a fresh pinned mTLS
  connection to the endpoint's companion (`remotewm-companion` on Linux, `remotewm-host` on Windows); both ends derive
  `PSK = TLS-Exporter("EXPORTER-remotewm-stream-v1", context = 16-byte session id, 32)` from that connection. Core
  gives it to the worker with `ProvideCredential` over the one-shot descriptor (`AuthenticationRequested(PASSWORD)`
  when no `stream.psk_file` is given); the companion gives it to the sender through an inherited pipe
  (`remotewm-stream-host --psk-fd 3`) or memory. The UDP handshake then adds forward secrecy (ephemeral X25519) and
  liveness. The PSK files of the prototype (`--psk-file`, `stream.psk_file`) remain for the lab only.
* **QUIC** (not used by the product yet): the endpoint would present the companion's pinned certificate and the
  controller its enrolled client certificate; see ADR 0013 "As built (integration)" for why it is deferred.
* `sender.h` (`runSender`, `CaptureSource`, `Waker`) is the platform-independent sender loop; X11 capture lives
  in `tools/stream-host`, DXGI in `hosts/remotewm-host/windows`.

## Experimental Windows GPU presentation

Set `REMOTEWM_D3D11_SHARE=1` before starting the Windows core and shell to try shared textures
with a D3D11VA video stream and Qt Quick's D3D11 renderer on the same adapter. The worker uses
the video processor to convert NV12 to RGBA in a keyed, shared texture for each ring slot.
The renderer imports it directly. There is no CPU readback on acknowledged frames. The first
frame includes CPU pixels, and missing acknowledgements, busy textures or unsupported devices
restore CPU delivery. Tile streams and software decoding keep their normal paths.

For hardware validation, compare the same H.264 scene with the variable unset and set. Check
colours, resizing, hiding and restoring a window, and changing displays. Repeat with the software
scene graph to verify fallback. GPU decoding and sharing require a compatible physical adapter
for performance measurements.

## Dependencies and licences (nothing GPL is linked)

| Component | Licence | Use |
|---|---|---|
| libsodium | ISC | AEAD, X25519, BLAKE2b (bespoke transport) |
| ngtcp2 + ngtcp2_crypto_ossl | MIT | QUIC |
| OpenSSL 3.5 | Apache-2.0 | TLS 1.3 for QUIC |
| FFmpeg 8.0.1, own build | LGPL-2.1-or-later, dynamic | Linux uses `tools/stream-host/build-ffmpeg-lgpl.sh` for VAAPI and software codecs. The Windows controller uses `scripts/winsdk.sh` for D3D11VA and software decoding. Both builds disable GPL and nonfree components. The library checks `avcodec_license()` at runtime. |
| libva, libdrm | MIT | VAAPI |
| OpenH264 | BSD-2-Clause | software H.264 encode (Cisco's binary is needed for the patent licence when shipping) |
| zstd / LZ4 | BSD-3-Clause / BSD-2-Clause | tile codec |

## Fuzzing

`fuzz/stream_fuzz_entry.cpp` drives every post-authentication parser, the reassembler and the tile decoder.
`remotewm_stream_fuzz_smoke_tests` runs 20 000 deterministic mutations in CI; `-DREMOTEWM_BUILD_FUZZERS=ON` with Clang builds
the libFuzzer target `remotewm_stream_fuzzer` (needs clang's compiler-rt, e.g. `libclang-rt-21-dev`, which the dev image
lacks — not yet run). The smoke test and the unit tests pass under ASan + UBSan (`-DREMOTEWM_SANITIZE=address,undefined`). Pre-authentication input on the bespoke transport is only the fixed-size
hello (MAC checked before use) and the 16-byte data header; QUIC packet parsing is ngtcp2's.

## Remaining work (known gaps of the prototype)

* Bespoke UDP has no congestion controller / bandwidth estimator (rate is configured per profile). QUIC has
  CUBIC/BBR, which collapse video under random loss (ADR 0013 results): an app-level delay-based rate controller
  is needed for either transport before Wi-Fi use.
* Intra refresh and sub-frame slice output are not reachable through FFmpeg's VAAPI wrapper: needs libva directly.
* Hybrid codec choice per region (tiles for text/small damage, video for motion) is the obvious next step.
* Zero-copy: client dmabuf export of decoded surfaces to the shell; sender capture into GPU memory (PipeWire
  dmabuf / DRI3). The CPU copies are measured in the results.
* Wayland capture (PipeWire / xdg-desktop-portal ScreenCast), Windows (DXGI DD + AMF/NVENC/QSV/MF), macOS
  (ScreenCaptureKit + VideoToolbox).
* Desktop resize, multi-monitor, audio, clipboard over the stream.
