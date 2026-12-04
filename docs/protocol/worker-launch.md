# Worker launch and runtime contract (binding for rws-core and all workers)

Design refs: §20.2, §23.2, §24. Messages are defined in `schemas/proto/worker_control.proto` /
`frame_transport.proto`; transport is `rws::ipc` (u32-LE length-prefixed protobuf over a per-user Unix socket; messages may carry file
descriptors, see "Descriptors on the control channel"). Migration from the name/inline paths:
`docs/protocol/fd-transport-migration.md`.

## Launch
1. Core generates a session id and a random token (`rws::ipc::generateToken`), and listens with an `rws::ipc::Server`
   on `rws::ipc::workerSocketPath(sessionId)`.
2. Core starts the worker executable found next to its own binary:
   `rws-vnc-worker | rws-rdp-worker | rws-mock-worker  --session-id <uuid> --ipc <socket-path> --token-stdin`
   and writes the token to the child's **stdin** as lowercase hex followed by `\n`, then closes stdin.
   Tokens and credentials never appear in argv or the environment.
3. The worker connects, sends `WorkerToCore{hello}` (token, session id, schema version). Core verifies peer uid
   (SO_PEERCRED) + token (`verifyWorkerHello`) and answers `WorkerHelloReply`. On rejection core disconnects.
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
switch that core never sets in production (`--test-allow-inline-credential` on the worker command line). Core never
sends it; test harnesses that need it call `sendCredentialInlineForTests`, which sends through
`Connection::sendSensitive` (the serialised frame is zeroised once written).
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
  and `rws::frame::checkRingFd(fd, shm_size_bytes)` passes (sealed memfd of the announced size). It keeps the descriptor
  for the lifetime of the surface and forwards the announcement to every subscribed shell as
  `StateEvent{surface_changed}` **with a duplicate of the descriptor attached** (`sendWithFds` duplicates per call).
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

## Lifecycle
Workers emit `ConnectionStateChanged`, `CapabilitiesChanged` (only what was actually negotiated), `MetricsUpdated`
(~1 Hz), `FatalProtocolError`, and `WorkerExiting`. Every event carries schema version, session id, a monotonically
increasing sequence and a monotonic timestamp. A worker exits when its IPC connection closes (no orphan sessions)
or on `Shutdown`. Reconnect policy lives in core: after a transport drop the worker reports the state and waits for
a new `Connect` (or exits and is relaunched). Worker crash affects one session only.
