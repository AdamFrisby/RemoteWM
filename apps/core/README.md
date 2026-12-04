# rws-core

Core daemon (design §20.2): local API server (`core_api.proto`), session manager / worker supervisor,
focus + input routing, shield, session policy (§14), wake (direct and relay), clipboard brokerage,
audio policy, topology profiles, diagnostics. Static lib `rws_core_lib` + thin `main`.

| File | What |
|---|---|
| `src/core.cpp` | API server, command registry, lock / sleep entry points |
| `src/sessions.cpp` | sessions, worker supervision, identity, credentials, focus, input, shield |
| `src/policy.cpp` | persistence policies, lock policy, workspace activation, end of day, morning restore |
| `src/wake.cpp`, `src/relay_store.*` | direct + relay wake, reachability probing, relay enrolment and its store |
| `src/audio.cpp` | `rws::audio::AudioPolicyCoordinator` -> `SetAudioPolicy` per session |
| `src/clipboard.cpp` | broker integration, confirmations, controller-local clipboard bridge |
| `src/topology.cpp` | topology profiles, display reports, matching (`rws::layout`) |
| `src/diagnostics.cpp` | per-session counters, `GetDiagnostics`, redaction |

## Run

    rws-core [--data-dir DIR] [--worker-dir DIR] [--socket PATH]
             [--vault-sealer=secret-service|passphrase-stdin|insecure-dev-file] [--log-level LEVEL]

| Setting | Meaning |
|---|---|
| `--data-dir` | State directory (default `$XDG_DATA_HOME/rws`): `rws.sqlite`, `vault.bin`, `relay/` (see Relay wake). |
| `--worker-dir` | Where `rws-vnc-worker`, `rws-rdp-worker`, `rws-mock-worker` live (default: next to `rws-core`). |
| `--socket` / `RWS_CORE_SOCKET` | API socket (default `<runtime dir>/core.sock`). |
| `RWS_RUNTIME_DIR` / `XDG_RUNTIME_DIR` | Runtime dir for the API socket and per-session worker sockets. Keep it short. |
| `--vault-sealer` | `secret-service` (default; if unavailable core runs with the vault locked), `passphrase-stdin` (one line on stdin, or `UnlockVaultRequest` later), `insecure-dev-file` (vault key UNPROTECTED on disk, logged as such; tests and demos only). |

Build with the real build path (the `build/` symlink breaks automoc includes for `libs/ipc`):
`scripts/dev.sh cmake -S . -B $(readlink -f build)/core ...`. Modules core needs:
`libs/base;libs/domain;libs/frame;schemas/proto;libs/ipc;libs/layout;libs/storage;libs/vault;libs/network;libs/wol;libs/clipboard;libs/projection;libs/seamless;libs/session;libs/input;libs/audio;apps/core;apps/cli;apps/companion`
(`rws::companion_client` comes from `apps/companion`, which needs `libs/projection`; `apps/cli` only for the tests
that run `rws`). `tools/mock-worker`, `tests/integration/core` and `tests/performance` are added from
`apps/core/CMakeLists.txt`.

## Commands (`InvokeCommand`)

