# Migration: fd-based frame rings and one-shot credentials

> **Status: complete.** Every call site listed below has been migrated and the defaults are flipped
> (`kFdRingsByDefault = true`, `kInlineCredentialsByDefault = false` in both workers; the mock worker likewise).
> remotewm-core refuses a worker that does not declare `accepts_fd_credentials` unless it was started with the test switch
> `--allow-inline-worker-credentials`, hands ring descriptors to one ring reader, and neither announces nor lists
> fd-only surfaces to a shell that subscribed without `accepts_fd_rings` (that shell gets a warning notification).
> Still reachable for tests only: named rings (`remotewm-mock-worker --legacy-rings`, real workers with `--legacy-shm` / `REMOTEWM_FD_RINGS=0`,
> `remotewm-frame-pattern`) and inline credentials (worker `--allow-inline-credentials` / mock `--legacy-credentials`
> together with the core switch). The binding contract is `docs/protocol/worker-launch.md`; the rest of this document
> is the record of what was changed.

Closes security review 2026-12-05 findings 3 (secrets inline on the control channel) and 4 (truncatable POSIX-shm
frame rings). The library side (`libs/frame`, `libs/ipc`, `libs/vault`, `schemas/proto`) is done and tested; this
document lists every call-site change the integration phase has to make. The contract is
`docs/protocol/worker-launch.md` (sections *Credentials*, *Frames*, *Descriptors on the control channel*).

Code is referenced by function name, not line number (the files are moving). "Before" blocks are the code as it
stood on 2026-12-05.

## 0. What changed in the libraries

### Proto (`schemas/proto/frame_transport.proto`) — the only schema change

    message FrameSurfaceCreated {
      ...
      bool ring_fd_attached = 260;   // NEW. The sealed memfd travels with THIS message as its single descriptor.
    }

`shm_name` (field 2) stays, now "legacy named POSIX shm (tests/tools); empty when ring_fd_attached".
`ProvideCredential.credential_fd_passed` (field 5) already existed and is now the production variant;
`inline_secret` (field 6) is test-only. No other message changed.

### `remotewm::frame` (`remotewm/frame/frame_ring.h`)

    static Result<FrameRingWriter> FrameRingWriter::createMemfd(uint32_t width, uint32_t height, uint32_t bufferCount = 3,
                                                                PixelFormat = PixelFormat::Bgrx8888, uint32_t stride = 0);
    int          FrameRingWriter::fd() const noexcept;     // borrowed; -1 for named rings; valid until the writer dies
    bool         FrameRingWriter::isMemfd() const noexcept;
    Result<int>  FrameRingWriter::dupFd() const;           // caller-owned O_CLOEXEC duplicate
    static Result<FrameRingReader> FrameRingReader::openFd(int fd);   // ALWAYS consumes fd
    Status       checkRingFd(int fd, uint64_t announcedBytes = 0);    // relay-side check, does NOT consume fd
    unsigned     requiredRingSeals() noexcept;             // F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL

`FrameRingWriter::create(name, ...)` / `FrameRingReader::open(name)` still work (tests, `remotewm-frame-pattern`);
`open(name)` now fails with `PermissionDenied` unless the object is owned by the caller and has mode `0600`.
`name()` is empty for memfd rings. Everything else (begin/publish/acquire/release, layout, lock-free protocol)
is unchanged.

### `remotewm::ipc` (`remotewm/ipc/connection.h`, `client.h`, `framing.h`)

    class ReceivedFds {                      // move-only owner of the fds of ONE message; closes what is not taken
        size_t size() const; bool empty() const;
        int peek(size_t i) const;            // borrowed
        int take(size_t i);                  // ownership to the caller
    };
    struct ReceivedMessage { QByteArray payload; ReceivedFds fds; };

    Status Connection::sendWithFds(const MessageLite&, std::span<const int> fds);        // <= 4; fds are dup'ed, caller keeps its own
    Status Connection::sendSensitive(const MessageLite&, std::span<const int> fds = {}); // frame buffer zeroised after the write
    ReceivedFds Connection::takeReceivedFds();                 // inside a DIRECT messageReceived slot only
    Result<ReceivedMessage> Connection::waitForMessageWithFds(int timeoutMs);
    template <M, F> onMessageWithFds(QObject* ctx, F handler); // handler(const M&, ReceivedFds&)
    size_t Connection::bytesToWrite() const;  void Connection::abort();
    // same three on Client: sendWithFds, sendSensitive, takeReceivedFds (also works for messages replayed after call())
    inline constexpr size_t kMaxFdsPerMessage = 4;

Behavioural changes every user of `remotewm::ipc` should know:

