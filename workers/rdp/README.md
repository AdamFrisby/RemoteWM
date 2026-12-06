# workers/rdp — FreeRDP engine (design §25, feeds ADR 0003)

**Pinned/tested FreeRDP: 3.33.1** (`freerdp3`, `freerdp-client3`, `winpr3` via pkg-config, Ubuntu 26.04 packages in
`remotewm-dev`; or the same version built with H.264 by `scripts/freerdp-h264.sh`, see "H.264"). Linked as a library; `xfreerdp` is never executed. `RdpEngine::freerdpVersion()` (runtime) and
`freerdpBuildVersion()` (headers) expose the version for diagnostics/SBOM.

## Layout

| Path | Contents |
|---|---|
| `engine/include/remotewm/rdp/types.h` | `RdpConnectParams`, `SecureString`, `RdpCapabilities`, `RdpMetrics`, `RdpError`, cert/credential types |
| `engine/include/remotewm/rdp/frame_sink.h` | `IFrameSink` (+ `MemoryFrameSink` for tests/tools) |
| `engine/include/remotewm/rdp/engine.h` | `RdpEngine`, `RdpCallbacks` |
| `engine/include/remotewm/rdp/logic.h` | pure logic: settings plan (incl. gateway / monitors / drive), monitor-layout planner, pin check, key tracker, clipboard converters (UTF-16 text, HTML Format, DIB, PNG), read-only drive IRP filter, rect clamp/copy, resize debouncer, error map |
| `engine/include/remotewm/rdp/audio.h` | `IAudioSink` (engine -> host PCM), `AudioPlayer` (bounded queue + dedicated thread + gain/mute), `IAudioBackend`, PulseAudio backend factory |
| `engine/src/engine.cpp`, `settings_apply.cpp`, `error_map.cpp` | the only files that include FreeRDP/WinPR headers (compat module, §25.1). `settings_apply.h` is private; unit tests include it to assert the exact `rdpSettings` mapping |
| `engine/src/clip_convert.cpp`, `png_codec.cpp` | hardened clipboard converters; PNG through libpng's simplified API (optional) |
| `engine/include/remotewm/rdp/file_clip.h`, `src/file_clip.cpp` | clipboard files (ADR 0012): FileGroupDescriptorW encoder / strict decoder, FILETIME, range clamping, served-read accounting |
| `worker/file_clip_bridge.h` | core ↔ engine for clipboard files: descriptors from core (`FileClipboardFds`), drop by paste, remote file lists and range reads |
| `engine/src/audio_player.cpp`, `audio_pulse.cpp` | player thread; libpulse-simple backend (optional) |
| `tools/rdp_dump.cpp` | `remotewm-rdp-dump <host> <port> <user> [...]`, password from stdin only, writes a PPM + stats; `--audio --monitors --resize --drive --gateway` for probing |
| `tests/integration/rdp` | `run_rdp_integration.sh`: Xvfb + `freerdp-shadow-cli` (NLA, throwaway SAM). `run_xrdp_stack.sh`: private xrdp + Xvnc + xrdp-chansrv (+ PipeWire pulse null sink) for the rich-feature tests |

Optional build dependencies (both compile out cleanly; the corresponding capability is then false):
`libpulse-simple` (`-DREMOTEWM_RDP_AUDIO_PULSE=OFF` to disable) and `libpng` (`-DREMOTEWM_RDP_CLIPBOARD_PNG=OFF`).
`-DREMOTEWM_FREERDP_PREFIX=<prefix>` builds against a private FreeRDP install instead of the distro one (pkg-config
from `<prefix>/lib/pkgconfig`, `<prefix>/lib` in the RPATH of everything linking FreeRDP here).

## H.264 (RDPGFX AVC420 / AVC444)

Ubuntu 26.04's FreeRDP 3.33.1 has no H.264 decoder (`WITH_GFX_H264=OFF`). Some servers stream only H.264: **KDE's
KRdp 6.x refuses any client without AVC420 + YUV420**. The engine advertises AVC420, AVC444 and AVC444v2
(`FreeRDP_GfxH264/GfxAVC444/GfxAVC444v2`) exactly when the linked FreeRDP can decode them:

