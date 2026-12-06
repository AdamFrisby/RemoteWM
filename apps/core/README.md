# remotewm-core

Core daemon (design §20.2): local API server (`core_api.proto`), session manager / worker supervisor,
focus + input routing, shield, session policy (§14), wake (direct and relay), clipboard brokerage,
audio policy, topology profiles, diagnostics. Static lib `remotewm_core_lib` + thin `main`.

| File | What |
|---|---|
| `src/core.cpp` | API server, command registry, lock / sleep entry points |
| `src/sessions.cpp` | sessions, worker supervision, identity, credentials, focus, input, shield |
| `src/policy.cpp` | persistence policies, lock policy, workspace activation, end of day, morning restore |
| `src/wake.cpp` | direct + relay wake, reachability probing |
| `src/companions.cpp` | enrolled companions / relays on `remotewm::companion_client::CompanionStore`, enrolment, user names for companions |
| `src/surfaces.cpp` | surface announcements, ring descriptor relay, ring reader election |
| `src/projection.cpp` | virtual desktop projection through the companion (UC-113) |
| `src/seamless_agent.cpp` | seamless agent (direct or through the companion tunnel), per-window rings, window input |
| `src/rdp_features.cpp` | gateway pins, drive redirection, display / monitor requests, audio output state |
| `src/audio.cpp` | `remotewm::audio::AudioPolicyCoordinator` -> `SetAudioPolicy` per session |
| `src/clipboard.cpp` | broker integration, confirmations, controller-local clipboard bridge |
| `src/topology.cpp` | topology profiles, display reports, matching (`remotewm::layout`) |
| `src/diagnostics.cpp` | per-session counters, `GetDiagnostics`, redaction |
| `src/transfers.cpp` | file drag and drop (ADR 0012 phase 2): transfers, policy, audit, agent drops / drag-out / relay, RDP file clipboard |

## Run

    remotewm-core [--data-dir DIR] [--worker-dir DIR] [--socket PATH]
             [--vault-sealer=secret-service|passphrase-stdin|insecure-dev-file] [--log-level LEVEL]
             [--allow-inline-worker-credentials]   (TEST ONLY)

| Setting | Meaning |
|---|---|
| `--data-dir` | State directory (default `$XDG_DATA_HOME/remotewm`): `remotewm.sqlite`, `vault.bin`, `companion/` (see Companions), `transfer/<endpoint id>/` (drive redirection). State from before the RemoteWM rename (`$XDG_DATA_HOME/rws`, `rws.sqlite`) is moved here once at start; an existing new directory is never overwritten. Secret Service vault keys stored under the old schema (`io.rws.VaultKey`) are moved to `io.remotewm.VaultKey` on first unlock. |
| `--worker-dir` | Where `remotewm-vnc-worker`, `remotewm-rdp-worker`, `remotewm-mock-worker` live (default: next to `remotewm-core`). |
| `--socket` / `REMOTEWM_CORE_SOCKET` | API socket (default `<runtime dir>/core.sock`). |
| `REMOTEWM_RUNTIME_DIR` / `XDG_RUNTIME_DIR` | Runtime dir for the API socket and per-session worker sockets. Keep it short. |
| `$XDG_CACHE_HOME/remotewm/drops` | Files received from endpoints (drag-out, RDP clipboard files): `<id>/files/`, 0700, removed after 24 h (`Options::dropsDir`, `dropsMaxAgeS`). |
| `--vault-sealer` | `secret-service` (default; if unavailable core runs with the vault locked), `passphrase-stdin` (one line on stdin, or `UnlockVaultRequest` later), `insecure-dev-file` (vault key UNPROTECTED on disk, logged as such; tests and demos only). |

Build with the real build path (the `build/` symlink breaks automoc includes for `libs/ipc`):
`scripts/dev.sh cmake -S . -B $(readlink -f build)/core ...`. Modules core needs:
`libs/base;libs/domain;libs/frame;schemas/proto;libs/ipc;libs/layout;libs/storage;libs/vault;libs/network;libs/wol;libs/clipboard;libs/projection;libs/seamless;libs/session;libs/input;libs/audio;workers/vnc;workers/rdp;apps/core;apps/cli;apps/companion;tools/seamless-agent`
(`libs/ipc` before `libs/vault`: `remotewm::vault_ipc`; `remotewm::companion_client` comes from `apps/companion`, which needs
`libs/projection`; `apps/cli` only for the tests that run `remotewm`; `workers/*` only so the real-worker tests find
`remotewm-vnc-worker` / `remotewm-rdp-worker` next to the test binary; `tools/seamless-agent` only for the tests that start a
private agent under Xvfb). `tools/mock-worker`, `tests/integration/core` and `tests/performance` are added from
`apps/core/CMakeLists.txt`.

## Commands (`InvokeCommand`)

| Class | Command ids |
|---|---|
| Sessions | `session.connect`, `session.reconnect`, `session.disconnect`, `session.wake` (`endpoint` = uuid, alias or name; empty = focused), `session.output.toggle`, `session.special_key.send` (`key`), `session.end_of_day` (`mode=keep\|disconnect_all\|disconnect_sensitive`; default = policy `end_of_day`), `endpoint.test` |
| Displays | `session.resize` (`endpoint`, `width`, `height`, `scale`), `session.monitors.set` (`endpoint`, `monitors="x,y,w,h;x,y,w,h"`, `primary=<index>`, `scales="100;150"`); `UNSUPPORTED` unless the session reported `video.dynamic_resolution` (/ `multi_monitor`); the outcome arrives as `display_request_result` / `monitor_layout_changed` |
| Projection | `projection.publish` (`endpoint` + `desktop=<id\|name\|marker>` [+ `alias`, `width`, `height`, `view_only`, `mode`], or `projection=<id\|alias>` to start a defined one again; `confirm=true` for active-only sources), `projection.stop` (`projection`; `destroy=true` + `confirm=true` also destroys the virtual output), `projection.focus` (`projection`) |
| Focus / workspace | `tile.focus.slot` (`slot`), `tile.focus.endpoint` (`endpoint`), `tile.focus.clear`, `workspace.activate` (`slot` or `name`), `topology.activate` (`name` or `id`) |
| Security | `security.shield` (`enabled=true/false` or `state=on/off/toggle`; no arg = on), `security.unshield`, `security.input.release`, `policy.get`, `policy.set` (`key`, `value`) |
| Clipboard | `clipboard.paste` (`entry`, `confirm=true`), `clipboard.confirm` (`request`, `allow=true\|false`), `clipboard.clear` |
| Audio | `audio.follow_focus`, `audio.pin.toggle` (`endpoint`, default focused), `audio.mute_all` (`state=on\|off\|toggle`), `audio.mix.toggle` (`endpoint`), `audio.status` |
| Forwarded to the shell as a `ui_command` StateEvent (Unavailable when no shell is subscribed) | `workspace.overview`, `workspace.edit.toggle`, `workspace.layout.save`, `palette.show`, `tile.focus.direction`, `tile.focus.previous`, `tile.focus.cycle_recent`, `tile.zoom.toggle`, `tile.move`, `tile.resize`, `tile.peek`, `tile.swap.direction`, `tile.pip.toggle`, `tile.fit.toggle`, `input.capture.escape`, `session.inspect`, `projection.inspect`, `clipboard.history` |
| Unsupported (explicit `ERROR_CODE_UNSUPPORTED`) | `endpoint.power.*`, `file.transfer`, `session.persistence.toggle` |

