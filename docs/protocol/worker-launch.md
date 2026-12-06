# Worker launch and runtime contract (binding for rws-core and all workers)

Design refs: §20.2, §23.2, §24. Messages are defined in `schemas/proto/worker_control.proto` /
`frame_transport.proto`; transport is `rws::ipc` (u32-LE length-prefixed protobuf over a per-user Unix socket; messages may carry file
descriptors, see "Descriptors on the control channel"). The migration from the name/inline paths is complete
(`docs/protocol/fd-transport-migration.md`, kept as a record): sealed memfd rings and one-shot credential descriptors
are the defaults of `rws-vnc-worker`, `rws-rdp-worker` and `rws-mock-worker`.

## Launch
1. Core generates a session id and a random token (`rws::ipc::generateToken`), and listens with an `rws::ipc::Server`
   on `rws::ipc::workerSocketPath(sessionId)`.
2. Core starts the worker executable found next to its own binary:
   `rws-vnc-worker | rws-rdp-worker | rws-mock-worker  --session-id <uuid> --ipc <socket-path> --token-stdin`
   and writes the token to the child's **stdin** as lowercase hex followed by `\n`, then closes stdin.
   Tokens and credentials never appear in argv or the environment.
3. The worker connects, sends `WorkerToCore{hello}` (token, session id, schema version, `accepts_fd_credentials`,
   `publishes_fd_rings`). Core verifies peer uid (SO_PEERCRED) + token (`verifyWorkerHello`) and answers
   `WorkerHelloReply`. On rejection core disconnects. A hello without `accepts_fd_credentials` is rejected
   (`UNSUPPORTED`; the session goes `OFFLINE` and is not retried) unless core runs with the test switch
   `--allow-inline-worker-credentials`.
4. Core sends `Connect` with non-secret settings only.

## Credentials
The worker asks with `AuthenticationRequested` only when the protocol actually needs a secret. Core answers with
`ProvideCredential`. **The secret never travels on the control channel** (security review 2026-12-05 finding 3,
AUTH-006/007). The contract is the one-shot descriptor:

1. Core calls `rws::vault::sendCredentialOneShot(workerConnection, coreToWorker, std::move(secret))`
   (`rws/vault/credential_delivery.h`, target `rws::vault_ipc`). It creates a `rws::vault` one-shot channel (anonymous
   one-directional AF_UNIX socketpair), sends `ProvideCredential{secret: credential_fd_passed = true}` with the channel's
   read end attached to **that very message** (exactly one descriptor, see "Descriptors on the control channel"), writes
   the secret once (`"RWS1" | u32 length LE | bytes`, then EOF) and closes its end. Secrets are capped at 64 KiB.
