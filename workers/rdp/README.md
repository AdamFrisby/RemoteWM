# workers/rdp — FreeRDP engine (design §25, feeds ADR 0003)

**Pinned/tested FreeRDP: 3.33.1** (`freerdp3`, `freerdp-client3`, `winpr3` via pkg-config, Ubuntu 26.04 packages in
`rws-dev`). Linked as a library; `xfreerdp` is never executed. `RdpEngine::freerdpVersion()` (runtime) and
`freerdpBuildVersion()` (headers) expose the version for diagnostics/SBOM.

## Layout

| Path | Contents |
|---|---|
| `engine/include/rws/rdp/types.h` | `RdpConnectParams`, `SecureString`, `RdpCapabilities`, `RdpMetrics`, `RdpError`, cert/credential types |
| `engine/include/rws/rdp/frame_sink.h` | `IFrameSink` (+ `MemoryFrameSink` for tests/tools) |
| `engine/include/rws/rdp/engine.h` | `RdpEngine`, `RdpCallbacks` |
| `engine/include/rws/rdp/logic.h` | pure logic: settings plan, pin check, key tracker, clipboard UTF conversion, rect clamp/copy, resize debouncer, error map |
| `engine/src/engine.cpp`, `error_map.cpp` | the only files that include FreeRDP/WinPR headers (compat module, §25.1) |
| `tools/rdp_dump.cpp` | `rws-rdp-dump <host> <port> <user> [...]`, password from stdin only, writes a PPM + stats |
| `tests/integration/rdp` | real-server test: Xvfb + `freerdp-shadow-cli` (NLA, throwaway SAM) |

Target: `rws_rdp_engine` / `rws::rdp_engine` (Qt-free; FreeRDP is a PRIVATE dependency, no FreeRDP type leaks into headers).

## FreeRDP integration points used

- Context: `freerdp_client_context_new(RDP_CLIENT_ENTRY_POINTS)` with a custom context struct; `freerdp_connect`,
  `freerdp_get_event_handles` + `WaitForMultipleObjects` + `freerdp_check_event_handles`, `freerdp_disconnect`,
  `freerdp_client_context_free`; `freerdp_abort_connect_context` for stop-during-connect.
- `instance->PreConnect / PostConnect / PostDisconnect / LogonErrorInfo`.
- `instance->AuthenticateEx` — the only way credentials enter FreeRDP. `FreeRDP_Password` is never preloaded; the
  password is copied out of the caller's `SecureString` (which is wiped immediately), and wiped from `rdpSettings` in
  PostConnect and at teardown. Gateway/smartcard/FIDO reasons fail with `Unsupported`.
- Certificates: `FreeRDP_ExternalCertificateManagement=TRUE` + `instance->VerifyX509Certificate` is the primary path:
  it is called for every handshake, so neither FreeRDP's `known_hosts` store nor a system-CA-valid chain can bypass
  our pin. SHA-256 fingerprint via `freerdp_certificate_new_from_pem` / `freerdp_certificate_get_fingerprint_by_hash`.
  `VerifyCertificateEx` / `VerifyChangedCertificateEx` are also installed with the same policy (changed => fail
  closed) in case external management is ever disabled. Nothing is persisted by the engine; pin storage is the host's
  job. Policy: pin matches -> accept; pin differs -> `ErrorCode::IdentityMismatch` (callback result ignored); no pin ->
  host decides (TOFU), default reject. `IgnoreCertificate`/`AutoAcceptCertificate` are always false.
- Paint: `gdi_init(PIXEL_FORMAT_BGRX32)` software GDI; `update->BeginPaint/EndPaint/DesktopResize`; invalid regions from
  `gdi->primary->hdc->hwnd->cinvalid`, each clamped and bounds-checked before copy into the `IFrameSink` buffer.
  RDPGFX goes through `freerdp_client_OnChannelConnectedEventHandler` (software `gdi_graphics_pipeline_init`).
- Pointer: `graphics_register_pointer` (New/Free/Set/SetNull/SetDefault/SetPosition), shape converted with
  `freerdp_image_copy_from_pointer_data` to BGRA32 (max 384x384).
- Input: `freerdp_input_send_keyboard_event`, `_unicode_keyboard_event`, `_mouse_event`, `_extended_mouse_event`,
  `_rel_mouse_event`.
- Channels (PubSub `ChannelConnected/Disconnected`): `disp` (`DisplayControlCaps`, `SendMonitorLayout`), `cliprdr`
  (MonitorReady, ClientCapabilities, Client/ServerFormatList(+Response), FormatDataRequest/Response, CF_UNICODETEXT
  only). Output suppression: `gdi_send_suppress_output`; refresh: `update->RefreshRect`.