Unsupported requests: import `dry_run`.

Policy keys (`policy.set`, persisted): `lock_policy` = `shielded_persistence` (default) \| `disconnect_sensitive` \|
`disconnect_all`; `sensitive_zones` = comma list of `personal,work,restricted,untrusted,custom` or `none`
(default `restricted`); `end_of_day` = `keep` (default) \| `disconnect_all` \| `disconnect_sensitive`;
`restore_on_start` = `true` (default) \| `false`; `controller_trust_zone` = `personal` (default) \| `work` \|
`production` \| `lab` \| `untrusted`.

## Session policy (§14)

- **Persistence** (`ConnectionProfile.persistence_policy`, decided by `remotewm::session::decidePersistence`):
  unspecified = `MaintainWhileControllerLoggedIn` (a workspace's `activation_policy` applies to tiles whose
  profile has none). Policy passes run at start, on workspace activation, unlock, resume, vault unlock (always
  try) and on tile reports / edits of the active workspace (an endpoint that just failed is left alone for
  30 s). `NeverAutoConnect` neither auto-connects nor reconnects after a drop; `WhileWorkspaceActive` and
  `WhileVisible` are closed by policy when the workspace / tile goes away; an explicit `session.connect`
  always wins until the next explicit disconnect.
- **Workspace activation** (§11.1): connects what the workspace's tiles need (waking endpoints that have a wake
  profile and do not answer a short TCP probe), hides everything else (`HIDDEN_PERSISTENT`: output suppressed,
  transport kept, input impossible), applies the workspace audio mode / pinned tiles, and leaves focus at none.
  The active workspace is persisted and re-activated at the next start (`restore_on_start`, §38.1).
- **Visibility tiers**: every `SetVisibility` carries `target_fps` from `remotewm::session::framePolicyFor`
  (focused 60, visible 20, thumbnail 2, hidden / shielded 0); leaving hidden / shielded requests a full refresh.
- **Controller lock** (§14.6): shield first (keys released, focus none, output suppressed, audio muted,
  clipboard history cleared), then the lock policy: `shielded_persistence` keeps transports,
  `disconnect_sensitive` also drops endpoints in a sensitive zone, `disconnect_all` drops everything. A profile
  with `SENSITIVE_DISCONNECT_ON_LOCK` is dropped under every policy. Lock-disconnected sessions come back on
  unlock only if the persistence policy auto-connects them (tiles of a workspace activated during this run);
  anything else waits for the user.
- **Sleep / resume** (§5.11): `PrepareForSleep(true)` shields and stops reconnect attempts; resume lifts the
  sleep shield (a lock shield stays), retries every dropped session immediately, and changes neither
  workspaces nor the input target (none).
- **End of day** (§5.14): `session.end_of_day` closes remote transports only (never logs out or powers down an
  endpoint), saves the active workspace and focus target; closed sessions stay closed until the next explicit
  `workspace.activate` / connect.

## Companions and relay wake (§18.3, §31.2)

