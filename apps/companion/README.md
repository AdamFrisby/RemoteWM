# remotewm-companion — endpoint companion

Implements design §8.11–8.13, §9.7, §18.3, §31 and Epics 2.6 / 4.8. One small authenticated
service with three jobs, each behind its own permission scope:

1. **Wake-on-LAN relay** — emits magic packets for allow-listed MACs (§18.3).
2. **Virtual desktop projection host** — runs the endpoint's `IVirtualDesktopProvider`
   (`libs/projection`) and lets an enrolled controller enumerate, start and stop projections.
3. **Authenticated stream tunnel** — carries a byte stream from the controller to a loopback
   target *the companion itself owns*: a projection's loopback-only RFB service, or the local
   `remotewm-seamless-agent` socket. Nothing else.

It is **not** a general RDP/VNC proxy and it forwards no arbitrary packets or connections: a
wake request can only name an allow-listed MAC, and a tunnel request can only name one of the
caller's own live projections or "the seamless agent" — the protocol has no host/port field.
The companion is never required for ordinary RDP/VNC display and control (§31.1).

## Targets

| Target | What |
|---|---|
| `remotewm-companion` | the companion executable |
| `remotewm::companion_client` | Qt-free controller library (`remotewm/companion_client/client.h`): `Client` (enrol, wake, health, projection calls, `openTunnel`), `Tunnel`, `CompanionStore` |
| `remotewm_companion_proto` | wire messages (`proto/companion.proto`) |
| `remotewm_companion_state_proto` | on-disk config/state formats (`proto/companion_state.proto`, proto3 JSON) |
| `remotewm_companion_common`, `remotewm_companion_server` | internal: TLS/framing/relay helpers, server logic incl. `ProjectionService` (linked by the tests) |

No Qt is used anywhere (the module map allows QtCore/QtNetwork here; it was not needed).

## Cryptographic design and why

**Choice: TLS 1.3 (OpenSSL) with mutually pinned self-signed Ed25519 certificates.**
The alternative on the table was libsodium `crypto_kx` + `secretstream`.

- TLS 1.3 mutual authentication is a complete, reviewed protocol: handshake, key schedule,
  forward secrecy, record layer, transcript binding. With `crypto_kx` we would have had to
  design our own handshake to get forward secrecy *and* mutual static-key authentication
  (static–static `crypto_kx` alone has no forward secrecy) — exactly the kind of bespoke
  composition the brief forbids.
- OpenSSL is already a dependency of the product (FreeRDP); no new library is introduced.
- There is no CA and no hostname check. Each device generates one self-signed certificate at
  first use; trust is the SHA-256 fingerprint of the peer's DER certificate, pinned at
  enrolment (§31.2 steps 4–5). The verify callback accepts any chain and **both** sides
  compare the peer fingerprint with their pin before any request is processed; a mismatch
  fails closed (`ErrorCode::IdentityMismatch` on the controller, `STATUS_UNAUTHENTICATED` on
  the relay). TLS 1.3 only, session tickets/resumption disabled, one short-lived connection
  per call.

**Enrolment (§31.2).** `remotewm-companion enrol-code` prints a one-time 128-bit code (the
"code/QR or local command" step) and stores only `SHA-256("remotewm-companion-enrol-v1" || code)`.
The controller connects over TLS (neither side pinned yet) and both sides prove knowledge
of the code *bound to this TLS channel*:

    proof(role) = HMAC-SHA256(key = SHA-256("remotewm-companion-enrol-v1" || code),
                              role || TLS-Exporter("EXPORTER-remotewm-companion-enrol", 32))

The controller sends `proof("client")`; the relay answers `proof("server")`. A man in the
middle terminates two different TLS sessions with two different exporter values (RFC 8446
§7.5 / RFC 5705), so it can produce neither proof without the code, and the code has too much
entropy to brute-force offline. Only after its proof verifies does each side pin the other's
certificate. Codes are single-use and expire after 10 minutes by default. After five failed
proofs, the requesting address is throttled until the 30-second window ends. Pending codes
remain valid. The relay operator chooses scopes when creating the code. The default is
`health` only (design §31.3).