| Class | Command ids |
|---|---|
| Sessions | `session.connect`, `session.reconnect`, `session.disconnect`, `session.wake` (`endpoint` = uuid, alias or name; empty = focused), `session.output.toggle`, `session.special_key.send` (`key`), `session.end_of_day` (`mode=keep\|disconnect_all\|disconnect_sensitive`; default = policy `end_of_day`), `endpoint.test` |
| Focus / workspace | `tile.focus.slot` (`slot`), `tile.focus.endpoint` (`endpoint`), `tile.focus.clear`, `workspace.activate` (`slot` or `name`), `topology.activate` (`name` or `id`) |
| Security | `security.shield` (`enabled=true/false` or `state=on/off/toggle`; no arg = on), `security.unshield`, `security.input.release`, `policy.get`, `policy.set` (`key`, `value`) |
| Clipboard | `clipboard.paste` (`entry`, `confirm=true`), `clipboard.confirm` (`request`, `allow=true\|false`), `clipboard.clear` |
| Audio | `audio.follow_focus`, `audio.pin.toggle` (`endpoint`, default focused), `audio.mute_all` (`state=on\|off\|toggle`), `audio.mix.toggle` (`endpoint`), `audio.status` |
| Forwarded to the shell as a `ui_command` StateEvent (Unavailable when no shell is subscribed) | `workspace.overview`, `workspace.edit.toggle`, `workspace.layout.save`, `palette.show`, `tile.focus.direction`, `tile.focus.previous`, `tile.focus.cycle_recent`, `tile.zoom.toggle`, `tile.move`, `tile.resize`, `tile.peek`, `tile.swap.direction`, `tile.pip.toggle`, `tile.fit.toggle`, `input.capture.escape`, `session.inspect`, `projection.inspect`, `clipboard.history` |
| Unsupported (explicit `ERROR_CODE_UNSUPPORTED`) | `endpoint.power.*`, `file.transfer`, `session.persistence.toggle`, `projection.stop`, `projection.focus` |

Unsupported requests: `ListVirtualDesktops`, `UpsertProjection`, `DeleteProjection`, import `dry_run`.

Policy keys (`policy.set`, persisted): `lock_policy` = `shielded_persistence` (default) \| `disconnect_sensitive` \|
`disconnect_all`; `sensitive_zones` = comma list of `personal,work,restricted,untrusted,custom` or `none`
(default `restricted`); `end_of_day` = `keep` (default) \| `disconnect_all` \| `disconnect_sensitive`;
`restore_on_start` = `true` (default) \| `false`; `controller_trust_zone` = `personal` (default) \| `work` \|
`production` \| `lab` \| `untrusted`.

## Session policy (§14)

- **Persistence** (`ConnectionProfile.persistence_policy`, decided by `rws::session::decidePersistence`):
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
- **Visibility tiers**: every `SetVisibility` carries `target_fps` from `rws::session::framePolicyFor`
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

## Relay wake (§18.3)

`RelayEnrolRequest{name, address, code}` (CLI: `rws relay enrol <host[:port]> --code-stdin [--name n]`) creates
this controller's relay identity on first use, proves the one-time code to `rws-companion` and pins its
certificate. State lives in `<data-dir>/relay/` (0700): `controller-cert.pem`, `controller-key.pem`,
`relays.json`, all 0600, behind `IRelayStore` (`relay_store.h`) so the store helper of `rws::companion_client`
can replace it. `ListRelays`, `DeleteRelay`; `WakeOnLanConfig.relay_id` (CLI `endpoint add --relay <name>`) or
`relay_address` of an enrolled relay selects it. `session.wake` then runs on `network::AsyncRunner`: relay
emission (`endpoint.wake_sent`, `mechanism=relay`) -> `PROBING` with bounded TCP probes (`wake_timeout_s`,
default 120 s) -> connect. A refusal (MAC not allow-listed, scope missing, pin mismatch, rate limit) ends the
session `OFFLINE` with `last_error` naming the relay, plus an `error` notification. Emission is never reported
as "awake".

## Shell contract

- `Hello`, then `Subscribe{include_snapshot, frame_notifications}`; the first event is the `Snapshot`.
  Pending identity / credential prompts are re-sent to a client when it subscribes.
- Surfaces: `StateEvent.surface_changed.surface.shm` (`shm_name`, size, stride, format, `buffer_count`,
  `generation`); also in `Session.surfaces`. A crashed worker yields `removed=true`, then a new surface on the
  same session id. `frame_ready` / `cursor_changed` only reach `frame_notifications` subscribers.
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
  persistence policy does not auto-reconnect.