2. The worker takes the message's descriptors and calls `rws::vault::receiveCredential(provideCredential, fds)`, which
   checks that exactly one descriptor is attached, that it is an AF_UNIX stream socket whose peer is the same uid, and
   reads the secret straight into a `rws::vault::SecureBuffer` (mlock'd, zeroised on free). A channel that closes without
   a secret, a wrong descriptor count/kind, trailing data or a timeout (5 s) fails the authentication attempt; it is
   never retried on the same descriptor.
3. The worker hands the bytes to the protocol library, wipes its own copy, and never logs it.

`ProvideCredential.inline_secret` is **test-only**. `receiveCredential` refuses it (`PermissionDenied`, bytes wiped)
unless the caller passes `InlineSecretPolicy::AllowForTestsOnly`; a worker may do that only behind an explicit test
switch that core never sets in production (`--allow-inline-credentials` on the worker command line). Core only
sends it when started with `--allow-inline-worker-credentials` (tests) to a worker that did not declare
`accepts_fd_credentials`; without that switch such a worker never gets past its hello. Test harnesses call
`sendCredentialInlineForTests`, which sends through `Connection::sendSensitive` (the serialised frame is zeroised once
written).
`cancelled = true` (or no secret variant) means the user declined / no credential is available.

Any other message that contains secret material (e.g. client → core `SetCredential`, `UnlockVault`) must be sent with
`Connection::sendSensitive` / `Client::sendSensitive`.

## Identity
The worker reports `PeerIdentityObserved` (certificate/host-key fingerprint, whether transport is encrypted) and waits
for `CertificateDecision` before authenticating when the security level requires a decision. A pinned fingerprint that
does not match => worker reports the mismatch and disconnects (fail closed, UC-017). Core never auto-accepts a change.

## Frames
The worker owns an `rws::frame::FrameRingWriter` per surface, created with **`FrameRingWriter::createMemfd(w, h, 3)`**:
an anonymous memfd, sized once and sealed with `F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL` (security review 2026-12-05
finding 4). The ring has no name anywhere; it can never be truncated or resized, so mapping it cannot SIGBUS.

- Worker → core: `FrameSurfaceCreated{ring_fd_attached = true, shm_name = "", width, height, stride, pixel_format,
  buffer_count, shm_size_bytes, generation}` sent with `sendWithFds(msg, {writer.fd()})` — exactly one descriptor, the
  sealed memfd. Then `FrameReady` per published frame (coalesced; latest wins). On remote resize the worker creates a
  NEW ring (new memfd, `generation + 1`), announces it, then announces `FrameSurfaceDestroyed` for the old generation
  and destroys the old writer. Nothing needs unlinking, also not after a worker crash.
- Core: rejects the worker unless exactly one descriptor is attached, `ring_fd_attached` is set, `shm_name` is empty
  and `rws::frame::checkRingFd(fd, shm_size_bytes)` passes (sealed memfd of the announced size); this is mandatory for
  a worker whose hello declared `publishes_fd_rings` (a named announcement is only taken from a worker that did not:
  test workers). It keeps the descriptor for the lifetime of the surface and forwards the announcement to the one
  **ring reader** (the latest subscriber with `SubscribeRequest.accepts_fd_rings`) as
  `StateEvent{surface_changed}` **with a duplicate of the descriptor attached** (`sendWithFds` duplicates per call).
  A shell that subscribed without `accepts_fd_rings` is not told about fd-only surfaces at all (not in
  `Session.surfaces` either) and receives one warning notification saying so.
  A `FrameSurfaceCreated` embedded in a message that carries no descriptor (`Snapshot`, `SessionChanged`) has
  `ring_fd_attached = false`; a late subscriber therefore receives, right after its `Snapshot`, one
  `surface_changed` event per live surface, each carrying that surface's descriptor.
- Shell: opens the ring with `FrameRingReader::openFd(fd)` (via `rws::render::ShmFrameSource`), which refuses
  anything that is not a memfd with all three seals, whose size differs from the size implied by its header, or whose
  header fails validation, and treats all per-frame metadata as untrusted. Header and pixels are mapped read-only;
  only the 64 KiB control page (slot pin / frame acknowledgement) is mapped read-write.

Pixel data never passes through protobuf. One ring has exactly one writer and ONE reader.
The named POSIX-shm mode (`FrameRingWriter::create(name, ...)` / `FrameRingReader::open(name)`, `shm_name` non-empty)
remains only for tests and local tools (`rws-frame-pattern`); `open(name)` accepts only objects owned by the calling
uid with mode `0600`. Production components neither create nor accept named rings.

## Descriptors on the control channel
`rws::ipc::Connection` carries file descriptors with individual messages (`SCM_RIGHTS`):
- Wire format: the u32-LE frame header holds the payload length in bits 0–28 and the number of attached descriptors
  (0–4) in bits 29–31; a message without descriptors is byte-identical to the plain length-prefixed format.
- The sender writes a descriptor-carrying frame with its own `sendmsg()`, descriptors attached to the frame's first
  byte. The receiver queues descriptors in arrival order and hands each completed frame exactly as many as its header
  declares. Missing descriptors, descriptors outside a frame that declares them, more than 4 at once (`MSG_CTRUNC`) are
  protocol violations: the connection is dropped.
- Received descriptors are `O_CLOEXEC` and belong to the message they arrived with: a handler claims them with
  `takeReceivedFds()` (or `onMessageWithFds`) *during* delivery; anything unclaimed is closed when the handler returns.
- Only two message kinds carry descriptors: `FrameSurfaceCreated` (1: the ring) on worker → core and inside
  `StateEvent.surface_changed` on core → shell, and `ProvideCredential{credential_fd_passed}` (1: the one-shot channel)
  on core → worker. A descriptor on any other message is ignored and closed.
- `rws::ipc::sendFd/recvFd` (raw helpers) must not be used on a `Connection`'s socket.

## Input
Shell -> core (`ClientToCore.input`) -> focused session's worker (`CoreToWorker.input`). Core drops input unless the
session is input-eligible (fully ready, not shielded). Workers track pressed keys/buttons and release them on
`ReleaseAllInput`, on disconnect, and before exit.

## Display requests
`RequestResolution` is always answered with exactly one `DisplayRequestResult{applied, error, width, height}` (both
real workers and the mock): applied + the new size, or `applied = false` with the reason (`UNSUPPORTED` when the
server has no resize extension, `PERMISSION_DENIED` / `RESOURCE_EXHAUSTED` / `INVALID_ARGUMENT` for a refusal,
`TIMEOUT` when the server never answers, `UNAVAILABLE` while another request is outstanding or not connected) and the
current size. Never silence.

## Lifecycle
Workers emit `ConnectionStateChanged`, `CapabilitiesChanged` (only what was actually negotiated), `MetricsUpdated`
(~1 Hz), `FatalProtocolError`, and `WorkerExiting`. Every event carries schema version, session id, a monotonically
increasing sequence and a monotonic timestamp. A worker exits when its IPC connection closes (no orphan sessions)
or on `Shutdown`. Reconnect policy lives in core: after a transport drop the worker reports the state and waits for
a new `Connect` (or exits and is relaunched). Worker crash affects one session only.

## Protocol options (non-secret, `Connect.protocol_options`)
Selected options the workers honour; unknown keys are ignored.

| Option | Worker | Values | Meaning |
|---|---|---|---|
| `vnc.apple_auth` | VNC | `off` \| `dh` (default) \| `rsa` | Apple Remote Desktop authentication to macOS Screen Sharing: `dh` = type 30 (Diffie-Hellman), `rsa` = type 33 (RSA key exchange), `off` = never offer it. The username is the macOS account name and the secret its login password (not a VNC password). Apple auth protects the password against passive eavesdropping only: the session itself is NOT encrypted, so off loopback / a tunnel it is only allowed when the profile's `SecurityPolicy.level` is `SECURITY_LEVEL_ALLOW_UNENCRYPTED` (CLI `endpoint add --allow-unencrypted`), else the connection fails with `insecure_transport_refused`. |
| `vnc.approval_timeout_s` | VNC | 5 .. 600 (default 120) | How long the worker waits while macOS asks someone at the Mac to allow screen sharing. Meanwhile it reports `ConnectionStateChanged{AUTHENTICATING, detail = "waiting_for_remote_approval: ..."}`; core forwards that as `Session.connect_detail` and the shell shows "Waiting for someone at the Mac to allow screen sharing…" with Cancel (`session.disconnect`). |
| `seamless` | RDP | `rail` \| `auto` \| `off` (default) | RemoteApp (RAIL, ADR 0011). Core sends the effective value (`auto` becomes `rail` only when the profile pins RemoteApps, `off` after a refusal). The worker reports `RailStatus`, RAIL windows as `WindowAdded/Changed/Removed` (crops of the desktop surface), answers `LaunchRemoteApp` with `RemoteAppLaunchResult` and executes `WindowCommand`s. |
| `rail.initial`, `rail.initial_dir`, `rail.initial_args` | RDP | program / directory / one quoted command line | Set by core from the RemoteApp named by profile option `rail.initial`: executed right after the RAIL handshake; its result decides `active` vs `refused`. |
| `rail.gfx` | RDP | `on` | Keep RDPGFX in RemoteApp mode (off by default: window-mapped GFX surfaces are not drawn into the desktop surface yet). |
| `rdp.audio` | RDP | `off` | Do not negotiate rdpsnd. |
| `rdp.security` | RDP | `nla` \| `tls` | Force NLA or TLS-only (TLS-only is ignored when the profile requires NLA). |