**Wake request (§18.3).** Over the pinned mTLS channel the controller sends
`{mac, endpoint_id, nonce(16), issued_at, expires_at}`. The relay checks, in order:
enrolled certificate → `relay.wake` scope → timestamp inside the freshness window
(default ±30 s, short expiry) → nonce not seen before (remembered until it can no longer be
accepted) → MAC on the allow-list → rate limit (sliding 60 s window, per controller and
global) → emit. TLS already prevents on-path replay; the nonce/expiry layer additionally
covers a compromised or buggy client stack and satisfies WOL-005 independently of transport.

**What a successful wake call means.** `WakeResponse`/`WakeEmission` report *packet
emission* only. It is never evidence the endpoint woke (WOL-002, §49.1); the controller must
follow up with bounded TCP probes (`remotewm::network`).

## Scopes (§31.3, VDESK-009)

Scopes are chosen by the endpoint operator when the enrolment code is created and stored with
the controller's pin; a controller can never widen them itself. A call that needs a scope the
controller was not granted answers `STATUS_PERMISSION_DENIED` ("permission required: scope …"),
which the client reports as `ErrorCode::PermissionDenied` with `isPermissionRequired(error)`
true — the controller-side `PermissionRequired` state. Nothing about the endpoint is disclosed.

| Scope (CLI name) | # | Grants | Status |
|---|---:|---|---|
| `health` | 1 | identity, version, clock, own scopes | implemented (default grant) |
| `relay.wake` | 2 | wake allow-listed MACs | implemented |
| `notification.read`, `audio.capture`, `file.transfer`, `power`, `process.job`, `session.state` | 3–8 | — | **not implemented**: `STATUS_UNSUPPORTED`, cannot be granted |
| `vdesktop.enumerate` | 9 | provider capabilities, list desktop descriptors | implemented |
| `vdesktop.project` | 10 | start / stop (transport only) / status of own projections; tunnel to own projection | implemented |
| `voutput.manage` | 11 | **destroy** a virtual output (closes its applications) | implemented |
| `seamless` | 12 | tunnel to the local `remotewm-seamless-agent` (window titles, focus/close/move requests) | implemented |
| `stream` | 13 | RemoteWM native stream of the desktop (ADR 0013): sees the whole screen, injects keyboard and pointer | implemented (needs a `stream` config section) |

`--scopes projection` is shorthand for `vdesktop.enumerate,vdesktop.project,voutput.manage`.
The three stay independent on the wire and in the state file: enumerate does not imply
project, and project does not imply destroy. Outputs are *declared by the operator* in the
config; a controller with `vdesktop.project` may start a declared output on demand (that is
what "start projection" means for a dedicated virtual output) but can never invent a new one.

## Projection (§5.15, §8.13, §9.7)

`ProjectionService` (server) hosts one provider:

- **Linux**: `XvncVirtualOutputProvider` — one `Xvnc` process per configured output
  (`DedicatedVirtualOutput`): RFB bound to `127.0.0.1` only, `VncAuth` with a random one-time
  password that is rotated on every attach and detach, X authority cookie, no X11-over-TCP.
  Xvnc (GPL) is executed as a separate program, never linked. With no `projection.outputs`
  configured the provider is an honest `Unsupported` ("no dedicated virtual output is configured").
- **Windows / macOS**: `UnsupportedPlatformProvider` from `libs/projection` — capabilities and
  every call answer `Unsupported` with the §9.7 reason (no private APIs, VDESK-012).

Rules the service enforces regardless of the provider:

- A projection belongs to the controller that started it. Other controllers get `NOT_FOUND`
  for its id (indistinguishable from an unknown id) and never see it in status/events.
- The requested mode must equal the descriptor's mode; nothing is silently downgraded.
- A source that changes the physical console (`ActiveOnly`) is refused with
  `STATUS_CONFIRMATION_REQUIRED` until the request carries `confirm_console_impact`
  (VDESK-006); the console is not touched before that.
- The provider's transport must be a loopback-only RFB service on `127.0.0.1`, else the start
  is rolled back. The projection RFB service is therefore never an unauthenticated
  general-purpose VNC server (§20.2, VDESK-010): it is unreachable from the network, password
  protected even locally, and reachable for the controller only through the tunnel.