- `Connection` no longer performs I/O through `QLocalSocket` (which would silently drop descriptors). It duplicates the
  socket's descriptor once connected and does all traffic itself (`sendmsg`/`recvmsg` + `QSocketNotifier`).
  **`Connection::socket()` is gone**; `socketDescriptor()` returns the connection's own fd. No in-tree caller used
  `socket()`.
- `send()` now writes immediately when the socket accepts it (it used to wait for the event loop). `flush()`,
  `close()`, `reject()`, `waitForMessage()` and the signals behave as before.
- Frame header: bits 29–31 of the u32 length word carry the descriptor count. Frames without descriptors are
  byte-identical to before (hand-rolled framing in tests keeps working); the maximum frame length is now 2^29-1.
- Descriptors that nobody takes during delivery are closed. **A queued connection to `messageReceived` cannot claim
  descriptors** (they are gone by the time the slot runs).
- Do not call `remotewm::ipc::sendFd/recvFd` on a `Connection`'s socket any more (it desynchronises the framing).

### `remotewm::vault`

    // remotewm::vault (Qt-free), remotewm/vault/one_shot_channel.h
    Result<SecureBuffer> receiveCredentialOneShot(int fd, std::chrono::milliseconds timeout = 5s);   // consumes fd
    inline constexpr size_t kMaxCredentialOneShotBytes = 64 * 1024;

    // NEW target remotewm::vault_ipc (links remotewm::vault + remotewm::ipc + remotewm::proto), remotewm/vault/credential_delivery.h
    Status sendCredentialOneShot(ipc::Connection&, const google::protobuf::MessageLite& requestMessage, SecureBuffer secret);
    Status sendCredentialOneShot(ipc::Connection&, v1::CoreToWorker& message, SecureBuffer secret);  // sets credential_fd_passed
    Status sendCredentialInlineForTests(ipc::Connection&, v1::CoreToWorker& message, SecureBuffer secret);
    enum class InlineSecretPolicy { Forbid, AllowForTestsOnly };
    Result<SecureBuffer> receiveCredential(v1::ProvideCredential&, ipc::ReceivedFds&,
                                           InlineSecretPolicy = InlineSecretPolicy::Forbid,
                                           std::chrono::milliseconds timeout = 5s);

`remotewm::vault_ipc` is defined in `libs/vault/CMakeLists.txt` only when `libs/ipc` was configured before `libs/vault`
(true for the default module order; custom `REMOTEWM_MODULES` lists must keep `libs/ipc` ahead of `libs/vault`).

## 1. Build files

| File | Change |
|---|---|
| `workers/vnc/worker/CMakeLists.txt`, `workers/rdp/worker/CMakeLists.txt` | add `remotewm::vault_ipc` to `target_link_libraries`; extend the guard: `if(NOT TARGET remotewm::ipc OR NOT TARGET remotewm::frame OR NOT TARGET remotewm::input OR NOT TARGET remotewm::vault_ipc)` |
| `tools/mock-worker/CMakeLists.txt` | add `remotewm::vault_ipc` (guard likewise) |
| `workers/vnc/CMakeLists.txt` (worker integration test), `tests/integration/rdp/CMakeLists.txt` | add `remotewm::vault_ipc` |
| `apps/core/CMakeLists.txt` | add `remotewm::vault_ipc` next to `remotewm::vault` |
| `libs/render`, `apps/shell` | nothing (already link `remotewm::frame` / `remotewm::ipc`) |
| Stream build commands | any `REMOTEWM_MODULES` list that contains a worker or the mock worker now also needs `libs/vault` (after `libs/ipc`) |

## 2. Workers (`workers/vnc/worker/main.cpp`, `workers/rdp/worker/main.cpp`)

Both workers have the same structure: `RingSink::resize()` creates the ring on the **engine thread** and posts a
`SurfaceEvent` to the Qt thread, where `Worker::onSurface()` announces it. The descriptor therefore has to travel
inside the event: by the time the Qt thread runs, a second resize may already have replaced the writer.

### 2.1 `SurfaceEvent`

Before:

    struct SurfaceEvent {  // engine thread -> Qt thread
        std::string name;
        std::uint32_t width = 0, height = 0, stride = 0, buffers = 0;
        std::uint64_t bytes = 0, generation = 0, destroyedGeneration = 0;
    };

After (`shared_ptr` because `toMain()` stores the lambda in a copyable `std::function`):

    #include "remotewm/vault/credential_delivery.h"   // also brings remotewm::vault::UniqueFd

    struct SurfaceEvent {  // engine thread -> Qt thread
        std::shared_ptr<vault::UniqueFd> ringFd;   // duplicate of the sealed memfd; closed with the last copy of the event
        std::uint32_t width = 0, height = 0, stride = 0, buffers = 0;
        std::uint64_t bytes = 0, generation = 0, destroyedGeneration = 0;
    };

### 2.2 `RingSink::resize()` — create the memfd ring

