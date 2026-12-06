# workers/stream — remotewm-stream-worker and remotewm-stream-bench

## remotewm-stream-worker

Client side of the RemoteWM native stream (ADR 0013). Launched and driven exactly like `remotewm-vnc-worker` /
`remotewm-rdp-worker` (`docs/protocol/worker-launch.md`):

```
remotewm-stream-worker --session-id <uuid> --ipc <socket-path> --token-stdin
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

## Core integration (as built, ADR 0013 "As built (integration)")

* `PROTOCOL_REMOTEWM_STREAM = 4` (`schemas/proto/common.proto`); remotewm-core launches `remotewm-stream-worker` for it.
* remotewm-core uses the stream for an endpoint whose companion granted scope `stream` (profile option `stream=off`
  disables it): each attempt calls `companion_client::Client::startStream()` over the pinned mTLS channel, then
  sends `Connect{host = companion host, port = sender UDP port, stream.transport = udp}` and answers the worker's
  `AuthenticationRequested(PASSWORD)` with the TLS-exporter session secret over the one-shot descriptor
  (`apps/core/src/stream.cpp`). Any failure before the stream is up falls back to the profile's RDP/VNC (or the
  tier-1 agent-only path) at once, without user action.
* The worker stamps frames with its own receive time (`stream.shared_clock=true` keeps the sender's capture time
  for the lab), coalesces tile damage to <= 64 rectangles per `FrameReady`, forwards cursor visibility and ends a
  session whose sender has been silent for 5 s (retryable disconnect: core re-arms a session).

## remotewm-stream-bench

Plays core for any worker binary (spawns it with a token on stdin, answers hello, sends `Connect`, delivers
credentials over the one-shot descriptor, accepts TOFU certificates, maps the ring) and measures input-to-pixels
latency against `remotewm-stream-probe` (tools/stream-host/probe) running on the remote display: key echo, pointer
feedback (remote-rendered), full-screen change, 60 fps animation and a typing burst, with network bytes (eth0),
CPU of the worker and of watched sender processes, and GPU busy. See `tools/stream-host/lab/` for the two-container
lab and `matrix.sh` for the full comparison.