- **Stop closes the transport only** (password rotated to an undisclosed value, viewers
  disconnected, tunnels closed); Xvnc and the applications keep running (§5.15 step 10,
  VDESK-008). Destroying the output is a separate explicit flag and needs `voutput.manage`.
- Revoking the controller (or its scope) closes its open tunnels within ~2 s and detaches —
  never destroys — its projections, at that moment or at the controller's next request. (A
  revoked controller with no open tunnel that never calls again leaves its output attached but
  unreachable: every path to it requires the enrolment.) A vanished RFB target puts the
  projection into `Error`.
- Starts are rate limited per controller (`limits.projection_starts_per_minute`, default 20).
- Companion shutdown terminates the outputs it started.

Lifecycle is exposed by polling (`ProjectionStatus`: the caller's projections plus events with
`seq > after_seq`; the last 256 events are kept) — connections are short-lived, so there is
no server push. A dropped tunnel is reported immediately by the client library's callback.

## Stream tunnel

**Design: one additional mTLS connection per stream; no multiplexing, no stream token.**
`OpenTunnelRequest` is sent as the only request on a fresh TLS 1.3 connection made with the
same mutually pinned certificates as every other call. The companion authorises it (enrolled →
scope → target owned by this controller), connects to the loopback target, answers
`STATUS_OK`, and from then on that very connection *is* the byte stream.

Why this rather than multiplexing streams inside one channel:

- The existing protocol is already "one short-lived connection per call"; a stream is simply
  a call that does not end. No connection manager, keep-alive or reconnect state is added.
- No home-grown framing/flow-control layer: TCP gives per-stream back-pressure and there is
  no head-of-line blocking between a framebuffer stream and control calls.
- Authorisation and transport are the same connection, so no bearer credential exists that
  could be replayed or stolen: the request is bound to the TLS session that carries the
  data. (A one-time stream token is only needed when a stream arrives on a *different*
  channel than its authorisation; that is not the case here.)
- Failure isolation and accounting are trivial: one thread, one audit record per stream.

Cost: a TLS handshake per stream (~1 ms on a LAN) and one thread per open tunnel on each
side, bounded by `limits.max_tunnels` (default 8).

Targets (and nothing else — the request is a `oneof` of exactly these):

| Target | Scope | Companion connects to |
|---|---|---|
| `projection_id` | `vdesktop.project` | `127.0.0.1:<rfb port>` of the caller's own **live** projection |
| `seamless_agent` | `seamless` | `seamless.agent_unix_socket`, or `127.0.0.1:seamless.agent_tcp_port` |

The relay is a single-threaded non-blocking pump with bounded 64 KiB buffers. It ends when
either side closes, the companion stops, the projection is stopped/re-attached, or the
controller's enrolment/scope is revoked (re-checked every 2 s on open streams).

The projection's one-time VNC password is returned in `StartProjectionResponse.rfb_password`
inside the authenticated channel and exposed by the client as `SensitiveBytes` (wiped on
destruction). Neither side logs or audits it.

## Native stream (`start_stream`, scope `stream`, ADR 0013)

`StartStreamRequest{session_id (16 random bytes), codec, max_fps}` arms ONE stream session and answers
`StartStreamResponse{udp_port, transport = "udp", width, height, codec, capture}` once the sender listens.

- **Keying.** The session secret is never sent: both sides derive it from the very TLS connection that carried
  the request, `PSK = TLS-Exporter("EXPORTER-remotewm-stream-v1", context = session_id, 32 bytes)` (RFC 8446 §7.5).
  It is bound to the mutually pinned mTLS session; a second request (new connection, new session id) gets a
  different secret. The controller hands it to `remotewm-stream-worker` over the one-shot credential descriptor; the
  companion hands it to the sender through an inherited pipe (Linux) or memory (remotewm-host). It never appears on a
  command line, in the environment, a file, a log or the audit (which records `codec`, `udp_port`, `capture`).
- **Transport.** The bespoke AEAD UDP transport of `libs/stream` (X25519 handshake authenticated by the PSK, then
  AES-256-GCM / ChaCha20-Poly1305 per datagram; every datagram that fails authentication is dropped before
  parsing). QUIC (ngtcp2) stays available in the library but is not used by the product yet (ADR 0013 "As built").
