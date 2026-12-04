# Worker launch and runtime contract (binding for rws-core and all workers)

Design refs: §20.2, §23.2, §24. Messages are defined in `schemas/proto/worker_control.proto` /
`frame_transport.proto`; transport is `rws::ipc` (u32-LE length-prefixed protobuf over a per-user Unix socket).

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
`ProvideCredential`. P0 delivery is the inline sensitive bytes field over the 0600 same-uid socket; the fd-passing
variant (`rws::ipc::sendFd` on `Connection::socketDescriptor()` + `rws::vault` one-shot channel) is preferred when
both sides implement it. Workers copy the secret into a zeroisable buffer, hand it to the protocol library, wipe it,
and never log it.

## Identity
The worker reports `PeerIdentityObserved` (certificate/host-key fingerprint, whether transport is encrypted) and waits
for `CertificateDecision` before authenticating when the security level requires a decision. A pinned fingerprint that
does not match => worker reports the mismatch and disconnects (fail closed, UC-017). Core never auto-accepts a change.

## Frames
The worker owns an `rws::frame::FrameRingWriter` per surface. It announces `FrameSurfaceCreated` (shm name, size,
stride, format, buffer count), then `FrameReady` per published frame (coalesced; latest wins). On remote resize it
creates a NEW ring (new shm name), announces it, then destroys the old one (`FrameSurfaceDestroyed`).
Core forwards surface announcements to subscribed shells in `StateEvent`s; the shell maps the ring read-only with
`rws::frame::FrameRingReader` and treats all metadata as untrusted. Pixel data never passes through protobuf.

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
