# workers/stream — rws-stream-worker and rws-stream-bench

## rws-stream-worker

Client side of the RemoteWM native stream (ADR 0013). Launched and driven exactly like `rws-vnc-worker` /
`rws-rdp-worker` (`docs/protocol/worker-launch.md`):

```
rws-stream-worker --session-id <uuid> --ipc <socket-path> --token-stdin
```

* Hello declares `accepts_fd_credentials` and `publishes_fd_rings`; frames are published into a sealed-memfd
  `FrameRingWriter` (3 buffers) announced with `FrameSurfaceCreated{ring_fd_attached}`; `FrameReady` is coalesced
  (latest wins) and carries `capture_time_ns` = the sender's capture time; the ring slot's `timestampNs` is the same.
* `Connect.host/port` = the sender. Options (`Connect.protocol_options`, all non-secret):

| key | values |
|---|---|
| `stream.transport` | `udp` (default) \| `quic` |
| `stream.codec` | `tiles-lz4` \| `tiles-zstd` \| `h264` \| `hevc` \| `av1` (request; the sender decides) |
| `stream.bitrate_kbps`, `stream.max_fps` | requests to the sender |
| `stream.hw_decode` | `true` (VAAPI) \| `false` |
| `stream.decode_threads` | default 4 |
| `stream.psk_file` | prototype only (UDP): 32-byte key file, 0600. Without it the worker sends `AuthenticationRequested(PASSWORD)` and takes the 32-byte (or 64-hex) session secret from the one-shot credential descriptor — the production path |
| `stream.cert`, `stream.key` | QUIC: own certificate and 0600 key. The sender's pin is `Connect.security.pinned_fingerprint_sha256` |
| `stream.cc`, `stream.video_streams`, `stream.input_datagrams` | QUIC tuning |
| `stream.timing_log` | JSON line per decoded frame: damage, capture, encoded, send first/last, recv first, complete, decode start/end, readback+convert, published, input seq/inject time |

* Threads: Qt main thread = IPC with core; engine thread = socket, session, decoder, ring. Input reaches the engine
  through a queue + eventfd and is on the wire within microseconds; the engine never waits on core.
* Metrics (`MetricsUpdated`, 1 Hz): frames decoded/published/dropped, bytes, `round_trip_ms` (app-level echo),
  `decode_time_us_avg`, `input_latency_us_avg` (event entered the worker → sender's injection ack received).
* `RequestResolution` is answered `UNSUPPORTED` (the sender owns the desktop size in the prototype);
  `RequestFullRefresh` asks the sender for a keyframe / all tiles.

## Core integration (patch core needs — not applied here; core/proto are owned elsewhere)

1. `schemas/proto/common.proto`, `enum Protocol`: add `PROTOCOL_RWS_STREAM = 4;  // RemoteWM native stream (ADR 0013)`.
   The worker already sends the numeric value 4 in `WorkerHello.protocol` / `WorkerReady.protocol`.
2. `apps/core` worker launcher: map `PROTOCOL_RWS_STREAM` → executable `rws-stream-worker` (next to the core binary,
   same argv/stdin-token contract as the other workers).
3. Connection profile → `Connect`: for a tier-1 endpoint with `rws-host`, `host`/`port` = the endpoint's stream port
   (announced by the companion), `security.pinned_fingerprint_sha256` = the endpoint's companion pin, options
   `stream.transport=quic` (or `udp`), `stream.cert/key` = the controller's companion client identity (or, for UDP,
   omit `stream.psk_file`).
4. Credentials: when the worker sends `AuthenticationRequested{kind: PASSWORD, prompt: "RemoteWM stream session
   secret"}`, core opens the companion mTLS channel, asks `rws-host` to arm a stream session and answers with
   `sendCredentialOneShot(..., TLS-Exporter("EXPORTER-rws-stream-v1", session id ‖ endpoint id, 32))`.
5. Transport choice and fallback (ADR 0013 decision 1): try the stream when the companion reports `rws-host` with
   the stream capability; on `FAILED` within the connect timeout fall back to the RDP/VNC profile; show the
   transport in the session UI.

## rws-stream-bench

Plays core for any worker binary (spawns it with a token on stdin, answers hello, sends `Connect`, delivers
credentials over the one-shot descriptor, accepts TOFU certificates, maps the ring) and measures input-to-pixels
latency against `rws-stream-probe` (tools/stream-host/probe) running on the remote display: key echo, pointer
feedback (remote-rendered), full-screen change, 60 fps animation and a typing burst, with network bytes (eth0),
CPU of the worker and of watched sender processes, and GPU busy. See `tools/stream-host/lab/` for the two-container
lab and `matrix.sh` for the full comparison.