- **Lifetime.** One sender per session; it serves exactly one client and ends when that client has been silent for
  6 s (or never completes the handshake within 20 s). The companion terminates the sessions of a controller that
  loses the scope (checked every 2 s), and all of them when it stops. `stream.max_sessions` (default 2) bounds
  concurrent sessions (`STATUS_RATE_LIMITED` beyond).
- **Linux** (`stream_service.cpp`): one `remotewm-stream-host` process per session on `stream.display`
  (`--psk-fd 3 --ready-fd 4 --session`; X11 XDamage + XShm capture, XTest input, lossless zstd tiles by default).
  **remotewm-host on Windows**: the same request handler with an in-process DXGI Desktop Duplication sender.
- Config: `"stream": {"enabled": true, "display": ":0", "udp_port": 0, "codec": "tiles-zstd", "max_sessions": 2,
  "max_fps": 60}`. `udp_port` 0 = ephemeral; set a fixed port when a firewall / NAT forward is needed (then one
  session at a time). Without the section `start_stream` answers `STATUS_UNSUPPORTED` and `health` does not list
  the scope as implemented.
- **Lock screen and greeter (ADR 0014, scope `unlock`, needs `stream`)**: the sender reports what seat0 shows
  (logind + the session's screen saver) in the stream's console flags. A controller **without** `unlock` gets a
  padlock placeholder and no input while the session is locked or a greeter / another session is on screen
  (`--console-policy withhold`); with `unlock` an in-session locker is shown and operable. While seat0 shows the
  display manager's X11 greeter (sign-in after boot / logout, LightDM's `dm-tool lock`), the session comes from
  **`remotewm-greeter-helper`** (root, socket-activated, `packaging/remotewm-greeter-helper.{socket,service}`):
  the companion hands it the secret / READY pipe ends as descriptors, it starts `remotewm-stream-host --greeter` on
  the greeter's display with that X server's `-auth` file, dropping to `nobody` before the network. When the console
  moves (lock, sign-in) the running sender ends and the controller re-arms onto what seat0 shows now. Setup (root):
  `groupadd --system remotewm-greeter; usermod -aG remotewm-greeter <user>`, install both units (replace
  `@REMOTEWM_BINDIR@`), `systemctl enable --now remotewm-greeter-helper.socket`; the user's companion needs
  `loginctl enable-linger <user>` to run before anyone logs in. Config `stream.greeter_socket` (default
  `/run/remotewm-greeter.sock` when present; `off`). X11 greeters only (LightDM, SDDM with `DisplayServer=x11`);
  Wayland greeters and lock screens are not reachable (ADR 0014 "Linux (as built)").

## Controller library (`remotewm::companion_client`)

All `Client` calls **block** (one TLS connection each, up to `CompanionAddress::timeout`;
start/stop projection up to 20 s) and are meant for a worker thread; a `Client` may be used
from several threads at once. `Tunnel` is the only asynchronous object.

    Result<ProjectionCapabilityReport> Client::projectionCapabilities();
    Result<std::vector<projection::VirtualDesktopDescriptor>> Client::listDesktops();
    Result<StartedProjection> Client::startProjection(const StartProjectionRequest&);
    Status Client::stopProjection(ProjectionId, const StopProjectionOptions& = {});
    Result<ProjectionStatus> Client::projectionStatus(std::uint64_t afterSeq = 0);
    Result<std::unique_ptr<Tunnel>> Client::openTunnel(const TunnelTarget&, TunnelOptions = {});

`openTunnel` returns once the companion has authorised and connected the target. The `Tunnel`
listens on `127.0.0.1:<ephemeral>` (`localPort()`), accepts exactly **one** connection, closes
the listener, and pumps bytes on its own thread; `TunnelOptions::onClosed` fires once on that
thread with the reason (`LocalClosed`, `RemoteClosed`, `AcceptTimeout`, `Cancelled`, `Error`).
Point the unmodified `remotewm-vnc-worker` (host `127.0.0.1`, that port, VncAuth with the returned
password) or `seamless::AgentClient` (`AgentEndpoint::tcp(port)`, `reconnect = false`) at it.
A tunnel never reconnects: open a new one (and, for RFB, restart the projection to obtain a
fresh password) after it drops.