- Clipboard (§16): remote copies become content-free `clipboard_offer` events (`offer_id` = broker entry).
  `clipboard.paste` targets the focused session. A cross-zone paste that needs approval returns
  `status=needs_confirmation, request=<id>` and raises `clipboard_confirmation{request_id, zones, size}`;
  answer with `clipboard.confirm {request, allow}` within 60 s. Denials are `PERMISSION_DENIED`. Lock clears
  the history. Controller-local clipboard:
  - controller -> broker: `ClientToCore.clipboard_offer{offer_id, formats}`; core asks the offering client with
    `StateEvent.clipboard_request{offer_id}`; reply `ClientToCore.clipboard_data{offer_id, data}`.
  - broker -> controller: `ClientToCore.clipboard_request{offer_id = entry or empty for current, confirmed}`
    -> `Response.clipboard_data` (subject to the trust matrix with zone `controller_trust_zone`).
- Topology: `ReportDisplayTopology` selects the stored profile (exact fingerprint, else `rws::layout`
  matching); an unknown arrangement derives and stores a profile (one zone per display, ultrawides split) and
  activates it; an uncertain match activates nothing and sends a notification. `UpsertTopology` (fingerprint
  always derived by core, zone ids assigned, rects validated), `ListTopologies` (`active` set),
  `DeleteTopology`, `topology.activate`, `topology_changed` events. Workspaces (`UpsertWorkspace`: zones,
  tiles, `topology_profile_id`) and topology profiles are part of `ExportData` / `ImportData`.

## Audio (§17)

`rws::audio::AudioPolicyCoordinator` owns the policy: follow focus by default, pins, mix, mute-all, mute on
shield / lock. Each directive becomes `SetAudioPolicy` for that session's worker (`FOLLOW_FOCUS` / `PINNED`
with `playback_enabled`, `MUTED`, or `DISABLED` when the session cannot play audio) and `Session.audio` for
the shell. Capability comes from the worker's capability snapshot: no `audio.playback` on a VNC session is
"Audio unavailable in this connection mode." and pin / mix on it return `UNSUPPORTED`.

## Diagnostics (§34)

`GetDiagnostics{include_audit, audit_limit, include_logs, include_names}`: counters, `SessionMetrics` per
session (worker metrics + core counters: reconnects, worker restarts, frames relayed, relay fps, input
forwarded / dropped, input routing latency avg / max, state duration, tier), audit rows, and a JSON document
(versions, database health, sanitised settings, topology description, capability snapshots, clipboard broker
state, recent core log lines when `rws-core` runs as a process). Redaction happens in core: never secrets,
clipboard contents or keystrokes; addresses, user names, MACs and relay hosts are removed; endpoint names
appear as `endpoint-N` aliases unless `include_names` is set. `rws diagnostics collect --output b.zip
[--include-names] [--no-audit]` bundles it.

## Mock worker

`rws-mock-worker` (profile protocol `PROTOCOL_FAKE`) is scripted through `protocol_options`; see the header of
`tools/mock-worker/main.cpp` (record file for received directives, control file for clipboard offers, remote
lock, drops; audio / protocol capability switches). Core-side test hook: `mock.probe_port` makes reachability
probes for a simulated endpoint target `127.0.0.1:<port>`.

## Tests

- `rws_core_integration_tests` (label `integration`): `core_test.cpp` (lifecycle, identity, credentials,
  restart, hostile input) and `core_features_test.cpp` (relay wake against the real `rws-companion`; lock /
  sleep over a private `dbus-daemon` with `rws-fake-login1`; persistence, tiers, end of day, morning restore,
  reboot reconnect; audio; clipboard; topology; diagnostics bundle scanned for planted secrets). Tests that
  need `rws-companion`, `rws` or D-Bus skip when those are not built. Real-endpoint smoke is opt-in via
  `RWS_SMOKE_VNC`, `RWS_SMOKE_RDP`, `RWS_SMOKE_PASSWORD`, `RWS_SMOKE_USER`, `RWS_SMOKE_VNC_AGENT`,
  `RWS_SMOKE_RDP_SIZE`.
- `rws_perf_workload`, `rws_perf_soak` (label `performance`): see `tests/performance/README.md`.