A relay is a companion that granted `relay.wake`; both live in one store, `remotewm::companion_client::CompanionStore`
under `<data-dir>/companion/` (0700): `controller_key.pem`, `controller_cert.pem`, `companions.json`, all 0600.
A pre-existing `<data-dir>/relay/` (`controller-*.pem`, `relays.json`) is migrated once, keeping the identity.
`RelayEnrolRequest{name, address, code, scopes}` (CLI: `remotewm relay enrol <host[:port]> --code-stdin [--name n]`,
`remotewm companion enrol <host[:port]> --code-stdin [--scopes health,projection,seamless] [--name n]`) proves the
one-time code to `remotewm-companion` and pins its certificate; `scopes` are what the caller expects (`projection` =
`vdesktop.enumerate,vdesktop.project,voutput.manage`), the companion decides, and a shortfall comes back in
`RelayEnrolResponse.missing_scopes` (the CLI exits non-zero). `name` is the user's name for the companion
(stored in the settings table; default: the companion's own name). `RelayInfo.id` is the companion's UUID as 16
bytes: the value of `WakeOnLanConfig.relay_id` and of `Endpoint.companion_id`.
`ListRelays`, `DeleteRelay` (also ends projections / agent tunnels through that companion);
`WakeOnLanConfig.relay_id` (CLI `endpoint add --relay <name>`) or `relay_address` of an enrolled relay selects it.

`Endpoint.companion_id` names the companion running ON the endpoint (CLI `endpoint add --companion <name>`,
`remotewm endpoint companion <endpoint> <name|none>`): projection and the seamless tunnel go through it. A wake relay
is never taken to be the endpoint's companion. `EndpointStatus.companion_scopes` lists what it granted. `session.wake` then runs on `network::AsyncRunner`: relay
emission (`endpoint.wake_sent`, `mechanism=relay`) -> `PROBING` with bounded TCP probes (`wake_timeout_s`,
default 120 s) -> connect. A refusal (MAC not allow-listed, scope missing, pin mismatch, rate limit) ends the
session `OFFLINE` with `last_error` naming the relay, plus an `error` notification. Emission is never reported
as "awake".

## Frame rings and credentials: descriptor transport (security review 2026-12-05, findings 3 and 4)

The migration is complete: both real workers publish sealed memfd rings and take one-shot credential descriptors by
default. What is left of the old paths is test-only:

| Peer | Declares | Core |
|---|---|---|
| worker | `WorkerHello.accepts_fd_credentials` (**required**) | secrets with `vault::sendCredentialOneShot` (one-shot descriptor on `ProvideCredential`). A worker that does not declare it is refused at its hello (`worker.fd_credentials_required`, counter `workers_rejected_no_fd_credentials`, session `OFFLINE` with `UNSUPPORTED`, no `Connect`, no retry). Only a core started with `--allow-inline-worker-credentials` (`Options::allowInlineWorkerCredentials`, tests) serves it `inline_secret` through `sendSensitive` + warning `credential.inline_delivery_deprecated` |
| worker | `FrameSurfaceCreated.ring_fd_attached` (mandatory once `WorkerHello.publishes_fd_rings`) | exactly one descriptor, `shm_name` empty, `frame::checkRingFd(fd, shm_size_bytes)`; kept per surface, closed on surface destroy / worker exit. A named announcement must carry no descriptor. Anything else rejects the worker |
| client | `SubscribeRequest.accepts_fd_rings` | may become the **ring reader** (below) |

A ring has ONE reader slot (pin / acknowledge words in its control page), so core hands ring descriptors to exactly
one client: the latest subscriber with `accepts_fd_rings`. A second fd-capable subscriber takes over: the previous
reader gets `surface_changed{removed}` for every fd surface plus a warning notification; when the reader leaves,
the most recent remaining fd-capable subscriber gets the descriptors. Clients without the flag are only served
named-shm surfaces (test workers): an fd-only surface is withheld from a legacy *shell* — no `surface_changed`, and not
listed in the `Session.surfaces` it is sent (`Snapshot`, `session_changed`, `ListSessions`). Once per subscription
core logs `surface.fd_only_not_visible_to_legacy_shell` (client, number of hidden surfaces) and sends that client a
warning `notification`. Other kinds (CLI `watch`) keep the descriptor-less metadata.
Client -> core secrets (`SetCredential`, `UnlockVault`, enrolment codes) still arrive inline: the parsed fields
and the received frame are wiped; clients should send them with `Client::sendSensitive`.

## Virtual desktop projection (UC-113; §5.15, §8.13, §9.7, §14.8)

- `ListVirtualDesktops{endpoint_id, refresh}` (empty id = every endpoint with a companion): descriptors with
  `mode`, `mode_label` (Independent / Active-only / Dedicated virtual output / Permission required / Unsupported),
  `permission_state`, `last_observed_unix_ms`; per endpoint `EndpointVirtualDesktops` (capabilities, provider,
  enumerate / project / manage permission, `from_cache`, `observed_unix_ms`, `error`, `unsupported_reason`).
  Answers come from the cache unless `refresh` (or nothing is cached); a failed refresh keeps the old desktops and
  reports the error next to them.
- `UpsertProjection` defines a projection without touching the endpoint: the source is a desktop of the latest
  enumeration (`virtual_desktop_id`) or a stable `provider_id` / `companion_marker`; names and ordinals are never
  identities. `DeleteProjection` closes the transport and forgets the definition; the endpoint desktop is untouched.
  Definitions persist (`desktop_projections`); after a restart every projection is `UNAVAILABLE` until published.
- `projection.publish` runs, off the loop: enumerate -> re-prove the source (`remotewm::projection::resolveSource`;
  no unique stable id / marker => `UNBOUND`, never "the desktop that is there now") -> mode check (a requested
  mode is never substituted => `ERROR`) -> active-only / console-changing sources need `confirm=true`
  (`PERMISSION_DENIED` otherwise, state stays `READY`) -> `Client::startProjection` ->
  `Client::openTunnel(projectionRfb)` -> an ordinary `remotewm-vnc-worker` session against `127.0.0.1:<tunnel port>`
  whose only credential is the returned one-time password (a `SecureBuffer` handed to the worker's
  `AuthenticationRequested`; never the vault, SQLite, a log or an event).
- States (`Projection.state` + `state_detail`, `last_error`), published as `projection_changed` and in
  `Snapshot.projections`: `READY` / `PERMISSION_REQUIRED` / `UNAVAILABLE` (defined) -> `STARTING` -> `LIVE` (first
  frame) -> `SUSPENDED` (endpoint locked: input off, shell must shield the pixels) / `STALE` (transport lost) /
  `STOPPED` / `UNBOUND` / `ERROR`.
- **Automatic re-attach**: a `STALE` projection is revalidated and re-attached by core (the full publish sequence,
  fresh one-time password, same session id): `Options::projectionReattachAttempts` (6) attempts, delays
  `projectionReattachBaseMs` (2 s) doubling up to 30 s; `Projection.reattach_attempt` / `reattach_max_attempts`.
  Companion unreachable -> stays `STALE`, after the last attempt "gave up" + warning notification (publish again;
  a successful `ListVirtualDesktops{refresh}` or the endpoint's own session connecting starts a new round).
  Source not provable -> `UNBOUND`. Active-only source (would change the physical console) -> `READY` with
  `Projection.ready_but_inactive = true` (`state_detail` starts with `ready_but_inactive:`): only
  `projection.publish confirm=true` attaches. Nothing is attempted under the shield.
- Core shutdown asks each companion to detach its attached projections (`stopProjection`, transport only; bounded by
  `Options::shutdownDetachTimeoutMs`, log `projection.detached_at_shutdown`).
- `projection.stop` closes the session, the tunnel and asks the companion to detach: the output and its
  applications keep running. Only `destroy=true` **and** `confirm=true` also destroy the output.
- The session carries `Session.projection_id`, its surfaces `SurfaceInfo.projection_id`; it is not the endpoint's
  own session (`EndpointStatus.session_ids`, `tile.focus.endpoint`, policy passes ignore it).

## Seamless windows (ADR 0009)

- Agent reachability per session: profile option `seamless_agent=tcp:<port>` / `unix:<path>` (dev / test), else the
  endpoint's companion when it granted `seamless` (`openTunnel(seamlessAgent)`; re-opened with backoff when it
  drops); `seamless_agent=off` disables both. Projection sessions have no agent.
- **Tier 1 without a desktop session** (ADR 0011): when the endpoint's companion granted `seamless` and no direct
  `seamless_agent` locator is set, the session may have NO worker: its transport is the companion tunnel
  (`SessionRt::agentOnly`; counters `agent_only_attempts`, `agent_only_connected`). Profile option
  `desktop_session=auto|on|off` (auto: RDP profiles and profiles without a protocol are agent-only, VNC opens as
  before; on: open the desktop session too, with a warning for RDP; off: always agent-only) and the one-shot
  `session.connect` / `session.reconnect` argument `desktop=true`. An endpoint without any connection profile is
  accepted when its companion grants `seamless`. Tunnel failures are transport failures (Unsupported /
  PermissionDenied from the companion end the session OFFLINE); `Session.freshness` follows the window frames;
  `seamless_detail` ends in `; no desktop session (tier-1 host)`; window input needs the agent instead of a worker;
  a clipboard paste is refused (no clipboard channel).
- `seamless_mode = pending` while the agent negotiated per-window frames but no window has been streamed yet (settled
  by the first decoded frame, or 4 s after the first window: `region_carved` then).
- Effective capability: `Session.seamless_mode` / `EndpointStatus.seamless_mode` (`unsupported`, `region_carved`,
  `per_window_capture`: only after a frame was decoded), `seamless_detail`, `Session.seamless_input`.
- Protocol v3 agents (ADR 0010): core identifies itself (`client.id/name/color`) in the hello and every attached
  controller injects: `...; input=shared` and `Session.seamless_multi_input`. There is no observer role then. The
  roles below are what an older agent, or a profile with `seamless_protocol=2`, still gives.
- Several controllers (agent v0.3: up to 4 controllers, ONE input owner). Core's role is the tail of
  `EndpointStatus.seamless_detail`: `...; input=owner` | `input=observer: <reason>` | `input=unavailable: <reason>`
  (no agent, not connected, agent busy, agent without input). `Session.seamless_input` is true only for the owner with
  live streams. The agent promotes an observer when the owner disconnects (`CapabilitiesChanged`): core publishes the
  new state and an info notification. A full agent (hello error `busy`) leaves the session `unsupported` with the
  reason in the detail and is retried with backoff (direct: `AgentClient`, 250 ms doubling to 5 s; companion: a fresh
  tunnel, 1 s doubling to 30 s); counter `seamless_agent_busy`.
- Per-window streams: every remote window gets its own ring (sealed memfd; a named ring only while the only
  clients that asked for window surfaces cannot take descriptors, in which case the stream set is restarted when
  that changes). Streams are paused while no client subscribed with `window_surfaces` and under the shield.
- Input naming a window that has a stream is injected by the agent (`sendPointer` / `sendKey`), gated exactly
  like session input; the agent's acknowledgements are counted (`seamless_input_acked` / `_rejected`, reason logged).
  Keys go out as `KeyInput{keysym, down, modifiers, code}`: `code` is the physical key as an X keycode
  (`KeyboardEvent.physical_usage` through `remotewm::input::usageToXkbKeycode`, else `platform_scancode`), `modifiers` the
  Shift / Control / Alt / Super bits of `active_modifiers`; the agent injects by keycode where the layouts agree and
  by keysym otherwise, and pairs a release with its press by `code`.
- While core is an **observer**, input naming a window that has a stream is dropped, not sent through the desktop
  session (it would interleave with the owner's input): `seamless_input_dropped_observer`, plus one warning
  notification per 10 s and session (`seamless_input_observer_notices`).
- Keyframes: besides a raised tier, core calls `requestKeyframe` for every streaming window when a client is handed
  rings that already exist without a tier change (a further `window_surfaces` subscriber, a new ring reader):
  `seamless_keyframes_for_new_presenter`. A new generation and a restarted stream set (ring kind change, reconnect)
  start with the agent's own keyframe.

## RDP feature wiring

- Gateway (UC-110): `ConnectionProfile.gateway_host/port` + `gateway_username`, `gateway_domain`,
  `gateway_credential_id` (CLI `endpoint add --gateway host[:port] --gateway-username u [--gateway-domain d]`).
  The gateway certificate (`PeerIdentityObserved.gateway`) is reviewed with the same `identity_decision_requested`
  flow (`observed.gateway = true`) and pinned separately (settings `gateway.pin.<profile id>` ->
  `Connect.gateway_pinned_fingerprint_sha256`); `CREDENTIAL_KIND_GATEWAY_PASSWORD` is answered from
  `gateway_credential_id` (or a prompt) and only to a gateway whose own identity is trusted.
- Drive redirection (§16.6): `ConnectionProfile.drive_redirection` (`--drive ro|rw`) -> `Connect.drive_redirection`
  with core's private directory `<data-dir>/transfer/<endpoint id>/` (0700); forced read-only in the restricted
  zone. `Session.drive_directory`, `drive_read_only`; capability `drive_redirection(_read_only)`.
- Audio: `SetAudioPolicy` directives as before; the worker's `AudioFormatChanged` is published in
  `Session.audio.output_state` (`idle|playing|muted|no_audio_server|not_built`), `output_muted`, `output_volume`,
  `output_detail`, `sample_rate`, `channels`.
- Displays: the profile's `DisplayRequest` (incl. `primary_monitor_index`, `monitor_scale_percent`) goes into
  `Connect`; `session.resize` / `session.monitors.set` send `RequestResolution{automatic=false}`; a tile with
  `FIT_MODE_MATCH_REMOTE` whose `ReportTileGeometry` carries `pixel_size` sends `automatic=true`. Worker answers are
  relayed as `display_request_result` / `monitor_layout_changed` and kept in `Session.last_display_result` /
  `monitor_layout`.
- Clipboard: an offer without sizes is lazy: nothing is requested from the origin until `clipboard.paste`, which
  then answers `status=fetching` and delivers (or notifies) when the text arrived. `Connect.clipboard_policy`
  `allow_html` / `allow_images` come from the trust zone (off for restricted and untrusted, and when the direction
  is disabled). HTML / PNG are offered to a paste target only when origin and target are in the same zone; they are
  fetched from the origin when the target asks and relayed, never stored. Text follows the trust matrix as before.

## Shell contract

- `Hello`, then `Subscribe{include_snapshot, frame_notifications, accepts_fd_rings, window_surfaces}`; the first
  event is the `Snapshot`. Pending identity / credential prompts are re-sent to a client when it subscribes.
- Surfaces: `StateEvent.surface_changed.surface.shm` (size, stride, format, `buffer_count`, `generation`); also
  in `Session.surfaces`. A crashed worker yields `removed=true`, then a new surface on the same session id.
  `frame_ready` / `cursor_changed` only reach `frame_notifications` subscribers. **Two ring transports:**
  - `shm.ring_fd_attached = true`: the event carries exactly one descriptor (take it in the direct
    `messageReceived` slot with `Client::takeReceivedFds()`), open with `FrameRingReader::openFd(fd)`; `shm_name`
    is empty. Only sent to the ring reader (a client that set `accepts_fd_rings`). Identity is
    `surface_id` + `generation`: a higher generation replaces the ring (resize), `removed=true` ends it.
  - `ring_fd_attached = false` and `shm_name` non-empty: legacy named ring, `FrameRingReader::open(name)`.
  - `ring_fd_attached = false` and `shm_name` empty (always the case inside `Snapshot` / `session_changed` /
    `ListSessions`): metadata only. Keep the ring already open for that generation; otherwise wait for the
    `surface_changed` that carries the descriptor. Right after the `Snapshot` a late subscriber gets one such
    event per live fd surface. After losing the reader slot to another client (`removed=true` + a warning
    notification) the surfaces are gone for this client until it is the reader again.
  - On reconnect to core: drop every ring, re-subscribe, fresh descriptors arrive.
- Projections: `Snapshot.projections`, `projection_changed{projection, removed}`; `ListVirtualDesktops`,
  `UpsertProjection`, `DeleteProjection`, commands `projection.publish|stop|focus` (see above). Tile a projection
  like any session: its transport is `Projection.session_id` (a `Session` with `projection_id` set; surfaces carry
  `SurfaceInfo.projection_id`); `Tile.projection_id` binds a tile to it (`ReportTileGeometry` with that tile id or
  with the session id sets its visibility tier). Present pixels as live only in `PROJECTION_STATE_LIVE`
  (`SUSPENDED` = endpoint locked: shield them; `STALE` = last frame only); show the console-impact indicator while
  `Projection.changes_physical_console`; input is only routed while `LIVE` and not `view_only`.
- Per-window surfaces (only with `window_surfaces`): `surface_changed` whose `surface.shm.window_id != 0` backs
  the `RemoteWindow` with that id in that session (BGRA premultiplied when `pixel_format = BGRA8888`); the same
  window's `window_added` / `window_changed` carries `RemoteWindow.surface_id`. They are not listed in
  `Session.surfaces`; a late subscriber gets them right after the `Snapshot`. `removed=true` (and a
  `window_changed` with empty `surface_id`): the window is a crop of the desktop surface again. `frame_ready`
  with that `surface_id` announces its frames. `cursor_changed` with an empty `cursor.surface_id` on such a session
  is the agent's session-wide cursor shape. Report per-window visibility with
  `ClientToCore.report_window_visibility{session_id, window_id, visibility}` (FOCUSED = interactive, VISIBLE,
  THUMBNAIL = background, HIDDEN_PERSISTENT = paused, UNSPECIFIED = automatic). Raising a window's tier makes core
  request a keyframe from the agent (`seamless_keyframes_requested`).
  A client that subscribes after windows exist gets `RemoteWindow.surface_id` in the `Snapshot` (and `ListSessions`),
  then one `surface_changed` (+ descriptor) per window surface.
- Window input: set `KeyboardEvent.window_id` / `PointerEvent.window_id` (+ `PointerEvent.surface_id` = the
  window's surface) when the event targets a seamless window. If that window has its own surface and
  `Session.seamless_input` is true, core injects through the agent: pointer `x` / `y` are **window-surface-local**
  pixels, `buttons` is the full button state, wheel deltas 120 per notch; keys need `keysym` (or
  `unicode_scalar`) and should carry `physical_usage` and `active_modifiers` (send modifier keys as key events of
  their own); `relative` pointer events are dropped. When `seamless_detail` ends in `input=observer...` the event is
  dropped and a warning notification raised (another controller owns that desktop's input; do not fall back to
  desktop coordinates, wait for `Session.seamless_input`). Otherwise the event goes to the session's worker
  unchanged (desktop coordinates, as before). Either way it is dropped unless the session is the focused,
  input-enabled, unshielded target; focus change, shield and `ReleaseAllInput` release agent-held keys / buttons.
- Displays: `monitor_layout_changed{session_id, layout}` and `display_request_result{session_id, result}`;
  `Session.monitor_layout`, `Session.last_display_result`.
- Session extras: `freshness` (`live`, `quiet_live`, `suppressed`, `reconnecting`, `offline`,
  `identity_blocked`, `shielded`, `no_frame`) and `stale` (never present cached pixels as live),
  `last_frame_age_ms`, `reconnect_count`, `hidden_by_workspace`, `target_fps`, `persistence_policy`,
  `remote_locked` (worker-reported remote lock screen; informational), `audio` (`action`
  play/mute/unavailable, `reason`, `support`, `pinned`, `volume`, `detail`).
- Focus: `ReportFocus{session_id | tile_id}` or the focus commands; core always answers with `focus_changed`.
  Old target gets `ReleaseAllInput` first. Shield clears focus; unshield / unlock / resume / workspace
  activation leave it at none.
- Visibility: `ReportTileGeometry{tile_id (tile, session or endpoint id), visibility}`. A report other than
  `HIDDEN_PERSISTENT` also lifts `hidden_by_workspace` for that session.
- Input: `ClientToCore.input`; dropped unless the session is focused, `CONNECTED_FOCUSED` and unshielded
  (`Session.input_enabled`). Set `monotonic_time_ns` (CLOCK_MONOTONIC) for routing-latency metrics.
- Lock: `ReportLockState{controller_locked}`; when built with Qt6DBus core also listens to logind
  `Session.Lock/Unlock` (own session), `Manager.PrepareForSleep` and
  `org.freedesktop.ScreenSaver.ActiveChanged`. `GetStatus`: `lock_policy`, `sleeping`, `audio_mode`,
  `end_of_day_policy`, `active_topology_profile_id`.
- Credentials: `credential_prompt_requested` -> `SetCredential{for_session_id, auth_request_id, secret, remember}`.
- Identity: `identity_decision_requested` -> `CertificateDecisionRequest`.
  - first-seen: `observed.changed_from_pinned=false`, `pinned_fingerprint_sha256=""`,
    `Session.last_error = {PERMISSION_DENIED, "unverified: first connection, awaiting review"}`.
  - changed: `observed.changed_from_pinned=true`, `pinned_fingerprint_sha256=<old pin>`,
    `Session.last_error = {IDENTITY_MISMATCH, "changed: pinned fingerprint mismatch"}`. Accepting requires
    `accept=true, pin=true, fingerprint_sha256=<new fingerprint>`; anything less is `PERMISSION_DENIED`.
  - `session.connect` / `session.reconnect` on a blocked session re-emits the request (relaunching the worker
    when it is gone).
- Reconnect: bounded backoff after a drop or worker crash; failed initial connects are retried up to 5 times for
  Unavailable/Timeout only. Stops on auth failure, identity mismatch, user disconnect, and for profiles whose
  persistence policy does not auto-reconnect. A non-retryable refusal stops too, unless the session had been
  connected for at least `Options::stableConnectionMs` (30 s) since the last explicit connect: then it is retried
  at the slow cadence (`Options::slowRetryFloorMs`, 30 s; counter `reconnect_refusals_retried`) — a server that
  refuses for a while after a reboot (Krfb waiting for portal consent) comes back by itself.
- Clipboard paste into a session whose channel cannot carry it (profile direction off or from-remote only, no
  worker) is refused with `UNSUPPORTED` and the reason, never counted as delivered
  (`clipboard_paste_refused_channel_off`).
- Clipboard (§16): remote copies become content-free `clipboard_offer` events (`offer_id` = broker entry).
  `clipboard.paste` targets the focused session. A cross-zone paste that needs approval returns
  `status=needs_confirmation, request=<id>` and raises `clipboard_confirmation{request_id, zones, size}`;
  answer with `clipboard.confirm {request, allow}` within 60 s. Denials are `PERMISSION_DENIED`. Lock clears
  the history. Controller-local clipboard:
  - controller -> broker: `ClientToCore.clipboard_offer{offer_id, formats}`; core asks the offering client with
    `StateEvent.clipboard_request{offer_id}`; reply `ClientToCore.clipboard_data{offer_id, data}`.
  - broker -> controller: `ClientToCore.clipboard_request{offer_id = entry or empty for current, confirmed}`
    -> `Response.clipboard_data` (subject to the trust matrix with zone `controller_trust_zone`).
- Topology: `ReportDisplayTopology` selects the stored profile (exact fingerprint, else `remotewm::layout`
  matching); an unknown arrangement derives and stores a profile (one zone per display, ultrawides split) and
  activates it; an uncertain match activates nothing and sends a notification. `UpsertTopology` (fingerprint
  always derived by core, zone ids assigned, rects validated), `ListTopologies` (`active` set),
  `DeleteTopology`, `topology.activate`, `topology_changed` events. Workspaces (`UpsertWorkspace`: zones,
  tiles, `topology_profile_id`) and topology profiles are part of `ExportData` / `ImportData`.
- Workspace variants per topology: `Workspace.variant_of` (id of the base workspace) + `topology_profile_id` (the
  topology the variant is for; required, one variant per base and topology, no nesting, slot forced to 0, empty name
  becomes `<base> @ <topology>`). Stored, listed, exported / imported like any workspace; `DeleteWorkspace` of a base
  deletes its variants, of the active variant activates the base. `workspace.activate` (`slot` / `name` of any family
  member) activates the variant whose topology is the active profile, else the base (`exact=true`: exactly the named
  one; no topology reported yet: exactly the named one); result `workspace`, `workspace_id`, `base_workspace_id`,
  `variant`, `topology_profile_id`. When the active topology changes, or a variant for it is saved, the active family
  switches by itself (`workspace_changed{activated}`). Deleting a topology leaves its variants unbound (never chosen).

### Desktop mode (ADR 0010)

Everything here is additive (field numbers 350–399); a shell that ignores it keeps working.

- **Client identity.** Settings `client.id` (uuid, generated once per state directory), `client.name` (default: host
  name), `client.color` (default: a palette colour derived from the id). `GetClientIdentity` /
  `SetClientIdentity{name, color | "default"}` → `ClientIdentityResponse`; also `GetStatusResponse.client` (so it is
  in the `Snapshot`) and the event `client_identity_changed`. A change reconnects the seamless agents (the identity
  travels in the agent hello) and is audited (`client.identity_changed`).
- **Window rows.** `RemoteWindow` gains `wm_class`, `wm_instance`, `role`, `transient_for`, `modal`, `urgent`,
  `min/max/inc/base_width/height` (0 = unset; sizes a window accepts are base + n * inc), `icon_serial` (0 = no icon), `desktop_file`, `maximised`, `fullscreen`,
  `meta_v3` (false: the agent is older and none of this is known) and the focus owner: `focus_client_id` = the client
  that last focused the window on the endpoint ("" = nobody / the endpoint itself; kept while the window is
  unfocused), `focus_client_name` / `focus_client_color` (from the agent's presence list; our own name / colour when
  it is us), and `focused_by_other` = the window holds the remote keyboard focus right now AND another client gave
  it. The comparison with `client.id` is made by core; colours are validated `#rrggbb` or empty.
- **Shared window state.** `WindowCommand` actions `MAXIMIZE` (`rect.width/height` = the requesting client's work
  area; 0 = as large as the endpoint allows), `RESTORE`, `FULLSCREEN`, `UNFULLSCREEN` and `RESIZE` (size only on a v3
  agent). The result arrives as `window_changed` for every client of every controller. They need a v3 agent
  (`UNSUPPORTED` otherwise; `RESIZE` falls back to a move_resize at the current position) and are refused under the
  shield / controller lock (`UNAVAILABLE`) and for `view_only` profiles (`PERMISSION_DENIED`).
- **`WindowCommand.desktop_mode`** marks a command of a desktop-mode client (position, minimise and stacking are
  local to each client): `MOVE` is refused (`PERMISSION_DENIED`), `MOVE_RESIZE` loses its position, and `MINIMIZE`
  never reaches the endpoint: core only pauses this controller's stream of that window, exactly as
  `report_window_visibility{HIDDEN_PERSISTENT}` does (counter `desktop_local_minimise`); show it again with
  `report_window_visibility{VISIBLE | FOCUSED}`. Without the flag every action behaves as before (seamless mode:
  `MINIMIZE` minimises on the endpoint).
- **Icons.** `GetWindowIcon{session_id, window_id}` → `{serial, width, height, format: "argb32", data}` (`width *
  height * 4` bytes, rows top to bottom, B,G,R,A per pixel, straight alpha, at most 64x64). Cached by core per
  serial; `serial = 0` and no data: the window has no icon. Fetch again when `RemoteWindow.icon_serial` changes.
- **Launcher.** `ListApps{endpoint_id, refresh, without_icons, offset}` → a page of `AppInfo{id, name, generic_name,
  comment, categories, icon, icon_format: "png" | "argb32", icon_width, icon_height}` with `total` and `next_offset`
  (0 = last page; a response stays under ~3 MiB). Core caches the catalogue per endpoint (`from_cache`);
  `refresh = true` asks the agent again. `LaunchApp{endpoint_id, app_id}` takes a catalogue id only (never a path or
  a command line), is answered when the agent reports the outcome (`NOT_FOUND` for an unknown id), obeys the same
  gate as the shared-state commands and is audited: action `app.launch`, type `AppLaunch`, metadata `{action, app}`
  plus the endpoint and session ids. `Session.can_launch_apps`.
- **Host status.** `GetHostStats{}` → one `HostStats` per session that has an agent (`online` = a v3 agent that
  reports statistics, `agent_protocol`, `can_launch`, `hostname`, `load1/5/15`, `cpus`, `cpu_percent`, memory and
  swap in bytes, `uptime_s`, `windows`, `sampled_unix_ms`: 0 = no sample yet). Subscribers that set
  `SubscribeRequest.host_stats` get `host_stats_changed{host}` (what is known at subscribe time, then every sample;
  a row with `agent_protocol = 0` means the agent is gone). Core asks the agents for statistics (every 2 s) only
  while such a subscriber exists or within 15 s of a `GetHostStats`.
- **Presence.** `ListPresence{endpoint_id | empty = all}` → per endpoint the controllers attached to its agent
  (`id`, `name`, `color`, `input`, `self`); event `presence_changed{presence}` on every join / leave (an empty list:
  the agent connection is gone).
- **Placement history** (local to this controller; never sent to an endpoint): `ListWindowPlacements{
  topology_fingerprint, endpoint_id}` (both optional filters), `PutWindowPlacement{placement}` (natural key:
  endpoint, `app_key`, `title_key`, `ordinal`, `topology`; a put with the same key replaces the row and keeps its
  id; the newest 2000 rows per endpoint are kept), `DeleteWindowPlacement{id | clear + optional filters}`. Other
  clients of the same core get the content-free `window_placements_changed`. Rows go away with their endpoint.
- **Desktop state**: one JSON object per topology fingerprint (virtual desktops, pinned apps, taskbar settings;
  at most 256 KiB). `PutDesktopState{topology_fingerprint, json}`, `GetDesktopState{topology_fingerprint}` (`json`
  empty = nothing stored; without a fingerprint: `all`, every stored document).
- CLI: `remotewm client show|set-name|set-color`, `remotewm window list|maximise|restore|resize|fullscreen|unfullscreen`,
  `remotewm app list|launch`, `remotewm host stats`, `remotewm presence [endpoint]`, `remotewm placement list|clear`.

### Agentless endpoints (ADR 0011)

Field range 400–449.

- **Tier** per endpoint, from what answers: `EndpointStatus.tier` (`agentless_rdp` | `agentless_rdp_remoteapp` |
  `agentless_vnc` | `remotewm_host`), `tier_label`, `tier_upgrade` (what installing remotewm-host would add, text) and
  `seamless_source` (`agent` | `rail` | "" = no seamless windows: the shell shows the endpoint as a remote desktop).
- **RemoteApp** (RDP, and `PROTOCOL_FAKE` for the mock worker): profile option `seamless=rail|auto|off` and
  `ConnectionProfile.remote_apps` (`RemoteApp{id, name, program, args[], working_dir}`; validated on upsert, ids
  assigned). Core sends the worker `seamless=rail` for `rail`, and for `auto` only when RemoteApps are pinned and the
  endpoint has not been refused; `rail.initial*` = the program the session starts with (the launch that connected
  it, profile option `rail.initial`, else the first pinned one: Windows ends a RemoteApp session running nothing).
  `Session.seamless_source = "rail"`, `rail_state` (`off|negotiating|active|refused|fallback`), `rail_detail`; while
  active `seamless_mode = region_carved` and `can_launch_apps`. `auto` + `RailStatus{refused}` -> one reconnect as a
  full desktop, remembered until the endpoint is edited.
- `ListApps` of a RemoteApp endpoint answers the pinned list (also while disconnected); `LaunchApp{app_id}` sends
  `LaunchRemoteApp` (arguments quoted into one Windows command line, never a shell string), answered by the worker's
  result (`NOT_FOUND`, `PERMISSION_DENIED` for the allow list, `UNSUPPORTED`, ...), audited like agent launches. On a
  disconnected endpoint the launch connects it with that program.
- RAIL windows are the session's `RemoteWindow`s. A window's own surface (`FrameSurfaceCreated.window_id` from the
  RDP worker) is kept and relayed like an agent's window surface; until then it is a crop. Window commands: plain
  ones go to the worker; with `desktop_mode` MOVE is refused, MOVE_RESIZE becomes a resize, MINIMIZE stays local,
  FULLSCREEN is `UNSUPPORTED`. Icons from `WindowIconData` answer `GetWindowIcon`.
- `Session.connect_detail`: the worker's `ConnectionStateChanged.detail` while authenticating (e.g.
  `waiting_for_remote_approval` from the VNC worker for macOS Screen Sharing).
- Clipboard: a controller paste (`ClientToCore.clipboard_request`) of a lazy offer (RDP announces formats only) now
  fetches the text from the origin and answers when it arrives.
- CLI: `remotewm remoteapp list|add|remove|mode|initial`, `remotewm endpoint trust <endpoint> <sha256>`, `remotewm endpoint add
  --clipboard off|to-remote|from-remote|both`, `remotewm window close|minimise|focus|move`; `remotewm endpoint show` prints the
  tier, the RemoteApp state and an identity awaiting review.

## File drag and drop (ADR 0012 phase 2)

Field range 450–499 (`core_api.proto`, `worker_control.proto`). Transfers are core objects; the shell names local
paths and never moves bytes.

- `StartTransfer{local_paths | source_transfer_id, target_session_id | target_endpoint_id, target_window_id, x, y,
  speculative, drop, transfer_id, auto_paste}` → `TransferResponse{transfer}`. `local_paths`: absolute local
  paths (core opens them now; links and special files are skipped). `x, y`: window-local remote pixels, desktop
  pixels with window 0 (an agent then takes the topmost window under the point). `speculative` (hover > 300 ms):
  agents prefetch small files; commit with `transfer_id` + `drop`, or `CancelTransfer`. `transfer_id` of an
  `OFFERED` transfer accepts files copied on an RDP endpoint. `source_transfer_id` (a FROM_REMOTE transfer, e.g. a
  drag-out) makes a relay. Policy refusals are answered as a transfer in `REFUSED` with `error` / `error_text`
  (`refused_shield`, `refused_view_only`, `unsupported_vnc`, `unsupported_rdp_files`, `refused_clipboard`,
  `refused_zone`, `limit_exceeded`, `path_too_long`, `bad_path`, `nothing_to_send`); a request error (unknown
  session, too many transfers) is an `Error`.
- Trust zones: the clipboard matrix with `controller_trust_zone` for this computer. Denied → `REFUSED`; crossing
  zones (or a zone that asks for itself) → `AWAITING_CONFIRMATION` + event `transfer_confirmation{transfer,
  expires_in_ms}`; answer with `ConfirmTransfer{transfer_id, allow}` within `Options::transferConfirmTimeoutMs`
  (60 s). Shield / lock cancel what hovers, waits or is on an RDP clipboard; dropped agent transfers keep hydrating.
- `CancelTransfer{transfer_id}`, `ListTransfers{include_finished}` (the last 50 finished are kept), event
  `transfer_changed{transfer, removed}` (throttled to ~5/s per transfer while bytes move).
- Drag-out: `DragOut{session_id, window_id, x, y, buttons}` when the pointer leaves an agent window with a button
  held; answered (≤ 6 s) with a FROM_REMOTE transfer once the agent caught the drag (`NOT_FOUND` "No drag left the
  remote window", `UNSUPPORTED` for RDP / pre-v4 agents). Its `local_paths` appear as soon as the manifest is known
  (start the local drag then); end with `EndDragOut{transfer_id, dropped}` (dropped = the remote source sees a copy;
  not dropped and not relayed = the staging is deleted).
- `Transfer`: `id_hex`, `direction`, `source` / `target` (`TransferParty`: endpoint, session, name, window,
  title, zone, tier), `mechanism` (`agent_drop`, `agent_lazy_drop`, `rdp_paste`, `rdp_clipboard`, `agent_drag_out`,
  `rdp_clipboard_in`, `relay`), `file_count`, `directory_count`, `top_level_count`, `total_bytes`, `first_name`
  (display only), `state` (+ `state_detail`), `bytes_done`, `files_done`, `rate_bytes_per_s`, `eta_ms`, `error`,
  `error_text`, `local_paths`, `staging_dir`, `drop_x/y`, `lazy`, `auto_paste`, `confirmation_text`,
  `source_transfer_id`, `remote_reads`, `was_speculative`.
- RDP: drop by paste needs the worker's `clipboard.files` capability (cliprdr file streams) and a profile clipboard
  direction `to-remote|both`; files copied on the remote need `from-remote|both`. Profile option
  `file_auto_paste=off` places dropped files on the remote clipboard without clicking / Ctrl+V. Worker messages:
  `FileClipboardOffer` + `FileClipboardFds` (≤ 4 descriptors each) / `FileClipboardCancel` → `FileClipboardStatus`;
  `RemoteFileList`, `RemoteFileRead` / `RemoteFileCancel` → `RemoteFileData`. The worker never opens a path.
- Audit (`FileTransfer`): `file.transfer.start`, `file.transfer.end` (or `file.transfer.refused`) with transfer id,
  direction, mechanism, endpoint ids, zones, files, bytes, bytes done, remote reads, outcome, reason;
  `ClipboardCrossZone`: `file.transfer.confirmed` / `.declined`. Never file names.
- CLI: `remotewm transfer list [--all] | show | cancel | confirm [--deny] | send <endpoint> <paths…> [--window id --at
  x,y] [--auto-paste on|off] | relay <endpoint> <source> | accept <id> | drag-out <endpoint> <window> [--at x,y]`.

## Audio (§17)

`remotewm::audio::AudioPolicyCoordinator` owns the policy: follow focus by default, pins, mix, mute-all, mute on
shield / lock. Each directive becomes `SetAudioPolicy` for that session's worker (`FOLLOW_FOCUS` / `PINNED`
with `playback_enabled`, `MUTED`, or `DISABLED` when the session cannot play audio) and `Session.audio` for
the shell. Capability comes from the worker's capability snapshot: no `audio.playback` on a VNC session is
"Audio unavailable in this connection mode." and pin / mix on it return `UNSUPPORTED`.

## Diagnostics (§34)

`GetDiagnostics{include_audit, audit_limit, include_logs, include_names}`: counters, `SessionMetrics` per
session (worker metrics + core counters: reconnects, worker restarts, frames relayed, relay fps, input
forwarded / dropped, input routing latency avg / max, state duration, tier), audit rows, and a JSON document
(versions, database health, sanitised settings, topology description, capability snapshots, clipboard broker
state, recent core log lines when `remotewm-core` runs as a process). Redaction happens in core: never secrets,
clipboard contents or keystrokes; addresses, user names, MACs and relay hosts are removed; endpoint names
appear as `endpoint-N` aliases unless `include_names` is set. `remotewm diagnostics collect --output b.zip
[--include-names] [--no-audit]` bundles it.

## Mock worker

`remotewm-mock-worker` (profile protocol `PROTOCOL_FAKE`) is scripted through `protocol_options`; see the header of
`tools/mock-worker/main.cpp` (record file for received directives, control file for clipboard offers, remote
lock, drops; audio / protocol capability switches; gateway stage, display requests, lazy / rich clipboard).
It publishes sealed-memfd rings and takes one-shot credentials by default; `--legacy-rings` /
`--legacy-credentials` (also read from `REMOTEWM_MOCK_WORKER_FLAGS`, because core launches workers with a fixed argv)
select the named-ring / inline behaviour. Core-side test hook: `mock.probe_port` makes reachability
probes for a simulated endpoint target `127.0.0.1:<port>`.

## Tests

- `remotewm_core_integration_tests` (label `integration`): `core_test.cpp` (lifecycle, identity, credentials,
  restart, hostile input) and `core_features_test.cpp` (relay wake against the real `remotewm-companion`; lock /
  sleep over a private `dbus-daemon` with `remotewm-fake-login1`; persistence, tiers, end of day, morning restore,
  reboot reconnect; audio; clipboard; topology; diagnostics bundle scanned for planted secrets),
  `core_transport_test.cpp` (ring descriptors: reader, late subscriber, takeover, legacy peers, descriptor
  accounting; one-shot vs inline credentials), `core_companion_test.cpp` (projection through the real
  `remotewm-companion` + Xvnc + `remotewm-vnc-worker` and the CLI; per-window streams and window input, direct (dockerised
  endpoint with `REMOTEWM_DOCKER_ARGS="--network host"` when its input is free, else a private Xvfb + openbox + xterm +
  `remotewm-seamless-agent`) and through the companion tunnel (private agent); shifted punctuation typed through core
  into `cat > file` byte for byte; busy agent retried, observer input dropped until promoted. The private desktop
  needs `remotewm-seamless-agent` next to the test binary or `REMOTEWM_SEAMLESS_AGENT_BIN`),
  `core_rdp_features_test.cpp` (gateway, drive, audio state, displays, lazy / rich clipboard with the mock worker).
  `core_transfer_test.cpp` (ADR 0012: policy and audit without names, cross-zone confirmation, RDP drop by paste /
  remote files pulled into the staging / disconnect mid-transfer with the mock worker's cliprdr simulation, and on
  private X desktops with real agents and Qt XDND peers: drop with speculative start and cancel, drag-out into the
  local staging relayed to a second endpoint, the agent gone mid-transfer).
  `core_followup_test.cpp` (late window-surface subscribers, keyframes on tier raise and for a new presenter against
  an in-process fake agent, workspace variants), `core_desktop_test.cpp` (ADR 0010: client identity, placement
  history and desktop state; a protocol v2 agent keeps its behaviour and the v3 surface is `UNSUPPORTED`; two
  controllers, this process and a real `remotewm-core` child with its own state directory, on ONE real
  `remotewm-seamless-agent` under Xvfb + openbox: presence, per-client placements, shared resize / maximise, local
  minimise, focus ownership by name and colour, both typing into one window, launch by id with its audit record
  and shield gate, icons, host statistics, and the `remotewm` CLI against the same core). `REMOTEWM_TEST_LEGACY_TRANSPORT=1` runs the whole suite with named rings, inline credentials
  (core with `allowInlineWorkerCredentials`) and a client without `accepts_fd_rings`. Tests that need `remotewm-companion`, `remotewm`, Xvnc, the dockerised endpoints or D-Bus skip when
  those are not available. Real-endpoint smoke is opt-in via
  `REMOTEWM_SMOKE_VNC`, `REMOTEWM_SMOKE_RDP`, `REMOTEWM_SMOKE_PASSWORD`, `REMOTEWM_SMOKE_USER`, `REMOTEWM_SMOKE_VNC_AGENT`,
  `REMOTEWM_SMOKE_RDP_SIZE`, `REMOTEWM_SMOKE_RDP_NLA=0` (xrdp), `REMOTEWM_SMOKE_RDP_DRIVE=1`; `REMOTEWM_FD_RINGS=0` makes the real
  workers publish named rings.

## Known gaps

- Core's input role on the seamless agent has no field of its own: it is the `input=<state>[: reason]` tail of
  `EndpointStatus.seamless_detail` (a `seamless_input_state` field needs an additive edit of `core_api.proto`).
  There is no takeover of input from a connected owner (agent limitation).
- `ready_but_inactive` is implemented but not exercised by a test: the only provider is the Xvnc dedicated output,
  which is never active-only.
- Core still accepts a named ring from a worker that does not declare `publishes_fd_rings` (test workers:
  `remotewm-mock-worker --legacy-rings`, real workers with `REMOTEWM_FD_RINGS=0`); there is no core-side switch for it.
- A single-workspace export (`ExportData{workspace_id}`) of a base does not include its variants.
- Two shells cannot read the same ring: the latest fd-capable subscriber wins (see above).
- Rich clipboard formats are remote <-> remote only; the controller-local clipboard bridge is text only.
- The gateway credential is a second ordinary credential (`gateway_credential_id`); the vault has no gateway kind.
- `remotewm_perf_workload`, `remotewm_perf_soak` (label `performance`): see `tests/performance/README.md`.