Before:

    auto created = frame::FrameRingWriter::create(frame::makeRingName(session_, gen), w, h, 3, frame::PixelFormat::Bgrx8888);
    ...
    writer_.emplace(std::move(*created));  // the new ring exists before the old one is unlinked
    ...
    e.name = writer_->name();

After:

    auto created = frame::FrameRingWriter::createMemfd(w, h, 3, frame::PixelFormat::Bgrx8888);
    ...   // error handling unchanged
    writer_.emplace(std::move(*created));  // the new ring exists before the old one goes away
    ...
    auto dup = writer_->dupFd();
    if (!dup) { /* same failure path as a failed create: VNC `return {};`, RDP `return std::unexpected(dup.error());` */ }
    e.ringFd = std::make_shared<vault::UniqueFd>(*dup);

`frame::makeRingName` and the `session_` member of `RingSink` are no longer needed for rings.

### 2.3 `Worker::onSurface()` — announce with the descriptor attached

Before:

    auto* s = m.mutable_frame_surface_created();
    s->set_surface_id(surfaceId_.value.toBytes());
    s->set_shm_name(e.name);
    ...
    s->set_generation(e.generation);
    send(m);

After:

    auto* s = m.mutable_frame_surface_created();
    s->set_surface_id(surfaceId_.value.toBytes());
    s->set_ring_fd_attached(true);          // shm_name stays empty
    ...
    s->set_generation(e.generation);
    const int ringFd = e.ringFd ? e.ringFd->get() : -1;
    send(m, std::span<const int>(&ringFd, 1));

and give `send()` an optional descriptor list (everything else keeps calling `send(m)`):

    void send(pb::WorkerToCore& m, std::span<const int> fds = {}) {
        m.set_schema_version(ipc::kSchemaVersion);
        m.set_session_id(session_.value.toBytes());
        m.set_sequence(++sequence_);
        m.set_monotonic_time_ns(nowNs());
        (void)(fds.empty() ? client_.send(m) : client_.sendWithFds(m, fds));
    }

`sendWithFds` duplicates the descriptor, so the event (and its `UniqueFd`) can be dropped right after. The
`RemoteDesktopResized` / `FrameSurfaceDestroyed` messages that follow are unchanged.

### 2.4 `Worker::onPayload()` / `onCredential()` — receive the credential through the one-shot descriptor