- `RdpEngine::h264Support()` (probed once): `built` = `WITH_GFX_H264=ON` in `freerdp_get_build_config()`, `decoder` =
  `h264_context_new(FALSE)` succeeds at runtime (for OpenH264 loaded at runtime: `libopenh264.so.8` was found).
  Both are required: advertising AVC without a decoder would make the server send frames nobody can decode.
- Protocol option **`rdp.gfx_h264=auto|off`** (default `auto`; anything else is logged and treated as `auto`).
  `remotewm-rdp-dump --h264 auto|off` does the same.
- Reported by `remotewm-rdp-worker --version` (`h264: available|unavailable (<detail>)`), the log lines
  `worker.h264_support` (start-up) and `worker.gfx_h264` (per Connect, with the reason) and
  `RdpCapabilities::gfxH264` (not in the proto capability object).

**Build route (OpenH264 via Cisco's binary; licences in `third_party/manifest.lock`):**

    scripts/freerdp-h264.sh all     # = image fetch build cisco
    scripts/freerdp-h264.sh worker /mnt/data/RemoteWM/build/<dir>   # REMOTEWM_MODULES = the worker set

- `image`: `remotewm-freerdp-h264` = `remotewm-dev` + a few `-dev` packages (`docker/freerdp-h264.Dockerfile`); `remotewm-dev` is
  untouched and FreeRDP is not baked into an image layer.
- `fetch` / `build`: FreeRDP 3.33.1 (sha256-pinned) + `third_party/patches/freerdp-3.33.1/*.patch`, client libraries
  only, `WITH_OPENH264=ON WITH_OPENH264_LOADING=ON`, no FFmpeg, RPATH `$ORIGIN`, installed in
  `/mnt/data/RemoteWM/freerdp-h264/prefix` (`REMOTEWM_FREERDP_H264_ROOT`). OpenH264 2.6.0 is compiled from source only to
  give FreeRDP headers to compile against; that library is never installed (source builds have no patent licence).
- `cisco`: the USER downloads Cisco's `libopenh264-2.6.0-linux64.8.so` (sha256/md5 pinned, checked against Cisco's
  signed md5 list) into `prefix/lib`, where FreeRDP's `dlopen` finds it through `$ORIGIN`. Without it the worker
  reports H.264 unavailable and keeps the non-H.264 path. `build` recreates the prefix: run `cisco` again after it.
- The worker binary runs on the host (Ubuntu 26.04) unchanged: `ldd remotewm-rdp-worker` shows the prefix's
  `libfreerdp3.so.3` / `libfreerdp-client3.so.3` / `libwinpr3.so.3`.
- The RemoteWM patch: OpenH264's decoder has no level 6.x limits and rejects KRdp's x264 stream (level 6.1:
  `ParseSps(): level_idx (61)`, every frame `dsNoParamSets`/`dsBitstreamError`, a white desktop). The patch clamps
  `level_idc` of each SPS to 5.2 before decoding (`openh264_clamp_sps_level` in `h264_openh264.c`).
- Alternative not taken: FFmpeg built LGPL-only (`--disable-gpl`, h264 decoder only) would avoid the patch but is a
  larger build and carries no patent licence; Ubuntu's own libavcodec is a GPL build and must not be linked.

Verified 2026-12-06 with the H.264 build: **KRdp 6.6 (Kubuntu 26.04 VM)**: AVC420 stream decoded, KDE desktop live in
remotewm-shell (`docs/testing/evidence/h264-krdp-shell.png`); each connection raises KRdp's portal consent dialog
("Allow restoring" is not honoured), which must be approved on the KDE console. **gnome-remote-desktop** and
**Windows 11 Enterprise 26100** (a throwaway clone): H.264 advertised, both confirm caps 10.7 and still choose
progressive / ClearCodec (no AVC from either in these VMs), desktops decode as before. Known: KRdp's limited-range YUV
is shown as full range (white = 235); a shell that attaches to a running KRdp session shows black until the remote
screen changes (KRdp does not answer the refresh request with a new key frame).