`CompanionStore` keeps what core must persist (§31.2 steps 4–5) under a caller-given directory:

    CompanionStore store(dir);                      // dir becomes 0700
    store.open("controller name");                  // creates/loads controller_key.pem (0600) + controller_cert.pem
    store.enrolAndStore(code, CompanionAddress{host, port});   // -> CompanionRecord, written to companions.json (0600)
    store.companions(); store.find(idNameOrAddress); store.remove(companionId);
    store.clientFor(idNameOrAddress);               // pinned Client

The private key never leaves `controller_key.pem`; a key file readable by group/others, a
lone key or certificate, or a corrupt `companions.json` is an error (fail closed), never a
silent regeneration.

## Usage

    remotewm-companion example-config > ~/.config/remotewm-companion/config.json   # then edit allowed_endpoints
    remotewm-companion check-config
    remotewm-companion run                                   # foreground; see packaging/remotewm-companion.service
    remotewm-companion enrol-code --scopes health,relay.wake [--ttl 600]
    remotewm-companion enrol-code --scopes health,projection,seamless
    remotewm-companion list-controllers
    remotewm-companion revoke <fingerprint-prefix>
    remotewm-companion fingerprint
    (all commands: --config PATH, --state-dir DIR)

- Config: `$XDG_CONFIG_HOME/remotewm-companion/config.json` (default `~/.config/...`). Unknown keys
  are rejected. Without a config no MAC is approved, no output is offered and no seamless
  agent is reachable. Projection and seamless sections:

      "projection": { "outputs": [ { "name": "build", "session_command": ["openbox-session"] } ] },
      "seamless":   { "agent_unix_socket": "/run/user/1000/remotewm-seamless.sock" }

  `session_command` (optional argv, no shell) is started on the output with `DISPLAY` and
  `XAUTHORITY` set. Run the agent next to the companion, in the session whose windows it
  should report: `remotewm-seamless-agent --listen-unix "$XDG_RUNTIME_DIR/remotewm-seamless.sock"`
  (0600 socket; or `--listen-tcp PORT` + `"agent_tcp_port"`, always dialled on 127.0.0.1).
- State: `$XDG_STATE_HOME/remotewm-companion/` (default `~/.local/state/...`, mode 0700):
  `cert.pem`, `key.pem` (0600), `companion_id`, `controllers.json`,
  `pending_enrolments.json`, `audit.log`. `enrol-code`/`revoke` take effect on the running
  relay immediately (state is re-read per request under `flock`).
- Before the RemoteWM rename these directories were `rws-companion`: when only the old one exists it is moved
  to the new name once (identity and enrolled controllers survive).
- Audit (§32.6): one JSON line per request in `audit.log` and on stderr via `remotewm::log` —
  timestamp, peer address, controller fingerprint prefix and name, operation, result, MAC,
  endpoint id, packet counts; for projection/tunnel operations (`projection.capabilities|list|
  start|stop|destroy|status`, `tunnel.open`, `tunnel.close`) the projection/source ids, mode,
  size, tunnel id, target kind, byte counts, duration and why the stream ended. Metadata only:
  never codes, proofs, nonces, keys, VNC passwords or stream contents (pixels, window titles).
- Default port: TCP 47810. Run it on a LAN or WireGuard-class overlay; do not port-forward it
  to the internet (§32.3).

## Wire protocol (`proto/companion.proto`)

TLS 1.3, mutually pinned certificates; each message is a 4-byte big-endian length + one
`Request`/`Response` (≤ 64 KiB), `protocol_version = 1`, at most 16 requests per connection.

| Request | Scope | Response / notes |
|---|---|---|
| `enrol` | one-time code | `EnrolResponse` (proof, companion id/name, granted scopes) |
| `health` | `health` | `HealthResponse` |
| `wake` | `relay.wake` | `WakeResponse` (emission only) |
| `scoped` | — | always `STATUS_UNSUPPORTED` (no generic operations exist) |
| `projection_capabilities` | enrolled | `ProjectionCapabilitiesResponse`; without `vdesktop.enumerate` only the three `*_permission = REQUIRED` fields |
| `list_desktops` | `vdesktop.enumerate` | `ListDesktopsResponse` (descriptors: id, stable id/marker, name, mode, console impact, identity stability, …) |
| `start_projection` | `vdesktop.project` | `StartProjectionResponse` (projection id, negotiated mode, size, **sensitive** `rfb_password`) |
| `stop_projection` | `vdesktop.project` (+ `voutput.manage` when `destroy_virtual_output`) | `StopProjectionResponse`; idempotent |
| `projection_status` | `vdesktop.project` | `ProjectionStatusResponse` (own projections, events after `after_seq`) |
| `open_tunnel` | per target | `OpenTunnelResponse`, then the connection is a raw byte stream |