`onPayload` is connected directly to `Client::messageReceived`, so it can claim the descriptors. Before:

    void onPayload(const QByteArray& payload) {
        auto parsed = ipc::parseMessage<pb::CoreToWorker>(payload);
        ...
            case pb::CoreToWorker::kProvideCredential: onCredential(c.provide_credential()); break;          // VNC
            case pb::CoreToWorker::kProvideCredential: onCredential(*c.mutable_provide_credential()); break; // RDP

After (first statement of `onPayload`; descriptors on any other message are closed when `fds` goes out of scope):

    void onPayload(const QByteArray& payload) {
        ipc::ReceivedFds fds = client_.takeReceivedFds();
        auto parsed = ipc::parseMessage<pb::CoreToWorker>(payload);
        ...
            case pb::CoreToWorker::kProvideCredential: onCredential(*c.mutable_provide_credential(), fds); break;

(`c` must be non-const for this; in the VNC worker change `const pb::CoreToWorker& c = *parsed;` to
`pb::CoreToWorker& c = *parsed;`.)

VNC `onCredential`, before:

    void onCredential(const pb::ProvideCredential& c) {
        if (c.secret_case() == pb::ProvideCredential::kInlineSecret) {
            SecretReply r;
            r.username = c.username().empty() ? usernameHint_ : c.username();
            r.password = c.inline_secret();
            credWaiter_.answer(c.request_id(), std::move(r));
        } else {
            if (c.secret_case() == pb::ProvideCredential::kCredentialFdPassed) log::warn(kLog, "worker.credential_fd_unsupported");
            credWaiter_.cancel();
            credWaiter_.cancel(false);
        }
    }

After:

    void onCredential(pb::ProvideCredential& c, ipc::ReceivedFds& fds) {
        auto secret = vault::receiveCredential(c, fds, inlinePolicy_);   // Forbid unless --test-allow-inline-credential
        if (!secret) {
            if (secret.error().code != ErrorCode::Cancelled)
                log::warn(kLog, "worker.credential_rejected", {{"reason", secret.error().message}});   // never the secret
            credWaiter_.cancel();        // wake the engine: no credential => AuthenticationCancelled
            credWaiter_.cancel(false);
            return;
        }
        SecretReply r;
        r.username = c.username().empty() ? usernameHint_ : c.username();
        r.password.assign(reinterpret_cast<const char*>(secret->data()), secret->size());
        credWaiter_.answer(c.request_id(), std::move(r));
        // `secret` is zeroised by ~SecureBuffer. SecretReply::password is still a std::string: wipe it where the
        // engine consumes it (follow-up: make SecretReply carry the SecureBuffer).
    }

RDP `onCredential`, after (replaces the `kInlineSecret` branch; `wipe(*secret)` on the protobuf string is no longer
needed, `receiveCredential` wipes any inline bytes itself):

    void onCredential(pb::ProvideCredential& c, ipc::ReceivedFds& fds) {
        auto secret = vault::receiveCredential(c, fds, inlinePolicy_);
        if (!secret) {
            if (secret.error().code != ErrorCode::Cancelled)
                log::warn(kLog, "worker.credential_rejected", {{"reason", secret.error().message}});
            credWaiter_.cancel();
            credWaiter_.cancel(false);
            return;
        }
        rdp::Credentials cr;
        cr.username = c.username().empty() ? usernameHint_ : c.username();
        cr.domain = c.domain();
        cr.password = rdp::SecureString(std::string_view(reinterpret_cast<const char*>(secret->data()), secret->size()));
        credWaiter_.answer(c.request_id(), std::move(cr));
    }

`receiveCredential` blocks the Qt thread until the secret is read. Core writes it immediately after queueing the
message, so this is microseconds in practice and bounded by the 5 s timeout.

### 2.5 The test-only inline switch

    // Worker member
    vault::InlineSecretPolicy inlinePolicy_ = vault::InlineSecretPolicy::Forbid;

    // main(): next to `else if (a == "--token-stdin") tokenStdin = true;`
    else if (a == "--test-allow-inline-credential") allowInline = true;
    ...
    worker.setInlinePolicy(allowInline ? vault::InlineSecretPolicy::AllowForTestsOnly : vault::InlineSecretPolicy::Forbid);

Core never passes this flag. Prefer migrating the tests to the one-shot path (section 6) and not adding the flag to
`remotewm-vnc-worker` / `remotewm-rdp-worker` at all; it is described here for the mock worker.

## 3. Mock worker (`tools/mock-worker/main.cpp`)

Single-threaded, so no event indirection.

Ring creation, before:

    auto ring = frame::FrameRingWriter::create(frame::makeRingName(session_, ++generation_), num("mock.width", 320),
                                               num("mock.height", 200), 3);

After:

    ++generation_;
    auto ring = frame::FrameRingWriter::createMemfd(num("mock.width", 320), num("mock.height", 200), 3);

Announcement, before:

    f->set_shm_name(ring_->name());
    ...
    send(sc);

After:

    f->set_ring_fd_attached(true);
    ...
    const int ringFd = ring_->fd();
    send(sc, std::span<const int>(&ringFd, 1));     // send() gains the same optional `fds` parameter as in 2.3

Credential check (`case C::kProvideCredential`), before:

    const auto& pc = m.provide_credential();
    ...
    if (pc.secret_case() == v1::ProvideCredential::kInlineSecret) {
        if (!expectedHash.empty()) {
            const QByteArray h = QCryptographicHash::hash(
                QByteArrayView(pc.inline_secret().data(), static_cast<qsizetype>(pc.inline_secret().size())),
                QCryptographicHash::Sha256).toHex();
            match = ipc::constantTimeEqual(h.toStdString(), expectedHash);
        } else {
            match = ipc::constantTimeEqual(pc.inline_secret(), expected);
        }
    }

After (`fds` taken at the top of the message handler as in 2.4; the handler's message must be non-const or copied):

    v1::ProvideCredential pc = m.provide_credential();
    ...
    if (auto secret = vault::receiveCredential(pc, fds, inlinePolicy_)) {
        const QByteArrayView view(reinterpret_cast<const char*>(secret->data()), static_cast<qsizetype>(secret->size()));
        if (!expectedHash.empty()) {
            const QByteArray h = QCryptographicHash::hash(view, QCryptographicHash::Sha256).toHex();
            match = ipc::constantTimeEqual(h.toStdString(), expectedHash);
        } else {
            match = secret->constantTimeEquals(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(expected.data()), expected.size()));
        }
    }

## 4. Core (`apps/core/src/core.h`, `sessions.cpp`, `core.cpp`)

### 4.1 State: keep the descriptor with the surface

`core.h`, next to `std::map<std::string, v1::SurfaceInfo> surfaces;` in the session runtime struct:

    std::map<std::string, vault::UniqueFd> surfaceFds;   // sealed ring memfd per surface id (same keys as `surfaces`)

### 4.2 Receive descriptors from the worker

`Core::onWorkerConnection`, before:

    conn->onMessage<v1::WorkerToCore>(this, [this, key, conn](const v1::WorkerToCore& msg) {
        if (auto* sp = sessionByKey(key); sp && sp->worker == conn) onWorkerMessage(*sp, msg);
    });

After (`onWorkerMessage` gains a `ipc::ReceivedFds& fds` parameter):

    conn->onMessageWithFds<v1::WorkerToCore>(this, [this, key, conn](const v1::WorkerToCore& msg, ipc::ReceivedFds& fds) {
        if (auto* sp = sessionByKey(key); sp && sp->worker == conn) onWorkerMessage(*sp, msg, fds);
    });

### 4.3 `case W::kFrameSurfaceCreated`

Before:

    if (f.surface_id().size() != 16 || f.width() == 0 || f.height() == 0 || f.width() > 16384 ||
        f.height() > 16384 || f.buffer_count() == 0 || f.buffer_count() > 16 ||
        !frame::isValidRingName(f.shm_name()) || s.surfaces.size() >= 64) {
        count("worker_protocol_violations");
        s.worker->reject(QStringLiteral("invalid surface announcement"));
        return;
    }
    v1::SurfaceInfo info;
    info.set_surface_id(f.surface_id());
    info.set_session_id(s.key);
    *info.mutable_shm() = f;
    info.set_scale_percent(100);
    s.surfaces[f.surface_id()] = info;
    v1::StateEvent ev;
    *ev.mutable_surface_changed()->mutable_surface() = info;
    broadcast(std::move(ev));

After:

    if (f.surface_id().size() != 16 || f.width() == 0 || f.height() == 0 || f.width() > 16384 ||
        f.height() > 16384 || f.buffer_count() == 0 || f.buffer_count() > 16 ||
        !f.ring_fd_attached() || !f.shm_name().empty() || fds.size() != 1 ||
        !frame::checkRingFd(fds.peek(0), f.shm_size_bytes()) ||
        (s.surfaces.size() >= 64 && !s.surfaces.contains(f.surface_id()))) {
        count("worker_protocol_violations");
        s.worker->reject(QStringLiteral("invalid surface announcement"));
        return;
    }
    v1::SurfaceInfo info;
    info.set_surface_id(f.surface_id());
    info.set_session_id(s.key);
    *info.mutable_shm() = f;
    info.mutable_shm()->set_ring_fd_attached(false);   // stored form: carried by Snapshot / SessionChanged without an fd
    info.set_scale_percent(100);
    s.surfaces[f.surface_id()] = info;
    s.surfaceFds[f.surface_id()] = vault::UniqueFd(fds.take(0));   // replaces (closes) the previous generation's fd
    broadcastSurface(info, s.surfaceFds[f.surface_id()].get());

### 4.4 Relay to subscribed shells (one duplicate per subscriber)

New helper in `core.cpp` beside `broadcast()`. `sendWithFds` duplicates the descriptor for every call, so each
subscriber gets its own; core's copy stays in `surfaceFds`:

    // Announces one live surface, with its ring descriptor, to one client (late subscriber) or to all subscribers.
    void Core::sendSurface(ClientState& c, ipc::Connection* conn, const v1::SurfaceInfo& info, int ringFd) {
        v1::CoreToClient out;
        auto* ev = out.mutable_event();
        ev->set_sequence(++eventSeq_);
        ev->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
        *ev->mutable_surface_changed()->mutable_surface() = info;
        ev->mutable_surface_changed()->mutable_surface()->mutable_shm()->set_ring_fd_attached(true);
        (void)conn->sendWithFds(out, std::span<const int>(&ringFd, 1));
    }
    void Core::broadcastSurface(const v1::SurfaceInfo& info, int ringFd) {
        for (auto& [conn, c] : clients_)
            if (c.subscribed && c.kind == v1::CLIENT_KIND_SHELL) sendSurface(c, conn, info, ringFd);
        // Non-shell subscribers (CLI, audit) get the plain event without a descriptor:
        v1::StateEvent ev;
        *ev.mutable_surface_changed()->mutable_surface() = info;      // ring_fd_attached == false
        broadcast(std::move(ev), Audience::NonShell);                 // or filter inline; see note below
    }

Note: `broadcast()` has no "everyone except shells" audience today. Either add one, or simply send the fd-carrying
event to every subscriber (clients that do not claim the descriptor have it closed automatically by their
`Connection`; cost: one dup + one fd in flight per surface per client). The second option is three lines and is what
the tests in `libs/ipc` exercise ("receiver that never claims").

Late subscribers — `case R::kSubscribe`, after the snapshot is sent:

    if (msg.subscribe().include_snapshot()) {
        ...
        fillSnapshot(ev->mutable_snapshot());          // surfaces inside have ring_fd_attached == false
        (void)c.conn->send(out);
    }
    for (auto& [k, s] : sessions_)                      // NEW: one fd-carrying event per live surface
        for (auto& [sid, info] : s->surfaces)
            if (auto it = s->surfaceFds.find(sid); it != s->surfaceFds.end())
                sendSurface(c, c.conn, info, it->second.get());
    sendPendingPrompts(c);

Do the same wherever a full snapshot is re-broadcast (the "everything may have changed: resend a snapshot" path).
A snapshot cannot carry the descriptors itself: a message is capped at 4 descriptors and a snapshot may list 64
surfaces per session.

### 4.5 Surface teardown

`case W::kFrameSurfaceDestroyed`: also `s.surfaceFds.erase(it->first)` (before `s.surfaces.erase(it)`).

`Core::dropSurfaces`, before:

    // A killed worker cannot unlink its ring; do it here so shm objects do not leak.
    if (frame::isValidRingName(surf.shm().shm_name())) (void)frame::unlinkRing(surf.shm().shm_name());

After: delete those two lines (a memfd has no name; it disappears with the last descriptor/mapping) and add
`s.surfaceFds.clear();` next to `s.surfaces.clear();`.

### 4.6 Credentials — both `ProvideCredential` send sites

`Core::onAuthRequested` (`sessions.cpp`), before:

    v1::CoreToWorker m;
    auto* pc = m.mutable_provide_credential();
    pc->set_request_id(req.request_id());
    pc->set_kind(req.kind());
    pc->set_username(username);
    pc->set_domain(domain);
    pc->set_inline_secret(secret->data(), secret->size());  // P0 delivery over the 0600 same-uid socket
    sendToWorker(s, m);
    vault::secureZero(pc->mutable_inline_secret()->data(), pc->inline_secret().size());
    s.credentialReleased = true;
    count("credentials_delivered");

After (`secret` is the `Result<SecureBuffer>` returned by `vault_->get`):

    v1::CoreToWorker m;
    auto* pc = m.mutable_provide_credential();
    pc->set_request_id(req.request_id());
    pc->set_kind(req.kind());
    pc->set_username(username);
    pc->set_domain(domain);
    if (!s.worker || !s.worker->isOpen()) return;
    m.set_sequence(++s.txSeq);                                    // what sendToWorker() does
    if (auto sent = vault::sendCredentialOneShot(*s.worker, m, std::move(*secret)); !sent) {
        log::warn(kLog, "credential.delivery_failed", {{"session", s.id.toString()}, {"reason", sent.error().message}});
        return;                                                   // the attempt watchdog / worker timeout handles the rest
    }
    s.credentialReleased = true;
    count("credentials_delivered");

The `SetCredential`-for-a-pending-prompt path in `core.cpp`, before:

    pc->set_inline_secret(req.secret().secret());
    sendToWorker(s, m);
    vault::secureZero(pc->mutable_inline_secret()->data(), pc->inline_secret().size());

After:

    auto buf = vault::SecureBuffer::copyFromText(req.secret().secret());
    if (buf && s.worker && s.worker->isOpen()) {
        m.set_sequence(++s.txSeq);
        (void)vault::sendCredentialOneShot(*s.worker, m, std::move(*buf));
    }

(The request's own `secret` string is already wiped by the existing `const_cast ... secureZero` code after the
handler.) Suggested refactor: a `bool Core::sendCredentialToWorker(SessionRt&, v1::CoreToWorker&, vault::SecureBuffer)`
that does the open-check, the sequence number and the call, used by both sites.

Still inline after this migration, and out of scope here: the **client → core** leg (`SetCredential.secret`,
`UnlockVault.passphrase` typed in the shell/CLI). Minimum fix on the sending side: use
`Client::sendSensitive(request)` instead of `send(request)` in `apps/shell` / `apps/cli` for those two requests so the
serialised frame is zeroised.

## 5. Shell / render (`libs/render`, `apps/shell/src/core_backend.*`)

### 5.1 `remotewm::render::ShmFrameSource`

Header, before:

    // Opens the ring read-only. Returns null and fills `error` when the name is invalid or the ring is malformed.
    static std::shared_ptr<ShmFrameSource> open(const std::string& shmName, std::string* error = nullptr);

After (keep `open(name)` only if a tool still needs it; the shell must not call it):

    // Opens a ring received as a sealed memfd. ALWAYS consumes `fd`. Returns null and fills `error` when the
    // descriptor is not a sealed ring memfd or the ring is malformed.
    static std::shared_ptr<ShmFrameSource> openFd(int fd, std::string* error = nullptr);

Source:

    std::shared_ptr<ShmFrameSource> ShmFrameSource::openFd(int fd, std::string* error) {
        auto reader = frame::FrameRingReader::openFd(fd);      // closes fd on every path
        if (!reader) {
            if (error) *error = reader.error().message;
            return nullptr;
        }
        std::shared_ptr<ShmFrameSource> s(new ShmFrameSource());
        s->m->reader.emplace(std::move(*reader));
        return s;                                              // m_name stays empty
    }

### 5.2 `CoreBackend`

`core_backend.h`, `struct Surface`: drop `std::string shmName;` (identity is surface id + generation).

`CoreBackend::onMessage`, before:

    void CoreBackend::onMessage(const QByteArray& payload) {
        auto parsed = remotewm::ipc::parseMessage<v1::CoreToClient>(payload);
        if (!parsed) return;
        ...
        } else if (parsed->has_event()) {
            onEvent(parsed->event());
        }

After (the existing `connect(&m_client, &Client::messageReceived, this, &CoreBackend::onMessage)` is a direct
connection, which is what `takeReceivedFds()` needs; do not make it queued):

    void CoreBackend::onMessage(const QByteArray& payload) {
        remotewm::ipc::ReceivedFds fds = m_client.takeReceivedFds();
        auto parsed = remotewm::ipc::parseMessage<v1::CoreToClient>(payload);
        if (!parsed) return;
        ...
        } else if (parsed->has_event()) {
            onEvent(parsed->event(), fds);
        }

`onEvent`, `case E::kSurfaceChanged`: `syncSurface(sc.surface(), sc.removed(), &fds);`
`applySnapshot`: `syncSurface(su, false, nullptr);` (a snapshot never carries descriptors).

`CoreBackend::syncSurface`, before:

    Surface& s = m_surfaces[id];
    const auto& shm = info.shm();
    if (s.source && s.shmName == shm.shm_name() && s.generation == shm.generation()) return;
    s.shmName = shm.shm_name();
    s.generation = shm.generation();
    std::string err;
    s.source = shm.shm_name().empty() ? nullptr : remotewm::render::ShmFrameSource::open(shm.shm_name(), &err);
    if (!s.source) {
        remotewm::log::warn("shell.core", "surface_open_failed", {{"reason", err.empty() ? "no shm name (fd passing is not supported by the shell yet)" : err}});
        reg->remove(surfaceKey(id));
        return;
    }
    reg->add(surfaceKey(id), s.source);

After (`remotewm::ipc::ReceivedFds* fds` is the new third parameter):

    const auto& shm = info.shm();
    if (!shm.ring_fd_attached() || !fds) {
        // Snapshot / SessionChanged copy: no descriptor here. Keep what we have if it is the same generation;
        // otherwise drop the stale source and wait for the SurfaceChanged event that carries the ring.
        if (auto it = m_surfaces.find(id); it != m_surfaces.end() && it->second.generation != shm.generation()) {
            reg->remove(surfaceKey(id));
            m_surfaces.erase(it);
        }
        return;
    }
    Surface& s = m_surfaces[id];
    if (s.source && s.generation == shm.generation()) return;      // duplicate announcement; `fds` closes itself
    std::string err = "surface announcement without exactly one descriptor";
    s.generation = shm.generation();
    s.source = fds->size() == 1 ? remotewm::render::ShmFrameSource::openFd(fds->take(0), &err) : nullptr;
    if (!s.source) {
        remotewm::log::warn("shell.core", "surface_open_failed", {{"reason", err}});
        reg->remove(surfaceKey(id));
        m_surfaces.erase(id);       // so a later, valid announcement of the same generation is not ignored
        return;
    }
    // The announcement is advisory; the ring header is the (validated) source of truth for geometry.
    reg->add(surfaceKey(id), s.source);

On reconnect to core the shell re-subscribes and receives fresh descriptors for every live surface (4.4); clear
`m_surfaces` in `onDisconnected` if it is not cleared already, so equal generations from a restarted core are not
mistaken for duplicates.

## 6. Tests and tools

### Worker integration tests (`workers/vnc/tests/worker_integration_test.cpp`, `tests/integration/rdp/rdp_worker_integration_test.cpp`) — the test plays core

Receive side, before:

    QObject::connect(c, &ipc::Connection::messageReceived, c, [this](const QByteArray& p) { onPayload(p); });

After (keep the ring descriptor of the newest announcement):

    QObject::connect(c, &ipc::Connection::messageReceived, c, [this, c](const QByteArray& p) {
        ipc::ReceivedFds fds = c->takeReceivedFds();
        onPayload(p, fds);
    });
    ...
    // in onPayload(const QByteArray&, ipc::ReceivedFds& fds), after parsing `m`:
    if (m.has_frame_surface_created()) {
        ASSERT_TRUE(m.frame_surface_created().ring_fd_attached());
        ASSERT_EQ(fds.size(), 1u);
        ringFds[m.frame_surface_created().generation()] = vault::UniqueFd(fds.take(0));   // std::map<uint64_t, UniqueFd>
    }

Opening the ring, before:

    EXPECT_EQ(sf.shm_name(), frame::makeRingName(core.session, 1));
    auto reader = frame::FrameRingReader::open(sf.shm_name());

After:

    EXPECT_TRUE(sf.shm_name().empty());
    EXPECT_TRUE(sf.ring_fd_attached());
    auto reader = frame::FrameRingReader::openFd(core.ringFds.at(sf.generation()).release());

Assertions of the form `EXPECT_FALSE(frame::FrameRingReader::open(oldName).has_value())  // old ring unlinked` /
`"ring not unlinked on exit"` have no equivalent: there is no name. Replace them with the positive property the memfd
gives — a reader opened before the resize/exit stays valid: `EXPECT_TRUE(reader->acquireLatest(frame::AcquireMode::AllowRepeat))`
after the worker has announced `FrameSurfaceDestroyed` / exited — and, if a leak check is wanted, assert that
`/dev/shm` contains no `remotewm-<session>` entry.

Credential, before:

    c->set_inline_secret(password);
    send(r);

After (`conn` is the `ipc::Connection*`; add the sequence number the test's `send()` normally sets before the call):

    auto secret = vault::SecureBuffer::copyFromText(password);
    ASSERT_TRUE(secret);
    r.set_sequence(++coreSeq);
    ASSERT_TRUE(vault::sendCredentialOneShot(*conn, r, std::move(*secret)));

Add one negative test per worker: sending `inline_secret` (via `vault::sendCredentialInlineForTests`) to a worker
started without `--test-allow-inline-credential` must end in an authentication failure, not a connection.

### Core integration test (`tests/integration/core/core_test.cpp`) — the test plays a shell

The test client's `messageReceived` lambda takes `client_.takeReceivedFds()` first and, for
`event.surface_changed` with `surface.shm().ring_fd_attached()`, stores `fds.take(0)` per surface id. Every
`frame::FrameRingReader::open(shm.shm_name())` becomes `frame::FrameRingReader::openFd(<stored fd>.release())`.
Session snapshots (`session(sid)->surfaces(0).shm()`) no longer identify the ring: use the stored descriptor for
that surface id and compare `generation()` to detect the new ring after a worker restart.
New cases worth adding: (a) a second client subscribing late receives a `surface_changed` with a working descriptor;
(b) after `kill -9` of the worker the old reader keeps working until the new surface arrives (no SIGBUS, nothing in
`/dev/shm`). The hand-rolled `framed()` helper in `MalformedAndOversizedMessagesAreRejected` stays valid.

### `tools/frame-pattern-client`

No change required (named mode is kept for it). Optional: a `--memfd` mode is not useful without an IPC peer.

## 7. Things that will be awkward

1. **Snapshots cannot carry rings.** At most 4 descriptors per message, potentially hundreds of surfaces. Hence the
   "snapshot, then one `surface_changed` per surface" sequence (4.4) and a shell that must accept a `SurfaceInfo`
   without a ring and wait (5.2). Until the follow-up event arrives the tile has no frame source.
2. **Rings are created on the engine thread but announced on the Qt thread** in both real workers; the descriptor
   has to be duplicated into the cross-thread event (2.1/2.2). Forgetting this and reading `writer_->fd()` on the Qt
   thread is a data race and, after a quick double resize, announces the wrong ring.
3. **Tests that assert on names / unlinking** (VNC and RDP worker tests, core test) need rewriting, not just
   re-plumbing (section 6). All three also use `inline_secret` today.
4. **One reader per ring.** Core now hands a duplicate to *every* subscribed shell; two shells attached to one core
   would both write the control page of the same ring (pin/ack) and corrupt each other's view. This was already true
   with names; it becomes easier to hit because delivery is automatic. Restrict ring delivery to one shell
   (e.g. the first `CLIENT_KIND_SHELL` subscriber) until the ring grows per-reader control state.
5. **Workers and the mock worker gain a dependency on `remotewm::vault` (libsodium)** through `remotewm::vault_ipc`, and module
   lists for partial builds grow accordingly (section 1).
6. **The reader's descriptor is writable.** `F_SEAL_WRITE` cannot be applied (the worker keeps writable mappings),
   and the reader needs a writable mapping of the control page, so the shell holds an fd through which it *could*
   write pixels. The trust direction that matters (worker → shell) is unaffected; splitting the control page into a
   second memfd so that the pixel fd can be passed read-only is the possible follow-up.
7. **`receiveCredential` is synchronous** on the worker's Qt thread (bounded by 5 s, normally microseconds). Do not
   call it from a slot that must never block, and do not move the `messageReceived` connection to a queued one —
   the descriptor would be closed before the slot runs.
8. **`SecretReply::password` (VNC) is still a `std::string`**; the one-shot path removes the IPC copies but that
   in-process copy needs its own wipe in the engine.