## Capability refusals are terminal

A server that refuses this client's capabilities is not retried: `classifyCapabilityRefusal` (`error_map.cpp`)
turns these disconnects into `RdpErrorKind::Capability` / `ErrorCode::Unsupported`, sent as
`ConnectionStateChanged{FAILED, retryable=false, detail="capability"}` (never `PermissionDenied`, which core would
treat as a credential problem, and never a `FatalProtocolError`):

- `ERRINFO_GRAPHICS_MODE_NOT_SUPPORTED`, `ERRINFO_GRAPHICS_SUBSYSTEM_FAILED`;
- `ERRINFO_RPC_INITIATED_DISCONNECT` within 10 s of the RDPGFX channel opening, with no `CapsConfirm` and no H.264
  in our `CapsAdvertise` (KRdp sets `ERRINFO_GRAPHICS_SUBSYSTEM_FAILED` but the client receives
  `ERRINFO_RPC_INITIATED_DISCONNECT` a few milliseconds after the channel opens).

Everything else (`ERRINFO_GRAPHICS_SUBSYSTEM_RESET_FAILED`, an RPC disconnect after the caps were confirmed or later
than 10 s, logoff, another connection taking over, licensing, network loss) keeps its previous, possibly retryable,
mapping. The message explains the cause, e.g. `the server requires H.264 (AVC420) graphics, which this build cannot
decode (FreeRDP without an H.264 decoder): it closed the connection right after the graphics capability exchange
(ERRINFO_RPC_INITIATED_DISCONNECT)`, or names `rdp.gfx_h264=off` when the profile disabled an available decoder.
Core ends the session OFFLINE with that `last_error` (verified against KRdp with the Ubuntu-FreeRDP worker:
`docs/testing/evidence/h264-item3-krdp-ubuntu-terminal.png`; mock-worker test
`FeatureRoutingTest.CapabilityRefusalEndsOfflineWithTheReasonAndIsNeverRetried`).

## Feature / verification matrix

"Verified" means an automated test in `tests/integration/rdp` observed the end-to-end property against that
server; everything else is listed as unverified, never assumed.