- Errors: `freerdp_get_last_error` -> `mapFreeRdpError` (`RdpErrorKind`: authentication / network / identity / licence /
  security / timeout / server_disconnect / cancelled / access_denied). Errors raised by our own callbacks (identity,
  cancelled credentials, sink failure) override FreeRDP's generic code.

## Threading / ownership

- One `RdpEngine` == one connection == one engine thread. `start()` may be called once; reconnect = new engine
  (auto-reconnect is disabled in FreeRDP; policy belongs to the caller).
- The `rdpContext` is created, used and freed only on the engine thread. Public methods are thread-safe: they push
  closures to a mutex-protected queue and signal a WinPR event that is part of the wait set. `requestResize` waits
  (<= 2 s) for the engine thread's verdict.
- `FreeRDP_SynchronousStaticChannels/DynamicChannels` are set so channel callbacks run on the engine thread; host-facing
  clipboard/capability callbacks are additionally re-posted to the engine queue, and paint is guarded by a mutex.
- All `RdpCallbacks` and `IFrameSink` methods are invoked on the engine thread, never after `stop()` returns.
  `onCredentials` / `onCertificate` may block (e.g. on IPC) — `stop()` cannot interrupt a blocked host callback.
- No exception crosses a C callback (every trampoline is `try/catch(...)`).
- `IFrameSink::resize()` hands the engine a destination buffer valid until the next `resize()`; FreeRDP keeps its own
  primary surface, only damaged rects are copied.

## Honest gaps

- Audio (rdpsnd) not implemented: `capabilities().audioPlayback` is always false.
- Multi-monitor: `RdpConnectParams::multiMonitor` and `requestMonitorLayout(>1)` return `Unsupported`.
- RDP Gateway, smart card, Kerberos-specific options: `Unsupported`.
- RTT is not available (always `nullopt`); bytes in/out are sampled at disconnect.
- Clipboard is eager-fetch text only; origin tokens/loop prevention live in the clipboard broker, not here.
- The integration server (`freerdp-shadow-cli` 3.33.1 on Xvfb) negotiated neither rdpgfx, disp nor cliprdr in our run,
  so display-control resize, clipboard transfer, GFX decode and pointer shapes are implemented but NOT yet verified
  against a real server; Windows endpoints and 4K are untested.
- H.264 GFX is off by default (`gfxH264=false`).

## rws-rdp-worker (`worker/main.cpp`)

`rws-rdp-worker --session-id <uuid> --ipc <socket> --token-stdin` per `docs/protocol/worker-launch.md`.
Built only when `libs/ipc`, `libs/frame`, `libs/input` and `schemas/proto` are configured
(`RWS_MODULES="libs/base;schemas/proto;libs/ipc;libs/frame;libs/input;workers/rdp;tests"`).

- Qt main thread owns IPC and worker state. Engine callbacks only queue lambdas to it (`QMetaObject::invokeMethod`,
  queued); stale callbacks of a replaced engine are dropped by an epoch counter.
- The engine thread blocks on core only for `AuthenticationRequested` -> `ProvideCredential` and
  `PeerIdentityObserved` -> `CertificateDecision` (TOFU, no pin), each bounded to 120 s and cancelled on
  Disconnect/Shutdown/IPC close. Timeout or `cancelled` => connection fails (`Cancelled`; unverified first-use identity => `PermissionDenied` "unverified", never `IdentityMismatch`, which is reserved for a differing core pin). With no pin core is always asked unless the level is `REQUIRE_VERIFIED`.
- `RingSink` implements `IFrameSink` on `rws::frame::FrameRingWriter` (3 buffers, BGRX): `beginFrame(PreserveLatest)`
  per paint, damaged rects copied straight into the ring slot, `publish(rects)`; `FrameReady` is coalesced
  (latest wins, `full=true` when frames were merged). Real size change => new ring generation, `FrameSurfaceCreated`
  then `FrameSurfaceDestroyed` for the old one; a same-size server re-activation keeps the ring.
- Pin mismatch: `PeerIdentityObserved{changed_from_pinned, request_id=0}` then `ConnectionStateChanged{FAILED,
  IDENTITY_MISMATCH}`; no credential request is ever issued. `SECURITY_LEVEL_REQUIRE_VERIFIED` without a pin is
  rejected (certificate chains are not evaluated; only pins/TOFU).
- After a failure/disconnect the worker stays alive and waits for a new `Connect`; it exits on `Shutdown`
  (`WorkerExiting`) or when the IPC connection closes (ring unlinked, keys released).
- Not implemented: fd-passed credentials (`credential_fd_passed` is treated as cancelled), audio, seamless
  windows / `WindowCommand`, multi-monitor.
