# rws-core

Core daemon (design §20.2): local API server (`core_api.proto`), session manager / worker supervisor,
focus + input routing, shield, wake, clipboard brokerage. Static lib `rws_core_lib` + thin `main`.

## Run

    rws-core [--data-dir DIR] [--worker-dir DIR] [--socket PATH]
             [--vault-sealer=secret-service|passphrase-stdin|insecure-dev-file] [--log-level LEVEL]

| Setting | Meaning |
|---|---|
| `--data-dir` | State directory (default `$XDG_DATA_HOME/rws`): `rws.sqlite`, `vault.bin`. |
| `--worker-dir` | Where `rws-vnc-worker`, `rws-rdp-worker`, `rws-mock-worker` live (default: next to `rws-core`). |
| `--socket` / `RWS_CORE_SOCKET` | API socket (default `<runtime dir>/core.sock`). |
| `RWS_RUNTIME_DIR` / `XDG_RUNTIME_DIR` | Runtime dir for the API socket and per-session worker sockets. Keep it short. |
| `--vault-sealer` | `secret-service` (default; if unavailable core runs with the vault locked), `passphrase-stdin` (one line on stdin, or `UnlockVaultRequest` later), `insecure-dev-file` (vault key UNPROTECTED on disk, logged as such; tests and demos only). |

Build with the real build path (the `build/` symlink breaks automoc includes for `libs/ipc`):
`scripts/dev.sh cmake -S . -B $(readlink -f build)/core ...`. `tools/mock-worker` and
`tests/integration/core` are added from `apps/core/CMakeLists.txt`.

## Commands (`InvokeCommand`)

| Class | Command ids |
|---|---|
| Implemented | `session.connect`, `session.reconnect`, `session.disconnect`, `session.wake` (`endpoint` = uuid, alias or name; empty = focused), `session.output.toggle`, `session.special_key.send` (`key`), `security.shield` (`enabled=true/false` or `state=on/off/toggle`; no arg = on), `security.unshield`, `security.input.release`, `tile.focus.slot` (`slot`), `tile.focus.endpoint` (`endpoint`), `tile.focus.clear`, `workspace.activate` (`slot` or `name`), `clipboard.paste` (`confirm=true` after a `needs_confirmation` result), `clipboard.clear`, `audio.follow_focus`, `audio.mute_all` (toggle), `audio.pin.toggle`, `endpoint.test` |
| Forwarded to the shell as a `ui_command` StateEvent (Unavailable when no shell is subscribed) | `workspace.overview`, `workspace.edit.toggle`, `workspace.layout.save`, `palette.show`, `tile.focus.direction`, `tile.focus.previous`, `tile.focus.cycle_recent`, `tile.zoom.toggle`, `tile.move`, `tile.resize`, `tile.peek`, `tile.swap.direction`, `tile.pip.toggle`, `tile.fit.toggle`, `input.capture.escape`, `session.inspect`, `projection.inspect`, `clipboard.history` |
| Unsupported (explicit `ERROR_CODE_UNSUPPORTED`) | `endpoint.power.*`, `file.transfer`, `session.persistence.toggle`, `projection.stop`, `projection.focus` |

Unsupported requests: `ListVirtualDesktops`, `UpsertProjection`, `DeleteProjection`, relay-mediated wake
(WoL config naming a relay), controller-local clipboard messages, import `dry_run`.

## Shell contract

- `Hello`, then `Subscribe{include_snapshot, frame_notifications}`; the first event is the `Snapshot`.
  Pending identity / credential prompts are re-sent to a client when it subscribes.
- Surfaces: `StateEvent.surface_changed.surface.shm` (`shm_name`, size, stride, format, `buffer_count`,
  `generation`); also in `Session.surfaces`. A crashed worker yields `removed=true`, then a new surface on the
  same session id. `frame_ready` / `cursor_changed` only reach `frame_notifications` subscribers.
- Focus: `ReportFocus{session_id | tile_id}` or the focus commands; core always answers with `focus_changed`.
  Old target gets `ReleaseAllInput` first. Shield clears focus; unshield leaves it at none.
- Visibility: `ReportTileGeometry{tile_id (tile, session or endpoint id), visibility}`.
- Input: `ClientToCore.input`; dropped unless the session is focused, `CONNECTED_FOCUSED` and unshielded
  (`Session.input_enabled`).
- Lock: `ReportLockState{controller_locked}`; when built with Qt6DBus core also listens to logind
  `Session.Lock/Unlock` (own session), `Manager.PrepareForSleep` (sleep = shield; resume = immediate reconnect
  pass, shield and input target unchanged) and `org.freedesktop.ScreenSaver.ActiveChanged`.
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
  Unavailable/Timeout only. Stops on auth failure, identity mismatch and user disconnect.

## Mock worker

`rws-mock-worker` (profile protocol `PROTOCOL_FAKE`) is scripted through `protocol_options`; see the header of
`tools/mock-worker/main.cpp`.

## Tests

`rws_core_integration_tests` (label `integration`). Real-endpoint smoke is opt-in via `RWS_SMOKE_VNC`,
`RWS_SMOKE_RDP`, `RWS_SMOKE_PASSWORD`, `RWS_SMOKE_USER`, `RWS_SMOKE_VNC_AGENT`, `RWS_SMOKE_RDP_SIZE`.