| Feature | Implementation | Capability reported when | Verified against | Not verified |
|---|---|---|---|---|
| **RemoteApp (RAIL)** (ADR 0011) | protocol option `seamless=rail` (core sends the effective value): `FreeRDP_RemoteApplicationMode`, FreeRDP's default handshake handler + `client_rail_server_start_cmd` (client status, language bar hidden, system parameters, Execute of the initial program); window orders -> `RailWindowTracker` (`rail.h`, Qt/FreeRDP-free, bounded, unit-tested with fake orders: roles top-level / dialog / popup / hidden, owner / modal, visible bounds, z-order and focus from Monitored Desktop, min/max info, icons from Window Icon / Cached Icon, app ids); window commands -> Activate, System Command (minimise / maximise / restore / close), Window Move (visible rect -> window rect); launches -> Client Execute (validated, arguments pre-quoted by core) | `seamless_windows` and `RailStatus{active}` after "desktop hooked" or the first window | **Windows 11 Enterprise 26100** (VM, rwsuser, NLA): Notepad, Calculator, Explorer launched, listed with titles / app ids / icons, close, resize, maximise, File menu popup, typing; `||notepad` -> program not found | Window minimise / restore commands, cloak, local move/size, snap arrange, language bar / IME, multi-monitor RemoteApp, Windows Server published aliases |
| RemoteApp pixels | RDPGFX stays on (Windows 11 ends RemoteApp sessions on the classic path); `UpdateWindowFromSurface` composes window-mapped surfaces into the desktop surface and hands each window's visible part to the worker, which publishes one sealed memfd ring per window (`FrameSurfaceCreated.window_id`); pointer input to such a window is window-local | per window, from its first GFX frame | Windows 11 (no bleed-through between overlapping windows, menus as own surfaces) | xrdp (it opens the rail channel but never sends the RAIL handshake: reported `refused`, `auto` falls back to the desktop) |
| Audio playback (§17.2, §25.8) | rdpsnd static + dynamic channel with our device plugin (`sys:remotewm`, resolved by a process-wide addin provider) -> `IAudioSink` -> `AudioPlayer` thread -> libpulse-simple. Per-session gain, mute, 400 ms bounded queue (overflow drops oldest), audio server retried every 2 s | `audio.playback` only after the server announced its rdpsnd formats | **xrdp 0.10.1 chansrv** (PCM 44.1 kHz stereo injected into chansrv's sink socket) played into **PipeWire's pulse server**, recorded from a null sink: peak 11999 of a 12000 tone at volume 1.0, 3001 at 0.25, silence when muted / Shielded. No-server state verified with an unreachable `PULSE_SERVER` | Real PulseAudio daemon; Windows servers; compressed formats (AAC/Opus are decoded by FreeRDP's DSP before our plugin, xrdp only offered PCM); device selection and latency settings are not exposed |
| Dynamic resolution (§25.4) | `DisplayControl` monitor-layout PDU; `ResizeDebouncer` (one outstanding, >= 5 s and >= 15 % area for automatic requests); 5 s timeout -> `DisplayRequestResult{TIMEOUT}` + refresh request | `video.dynamic_resolution` after `DisplayControlCaps` | **xrdp 0.10.1 + Xvnc** private stack: new ring announced before the old one is destroyed, first frame full, pixels on the new ring, old ring unlinked, X screen really resized, debounce / outstanding / invalid / unchanged answers. Also once against the shared endpoint `127.0.0.1:13389` (`RdpRich.Z_*`, 40 ms). Server that refuses the resize (`Xvnc -AcceptSetDesktopSize=0`): timeout reported, worker stays consistent, reconnect restores frames | Windows servers; xrdp itself stops sending updates after its failed resize, so "recovery" there is the reconnect |
| Multi-monitor (§25.5) | `planMonitorLayout` (1..16 monitors, even widths, one primary, no overlap, no gaps, limits) -> `FreeRDP_MonitorDefArray` at connect, Display Control layout at runtime. One desktop surface; layout reported as rects in surface pixels (`RemoteMonitorLayoutChanged`) | `video.multi_monitor` when the server accepted a >1 monitor layout or Display Control allows >1 monitors | **xrdp 0.10.1 + Xvnc**: two monitors at connect (secondary left of primary, xrdp log `#screens=2`, X screen 1824x768), runtime re-layout, fallback to one monitor | Mixed DPI / rotated monitors on Windows (RDP-010); per-monitor scale is sent but no server here honours it; no per-monitor surfaces |
| RDP Gateway (UC-110, §15.5) | `GatewayParams` -> `FreeRDP_Gateway*` (direct mode, HTTP+RPC transports, never "use same credentials", never bypass-local). Secret asked with `CREDENTIAL_KIND_GATEWAY_PASSWORD`; gateway certificate goes through the same `VerifyX509Certificate` path with ITS OWN pin / TOFU (`PeerIdentityObserved.gateway`). Consent-mandatory gateway messages fail with `Unsupported` | `RdpCapabilities::gateway` (not in the proto capability object) | Settings mapping unit-tested on a real `rdpSettings`; end to end only that an unreachable gateway fails the connection and never falls back to a direct connection | **Everything involving a real gateway**: authentication, certificate callback flags, pin mismatch behaviour, RDG/RPC transports. No gateway server was available |
| Rich clipboard (§16.5) | cliprdr with lazy fetch both ways: remote offers are announced as `ClipboardOffer` and fetched only on `ClipboardRequest`; controller offers are announced as a format list and core is asked (`ClipboardRequest`) only when the remote pastes (8 s answer timeout). Text (CF_UNICODETEXT), HTML (`HTML Format`), images (CF_DIB and registered `PNG`), always decoded and re-encoded | `clipboard.text/html/images` when cliprdr is ready (`images` also needs libpng) | **xrdp 0.10.1 chansrv**: text and images in both directions against a real X11 selection (Qt client), laziness, `max_bytes`, direction and allow-list changes at runtime | **HTML end to end** (chansrv has no HTML format; freerdp-shadow has no cliprdr): converters are unit-tested only. Windows servers. No HTML sanitising beyond UTF-8 validation: consumers must treat fragments as untrusted. File lists: see the next row |
| Clipboard files (ADR 0012) | Controller → remote: `FileGroupDescriptorW` + `Preferred DropEffect` (copy) from core's list, `FileContentsRequest` SIZE / RANGE served from the descriptors core passed, clamped to the declared sizes; drop by paste (RemoteApp activate, click, Ctrl+V). Remote → controller: the server's list decoded strictly, ranges pulled with `FileContentsRequest` RANGE (short answers completed, stale stream ids ignored, 10 s timeout). Advertises `CB_STREAM_FILECLIP_ENABLED`, `CB_FILECLIP_NO_FILE_PATHS`, `CB_HUGE_FILE_SUPPORT_ENABLED` | `clipboard.files` when cliprdr is ready, the server streams files and the clipboard direction allows it | **Windows 11** (RemoteApp Explorer and full desktop): paste of files, nested folders, a non-ASCII name and 1 GiB (~23 MB/s, Windows' copy and name-clash dialogs), Explorer copy → this computer; SHA-256 equal. xrdp advertises file streams (capability seen) | xrdp file paste into X11 apps (chansrv needs FUSE); no clip-data locking (a remote clipboard change during a pull fails it); an application that skips files leaves the transfer "available" |
| File transfer (§16.6) | rdpdr drive redirection of exactly one directory from `Connect.drive_redirection`; FreeRDP's drive device is wrapped: any other device (hot-plug etc.) is refused, and in read-only mode every write / create / delete / rename / truncate IRP is denied (`filterReadOnlyDriveIrp`) and opens are downgraded to read access | `drive_redirection` once rdpdr initialised our device (server sent "user logged on") or issued an IRP | **xrdp 0.10.1 chansrv**: channel negotiation, exactly one drive announced (`Detected remote drive 'Broker'`), capability gating, missing directory refused before connecting | **All file I/O, including the read-only enforcement**: chansrv needs FUSE to touch the drive and the test containers have none. The IRP filter is unit-tested on raw request bytes only |

Run the rich-feature tests (they need xrdp's compiled-in socket directory to be writable, otherwise they SKIP):

    REMOTEWM_DOCKER_ARGS="--tmpfs /run/xrdp:rw,mode=1777" scripts/dev.sh ctest --test-dir <build> -R rdp --output-on-failure

Target: `remotewm_rdp_engine` / `remotewm::rdp_engine` (Qt-free; FreeRDP is a PRIVATE dependency, no FreeRDP type leaks into headers).

## FreeRDP integration points used

- Context: `freerdp_client_context_new(RDP_CLIENT_ENTRY_POINTS)` with a custom context struct; `freerdp_connect`,
  `freerdp_get_event_handles` + `WaitForMultipleObjects` + `freerdp_check_event_handles`, `freerdp_disconnect`,
  `freerdp_client_context_free`; `freerdp_abort_connect_context` for stop-during-connect.
- `instance->PreConnect / PostConnect / PostDisconnect / LogonErrorInfo`.
- `instance->AuthenticateEx` — the only way credentials enter FreeRDP. `FreeRDP_Password` is never preloaded; the
  password is copied out of the caller's `SecureString` (which is wiped immediately), and wiped from `rdpSettings` in
  PostConnect and at teardown (`FreeRDP_Password` and `FreeRDP_GatewayPassword`). `GW_AUTH_*` reasons become
  `AuthReason::Gateway` when a gateway is configured; smartcard/FIDO reasons fail with `Unsupported`.
- Certificates: `FreeRDP_ExternalCertificateManagement=TRUE` + `instance->VerifyX509Certificate` is the primary path:
  it is called for every handshake, so neither FreeRDP's `known_hosts` store nor a system-CA-valid chain can bypass
  our pin. SHA-256 fingerprint via `freerdp_certificate_new_from_pem` / `freerdp_certificate_get_fingerprint_by_hash`.
  `VerifyCertificateEx` / `VerifyChangedCertificateEx` are also installed with the same policy (changed => fail
  closed) in case external management is ever disabled. Nothing is persisted by the engine; pin storage is the host's
  job. Policy: pin matches -> accept; pin differs -> `ErrorCode::IdentityMismatch` (callback result ignored); no pin ->
  host decides (TOFU), default reject. `IgnoreCertificate`/`AutoAcceptCertificate` are always false.
  Validity dates are not evaluated (pins/TOFU only, no chain): an **expired pinned certificate is accepted** (it is
  the same identity), which is what KRdp needs — its KCM-generated certificate is valid for one day and never
  renewed. A *replaced* certificate (new fingerprint) goes through core's identity review (`changed`). Verified
  against KRdp with an expired certificate (notAfter 2026-12-02): review, `remotewm endpoint trust`, then live
  (`docs/testing/evidence/h264-krdp-expired-cert-review.png`).
- Paint: `gdi_init(PIXEL_FORMAT_BGRX32)` software GDI; `update->BeginPaint/EndPaint/DesktopResize`; invalid regions from
  `gdi->primary->hdc->hwnd->cinvalid`, each clamped and bounds-checked before copy into the `IFrameSink` buffer.
  RDPGFX goes through `freerdp_client_OnChannelConnectedEventHandler` (software `gdi_graphics_pipeline_init`).
- Pointer: `graphics_register_pointer` (New/Free/Set/SetNull/SetDefault/SetPosition), shape converted with
  `freerdp_image_copy_from_pointer_data` to BGRA32 (max 384x384).
- Input: `freerdp_input_send_keyboard_event`, `_unicode_keyboard_event`, `_mouse_event`, `_extended_mouse_event`,
  `_rel_mouse_event`.
- Channels (PubSub `ChannelConnected/Disconnected`): `disp` (`DisplayControlCaps`, `SendMonitorLayout`), `cliprdr`
  (MonitorReady, ClientCapabilities, Client/ServerFormatList(+Response), FormatDataRequest/Response with
  CF_UNICODETEXT, CF_DIB and the registered formats `HTML Format` / `PNG`). Output suppression:
  `gdi_send_suppress_output`; refresh: `update->RefreshRect`.
- Sub-plugins: `freerdp_register_addin_provider` installs `addinProvider`, which serves `rdpsnd`/`remotewm`
  (`rdpsndDevicePlugin`: FormatSupported = 16-bit PCM only, so FreeRDP's DSP decodes everything else; Open / Play /
  Close / ServerFormatAnnounce) and wraps the built-in `drive` `DeviceServiceEntry` (`DEVICE::IRPRequest/Init/Free`
  hooks); everything else is delegated to `freerdp_channels_load_static_addin_entry`. The provider is process-wide
  and re-registered after every `freerdp_client_context_new` (which resets it).
- Monitors: `freerdp_settings_set_monitor_def_array_sorted`, `FreeRDP_UseMultimon` (never `ForceMultimon`).
- Gateway: `FreeRDP_Gateway*` settings, `instance->PresentGatewayMessage`, `VERIFY_CERT_FLAG_GATEWAY`.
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
- Exceptions to the engine-thread rule: `IAudioSink` and the drive IRP guard may be entered from FreeRDP's own
  channel threads; both only touch thread-safe state (`AudioPlayer` queue, atomics, `post()`).
- No exception crosses a C callback (every trampoline is `try/catch(...)`).
- `IFrameSink::resize()` hands the engine a destination buffer valid until the next `resize()`; FreeRDP keeps its own
  primary surface, only damaged rects are copied.

## Honest gaps

- See the "Not verified" column above. In short: RDP Gateway, HTML clipboard and drive file I/O (incl. read-only
  enforcement) have never met a real peer. Against Windows 11 verified: NLA, input, clipboard both ways, dynamic
  resolution, RemoteApp; **audio from Windows did not negotiate** (the server opened AUDIO_PLAYBACK_DVC but never
  sent its formats to our client in the test VM; cause not found), multi-monitor not tried.
- Smart card, Kerberos-specific options, client certificates: `Unsupported`. Microphone (audin) is never enabled.
- With device redirection enabled and audio disabled FreeRDP itself adds an rdpsnd channel with its `fake` backend
  (Windows requires rdpsnd next to rdpdr); `audio.playback` stays false because our device never sees the server.
- `libpulse-simple` cannot disable PulseAudio's client-side autospawn; with PipeWire or `autospawn = no` this is moot.
- The addin provider is process-wide: two engines connecting at the same instant in one process (tests only; a
  worker has one) could race on its registration.
- FreeRDP logs `drive_free: WaitForSingleObject failed` at disconnect when a drive is redirected with synchronous
  channels (no worker thread exists to wait for); harmless.
- RTT is not available (always `nullopt`); bytes in/out are sampled at disconnect.
- `freerdp-shadow-cli` 3.33.1 on Xvfb negotiates neither rdpgfx, disp, cliprdr nor rdpsnd; those are covered by the
  xrdp stack instead. GFX decode and pointer shapes are exercised there but not asserted pixel-exactly. 4K untested.
- H.264 GFX needs the optional FreeRDP build (see "H.264"); with the distro FreeRDP it is never advertised.

## remotewm-rdp-worker (`worker/main.cpp`)

`remotewm-rdp-worker --session-id <uuid> --ipc <socket> --token-stdin [--fd-rings | --legacy-shm]
[--allow-inline-credentials | --forbid-inline-credentials]` per `docs/protocol/worker-launch.md`.
Built only when `libs/ipc`, `libs/frame`, `libs/vault` (after `libs/ipc`: `remotewm::vault_ipc`), `libs/input` and
`schemas/proto` are configured
(`REMOTEWM_MODULES="libs/base;schemas/proto;libs/ipc;libs/frame;libs/vault;libs/input;workers/rdp;tests"`).

- fd transport (`docs/protocol/fd-transport-migration.md`, security review 2026-12-05 findings 3 and 4), same switches
  and names as `remotewm-vnc-worker`. Two constants at the top of `worker/main.cpp` hold the transition defaults:
  - `kFdRingsByDefault` (now `true`): frame rings are sealed memfds; `--legacy-shm` / `REMOTEWM_FD_RINGS=0` select named
    POSIX shm for tests (the command line wins). In fd mode each ring is a sealed
    memfd (`FrameRingWriter::createMemfd`), duplicated on the engine thread into the cross-thread `SurfaceEvent` and
    sent as the single descriptor of `FrameSurfaceCreated{ring_fd_attached}`; `WorkerHello.publishes_fd_rings` says
    which mode is active.
  - `kInlineCredentialsByDefault` (now `false`): `ProvideCredential.inline_secret` is refused unless
    `--allow-inline-credentials` (test use only).
  The one-shot descriptor (`credential_fd_passed`, `remotewm::vault::receiveCredential`) is always accepted
  (`WorkerHello.accepts_fd_credentials`), for the session credential and the gateway credential alike. A refused or
  malformed credential fails the attempt at once with `Cancelled` (`worker.credential_rejected` in the log).
  Secret copies: `vault::SecureBuffer` (zeroised + freed right after the copy) -> `rdp::SecureString` (wiped by the
  engine after it is handed to FreeRDP). The hello (token) is sent with `sendSensitive`.

- Qt main thread owns IPC and worker state. Engine callbacks only queue lambdas to it (`QMetaObject::invokeMethod`,
  queued); stale callbacks of a replaced engine are dropped by an epoch counter.
- The engine thread blocks on core only for `AuthenticationRequested` -> `ProvideCredential` and
  `PeerIdentityObserved` -> `CertificateDecision` (TOFU, no pin), each bounded to 120 s and cancelled on
  Disconnect/Shutdown/IPC close. Timeout or `cancelled` => connection fails (`Cancelled`; unverified first-use identity => `PermissionDenied` "unverified", never `IdentityMismatch`, which is reserved for a differing core pin). With no pin core is always asked unless the level is `REQUIRE_VERIFIED`.
- `RingSink` implements `IFrameSink` on `remotewm::frame::FrameRingWriter` (3 buffers, BGRX): `beginFrame(PreserveLatest)`
  per paint, damaged rects copied straight into the ring slot, `publish(rects)`; `FrameReady` is coalesced
  (latest wins, `full=true` when frames were merged). Real size change => new ring generation, `FrameSurfaceCreated`
  then `FrameSurfaceDestroyed` for the old one; a same-size server re-activation keeps the ring.
- Pin mismatch: `PeerIdentityObserved{changed_from_pinned, request_id=0}` then `ConnectionStateChanged{FAILED,
  IDENTITY_MISMATCH}`; no credential request is ever issued. `SECURITY_LEVEL_REQUIRE_VERIFIED` without a pin is
  rejected (certificate chains are not evaluated; only pins/TOFU).
- After a failure/disconnect the worker stays alive and waits for a new `Connect`; it exits on `Shutdown`
  (`WorkerExiting`) or when the IPC connection closes (ring unlinked / memfd closed, keys released).
- Audio: the worker owns one `rdp::AudioPlayer` (PulseAudio/PipeWire-pulse, its own thread; never the engine or Qt
  thread). rdpsnd is negotiated unless the profile sets protocol option `rdp.audio=off` or no backend is built.
  Audible only when `SetAudioPolicy` (or `Connect.audio_policy`) has `playback_enabled` with mode FOLLOW_FOCUS or
  PINNED and the tier is not Shielded; otherwise PCM is discarded and the audio-server stream is released.
  `AudioPolicy.volume` is the per-session gain (0/unset = 1.0). Every state change is an `AudioFormatChanged`
  (`output_state` IDLE / PLAYING / MUTED / NO_AUDIO_SERVER / NOT_BUILT, counters, `detail`); a missing audio server
  is never a session error and is retried while audio flows.
- Display: `RequestResolution` with `display.monitors` (>1) sends a monitor layout, otherwise a resize;
  `automatic=true` applies the §25.4 guard. Each request gets exactly one `DisplayRequestResult`. The layout in
  effect is published as `RemoteMonitorLayoutChanged` (rects in surface pixels, `matches_request`).
- Clipboard: lazy both ways (see the matrix). Text follows `ClipboardPolicy.direction`; HTML and images also need
  `allow_html` / `allow_images`. Caps: `max_bytes` (default 4 MiB) for text/HTML; images are limited by `max_bytes`
  if set, else 32 MiB, and always by the IPC message limit minus 64 KiB (so ~4 MiB with the default limit).
- Gateway: `Connect.gateway_host/port/username/domain/gateway_pinned_fingerprint_sha256`; drive redirection:
  `Connect.drive_redirection`. Capabilities `drive_redirection(_read_only)` reflect negotiation.
- RemoteApp (ADR 0011): `seamless=rail` (+ `rail.initial*` from core). `RailStatus` (negotiating / active /
  refused), RAIL windows as `WindowAdded/Changed/Removed` (`rect` = visible bounds, desktop pixels; app id ->
  `wm_class`), `WindowIconData` per icon serial, `LaunchRemoteApp` -> `RemoteAppLaunchResult`, `WindowCommand`
  (focus, close, minimise, maximise, restore, move, resize, move+resize). Per-window rings only with memfd rings.
- Clipboard files (ADR 0012): `FileClipboardOffer` + `FileClipboardFds` (descriptors, ≤ 4 per message) →
  `RdpEngine::setClipboardFiles` once every descriptor is there → `FileClipboardStatus` (announced, pasted,
  serving with bytes / reads / files read to their end, replaced, failed); `RemoteFileList` (16-byte list id per
  announcement) and `RemoteFileRead` → `RdpEngine::requestRemoteFile` → `RemoteFileData`. The worker never opens a
  path; the capability is reported only while the profile's clipboard direction allows a direction.
- Not implemented: per-monitor surfaces, audio capture.