Status codes added for these: `STATUS_NOT_FOUND`, `STATUS_ALREADY_EXISTS`,
`STATUS_UNAVAILABLE`, `STATUS_CONFIRMATION_REQUIRED`; `STATUS_RATE_LIMITED` also covers the
start rate limit and the tunnel limit. All additions are backwards compatible (new enum
values, new `oneof` members).

## Security notes

- **No new listening port.** Everything rides the one mTLS port (default 47810). The RFB
  services and the seamless agent stay on loopback / a 0600 unix socket on the endpoint.
- **Not an open proxy.** A tunnel target is resolved by the companion from its own state
  (the caller's live projection → the port the provider reported, verified to be
  `127.0.0.1`; or the operator-configured agent socket). Unknown/foreign projection ids,
  stopped projections, and requests without a recognised target are refused and audited.
- **Seamless agent.** The agent itself is unauthenticated; with the companion in front, only
  controllers holding the `seamless` scope reach it, over mTLS. Grant it deliberately: it
  exposes window titles and focus/close/move requests for that desktop session.
- **Controller-side listener.** `Tunnel` listens on `127.0.0.1` with an ephemeral port and a
  single accept. Until the worker connects, another local process on the *controller* could
  take that one connection (it would still need the VNC password for a projection; a
  seamless stream has no second factor). This is the usual local-forward trust model; the
  window is closed as soon as the intended client connects, and a hijack is visible as the
  intended client failing to connect.
- **VncAuth is not the security boundary** (DES challenge, 8 chars): the boundary is loopback
  + mTLS. The password only stops other local users/processes on the endpoint from attaching.
- **Hostile peers.** Frames are size-capped, every id/enum/size from the wire is validated or
  clamped on both sides, and the client refuses a start response whose mode differs from
  the one requested.
- **Process hygiene.** Provider children are spawned without inheriting the service's blocked
  signals; their environment is prepared before `fork()` (the server is multi-threaded).

## Known gaps

- Projection providers: only Linux dedicated virtual outputs (Xvnc). No compositor/portal
  provider for existing Wayland/X11 workspaces yet (ADR 0008 leaves it open); Windows/macOS
  report Unsupported. Output declarations are static config; a controller cannot create,
  rename or resize outputs (`canCreate/canDelete/canRename` are false) and an output keeps the
  size it was first started with until it is destroyed.
- Projection state (ownership, events) is in memory: a companion restart ends all outputs and
  projections; controllers see `NOT_FOUND`/`Unavailable` and must start again.
- Lifecycle events are polled, not pushed. Endpoint lock state (VDESK-011) is not observed
  by the companion yet.
- The seamless agent must already be running and accepts one stream at a time; the companion
  does not spawn or supervise it. Only one agent (one desktop session) per companion.
- Tunnels are single-accept and never reconnect; the caller re-opens them.

- Linux only; IPv4 only for both the listener and wake emission.
- The freshness window assumes roughly synchronised clocks (`health()` returns the relay
  clock so the controller can diagnose skew).
- The replay cache and rate-limit counters are in memory: a relay restart forgets nonces
  (a captured request could then only be replayed inside its short expiry, and only by a
  holder of the controller's private key, since transport is mTLS).
- The private key is a 0600 file, not sealed in an OS keystore.
- No certificate rotation flow: re-enrol to change identity.
- The systemd unit is a user-unit template (`@REMOTEWM_BINDIR@` placeholder); no installer
  integration and no system-service variant yet. Binding UDP ports 9/7 as a *sender* needs
  no privileges. Applications started by `session_command` inherit the unit's sandbox (see
  the comments in the unit for the drop-in that relaxes it).
- Windows/macOS service packaging (§31.5) and the remaining companion capabilities of §8.12
  (audio, files, notifications, power, session state) are not implemented.
