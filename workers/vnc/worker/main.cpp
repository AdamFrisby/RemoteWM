// remotewm-vnc-worker: one RFB session per process (design §20.2, §26; docs/protocol/worker-launch.md).
//   remotewm-vnc-worker --session-id <uuid> --ipc <socket-path> --token-stdin
//                  [--fd-rings | --legacy-shm] [--allow-inline-credentials | --forbid-inline-credentials]
// Frame rings: sealed memfd announced with the descriptor attached (fd mode) or a named POSIX shm
// ring (legacy mode). Credentials: one-shot descriptor (always accepted) or, while the transition
// lasts, ProvideCredential.inline_secret. The two defaults are kFdRingsByDefault and
// kInlineCredentialsByDefault below (docs/protocol/fd-transport-migration.md).
// Threads: the Qt main thread owns IPC and all worker state; the engine thread only calls the
// RingSink and EngineEvents below, which marshal to the Qt thread with queued invocations. The
// engine thread blocks on core only inside Waiter::wait (bounded).
#include <QCoreApplication>
#include <QTimer>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>

#include "clipboard.pb.h"
#include "common.pb.h"
#include "frame_transport.pb.h"
#include "remotewm/base/ids.h"
#include "remotewm/base/log.h"
#include "remotewm/base/platform.h"
#include "remotewm/base/posix.h"
#include "remotewm/frame/frame_ring.h"
#include "remotewm/input/encoders.h"
#include "remotewm/input/keymap.h"
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/client.h"
#include "remotewm/rfb/client.h"
#include "remotewm/rfb/des.h"
#include "remotewm/vault/credential_delivery.h"
#include "worker_control.pb.h"

using namespace remotewm;
namespace pb = remotewm::v1;

namespace {
constexpr const char* kLog = "vnc.worker";
constexpr auto kCredentialTimeout = std::chrono::seconds(120);
constexpr auto kCertificateTimeout = std::chrono::seconds(120);
constexpr const char* kWorkerVersion = "0.1.0";
constexpr std::uint64_t kDefaultClipboardCap = 1u << 20;
constexpr std::uint32_t kMaxDesktopDimension = 16384;  // == capabilities video.max_width/height

// ---- Transport defaults (flipped 2026-12-05: the migration is complete). ----
// Frame rings as sealed memfds passed over IPC (security review 2026-12-05 finding 4). Named POSIX
// shm rings only with --legacy-shm or REMOTEWM_FD_RINGS=0 (tests / tools).
constexpr bool kFdRingsByDefault = true;
// ProvideCredential.inline_secret accepted (finding 3). While true an inline secret is accepted with a
// deprecation warning unless the worker is started with --forbid-inline-credentials; once false it is
// refused unless started with --allow-inline-credentials (tests only; core never passes it).
constexpr bool kInlineCredentialsByDefault = false;

struct WorkerOptions {
    bool fdRings = kFdRingsByDefault;
    bool allowInlineCredentials = kInlineCredentialsByDefault;
};

template <typename F>
void toMain(F&& f) {
    QMetaObject::invokeMethod(QCoreApplication::instance(), std::forward<F>(f), Qt::QueuedConnection);
}

void wipe(std::string& s) {
    rfb::secureZero(s.data(), s.size());
    s.clear();
}

// One pending question from the engine thread to core, answered on the Qt thread.
template <typename T>
class Waiter {
public:
    std::uint64_t arm() {
        std::lock_guard lk(m_);
        value_.reset();
        declined_ = false;
        id_ = ++next_;
        return id_;
    }
    std::optional<T> wait(std::chrono::seconds timeout) {  // engine thread; bounded
        std::unique_lock lk(m_);
        cv_.wait_for(lk, timeout, [&] { return value_.has_value() || cancelled_ || declined_; });
        id_ = 0;
        declined_ = false;
        return std::exchange(value_, std::nullopt);
    }
    // Qt thread: the pending question `id` gets no answer (wait() returns nullopt right away).
    bool decline(std::uint64_t id) {
        std::lock_guard lk(m_);
        if (id == 0 || id != id_)
            return false;
        declined_ = true;
        cv_.notify_all();
        return true;
    }
    bool answer(std::uint64_t id, T v) {  // Qt thread
        std::lock_guard lk(m_);
        if (id == 0 || id != id_)
            return false;
        value_ = std::move(v);
        cv_.notify_all();
        return true;
    }
    void cancel(bool c = true) {
        std::lock_guard lk(m_);
        cancelled_ = c;
        cv_.notify_all();
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    std::optional<T> value_;
    std::uint64_t id_ = 0, next_ = 0;
    bool cancelled_ = false, declined_ = false;
};

struct SurfaceEvent {  // engine thread -> Qt thread
    // fd mode: a duplicate of the sealed memfd, taken on the engine thread when the ring was created (by
    // the time the Qt thread announces it a second resize may already have replaced the writer). Closed
    // with the last copy of the event. Legacy mode: null, `name` is the POSIX shm name.
    std::shared_ptr<vault::UniqueFd> ringFd;
    std::string name;
    std::uint32_t width = 0, height = 0, stride = 0, buffers = 0;
    std::uint64_t bytes = 0, generation = 0, destroyedGeneration = 0;
};
struct SecretReply {
    std::string username;
    vault::SecureBuffer password;  // mlock'd, zeroised on destruction
};

class Worker;

// IFrameSink: the engine decodes into a persistent heap framebuffer; each completed update's
// damage is copied into a ring slot and published (engine thread only, except counters).
class RingSink : public rfb::IFrameSink {
public:
    RingSink(Worker& w, SessionId session, bool fdRings) : worker_(w), session_(session), fdRings_(fdRings) {}
    rfb::FrameBufferView resize(std::uint16_t w, std::uint16_t h) override;
    void damage(const rfb::Rect& r) override {
        if (rects_.size() < frame::kMaxDirtyRects)
            rects_.push_back(frame::Rect{r.x, r.y, r.w, r.h});
        else
            overflow_ = true;
    }
    void frameComplete() override;
    void cursor(const rfb::CursorShape&) override;
    void bell() override {}
    void serverCutText(const std::string& utf8) override;
    void desktopName(const std::string&) override {}
    void destroySurface();  // Qt thread, only after the engine thread has been joined

    std::atomic<std::uint64_t> published{0}, dropped{0}, generation{0};

private:
    Worker& worker_;
    SessionId session_;  // legacy ring names only
    const bool fdRings_;
    std::optional<frame::FrameRingWriter> writer_;
    std::vector<rfb::Bgra> fb_;
    std::uint32_t w_ = 0, h_ = 0;
    std::vector<frame::Rect> rects_;
    bool overflow_ = false, first_ = true;
    std::uint64_t droppedBase_ = 0;
};

class Worker : public rfb::ISessionEvents {
public:
    Worker(SessionId session, QString socketPath, std::string token, WorkerOptions options)
        : session_(session),
          client_(std::move(socketPath)),
          token_(std::move(token)),
          options_(options),
          sink_(*this, session, options.fdRings) {}

    int run() {
        client_.setAutoReconnect(false);
        if (auto s = client_.connectBlocking(5000); !s) {
            log::error(kLog, "worker.ipc_connect_failed", {{"error", s.error().message}});
            return 3;
        }
        QObject::connect(&client_, &ipc::Client::messageReceived, qApp, [this](const QByteArray& p) { onPayload(p); });
        QObject::connect(&client_, &ipc::Client::disconnected, qApp, [this] {
            log::info(kLog, "worker.ipc_closed");
            shutdown(0, "ipc closed", false);
        });
        QObject::connect(&client_, &ipc::Client::protocolError, qApp,
                         [this](const QString&) { shutdown(4, "ipc protocol error", false); });
        pb::WorkerToCore m;
        auto* h = m.mutable_hello();
        h->set_schema_version(ipc::kSchemaVersion);
        h->set_min_schema_version(ipc::kMinSchemaVersion);
        h->set_session_id(session_.value.toBytes());
        h->set_token(token_);
        h->set_protocol(pb::PROTOCOL_VNC);
        h->set_worker_version(kWorkerVersion);
        h->set_pid(platform::processId());
        h->set_accepts_fd_credentials(true);
        h->set_publishes_fd_rings(options_.fdRings);
        m.set_schema_version(ipc::kSchemaVersion);
        m.set_session_id(session_.value.toBytes());
        m.set_sequence(++sequence_);
        m.set_monotonic_time_ns(nowNs());
        (void)client_.sendSensitive(m);  // the serialised frame is zeroised once written
        wipe(*h->mutable_token());
#ifdef _WIN32
        // Sandbox step 2 (ADR 0016): from here on this process runs at Low integrity. Its pipe to core and anything
        // core hands it keep working; the user's files, registry and medium-integrity processes do not.
        if (auto low = platform::lowerProcessIntegrity(); low)
            log::info(kLog, "worker.sandbox", {{"integrity", "low"}});
        else
            log::warn(kLog, "worker.sandbox_unavailable", {{"reason", low.error().message}});
#endif
        wipe(token_);
        log::info(kLog, "worker.transport_mode",
                  {{"fd_rings", options_.fdRings}, {"inline_credentials", options_.allowInlineCredentials}});
        metricsTimer_.setInterval(1000);
        QObject::connect(&metricsTimer_, &QTimer::timeout, qApp, [this] { sendMetrics(); });
        QTimer::singleShot(10000, qApp, [this] {
            if (!helloAccepted_)
                shutdown(5, "no hello reply", false);
        });
        return QCoreApplication::exec();
    }

    // ---- called from the engine thread (thread-safe: only queue to the Qt thread) ----
    void postSurface(SurfaceEvent e) {
        toMain([this, e = std::move(e)] { onSurface(e); });
    }
    void postFrame(std::uint64_t gen, std::uint64_t seq, std::vector<frame::Rect> rects, bool full) {
        {
            std::lock_guard lk(frameMu_);
            if (framePending_) {  // coalesce: latest wins, damage unknown => full
                pendingSeq_ = seq;
                pendingGen_ = gen;
                pendingFull_ = true;
                pendingRects_.clear();
                return;
            }
            framePending_ = true;
            pendingSeq_ = seq;
            pendingGen_ = gen;
            pendingFull_ = full;
            pendingRects_ = std::move(rects);
        }
        toMain([this] { flushFrame(); });
    }
    void postCursor(const rfb::CursorShape& s) {
        std::string bgra;
        const bool usable = s.width > 0 && s.height > 0 && s.width <= 256 && s.height <= 256;
        if (usable) {
            bgra.resize(s.pixels.size() * 4);
            for (std::size_t i = 0; i < s.pixels.size(); ++i) {  // straight 0/255 alpha -> premultiplied
                const rfb::Bgra c = (s.pixels[i] >> 24) ? s.pixels[i] : 0u;
                std::memcpy(bgra.data() + i * 4, &c, 4);
            }
        }
        toMain([this, s, usable, bgra = std::move(bgra)]() mutable {
            pb::WorkerToCore m;
            auto* c = m.mutable_cursor_changed();
            c->set_surface_id(surfaceId_.value.toBytes());
            if (!usable) {
                if (s.width == 0 || s.height == 0)
                    c->set_hidden(true);
                else
                    c->set_system_default(true);  // oversized shape: fall back honestly
            } else {
                auto* sh = c->mutable_shape();
                sh->set_width(s.width);
                sh->set_height(s.height);
                sh->set_hotspot_x(s.hotspotX);
                sh->set_hotspot_y(s.hotspotY);
                sh->set_bgra(std::move(bgra));
            }
            send(m);
        });
    }
    void postRemoteClipboard(std::string text) {
        toMain([this, text = std::move(text)]() mutable { onRemoteClipboard(std::move(text)); });
    }

    // ---- rfb::ISessionEvents (engine thread) ----
    void stateChanged(rfb::SessionState s, const rfb::Failure* f) override {
        const std::uint64_t epoch = engineEpoch_.load();
        std::optional<rfb::Failure> failure;
        if (f)
            failure = *f;
        toMain([this, epoch, s, failure] {
            if (epoch == engineEpoch_)
                onEngineState(s, failure);
        });
    }
    void capabilitiesChanged(const rfb::Capabilities& c) override {
        const std::uint64_t epoch = engineEpoch_.load();
        toMain([this, epoch, c] {
            if (epoch == engineEpoch_)
                sendCapabilities(c);
        });
    }
    bool requestCredentials(const rfb::CredentialRequest& req, rfb::Credentials& out) override {
        const std::uint64_t id = credWaiter_.arm();
        const bool needUser = req.needUsername;
        toMain([this, id, needUser] {
            sendState(pb::WORKER_CONNECTION_STATE_AUTHENTICATING);
            pb::WorkerToCore m;
            auto* a = m.mutable_authentication_requested();
            a->set_request_id(id);
            a->set_kind(needUser ? pb::CREDENTIAL_KIND_PASSWORD : pb::CREDENTIAL_KIND_VNC_PASSWORD);
            a->set_username_hint(usernameHint_);
            send(m);
        });
        auto reply = credWaiter_.wait(kCredentialTimeout);
        if (!reply)
            return false;
        out.username = reply->username;
        out.password.assign(reply->password.data(), reply->password.size());  // rfb::SecretBuffer: wiped by the engine
        return true;                                                          // `reply` (SecureBuffer) is zeroised here
    }
    bool verifyServerCertificate(const rfb::CertificateInfo& info) override {
        const std::string pin = pinned_;  // immutable while the engine runs
        const bool match = !pin.empty() && pin == info.sha256Fingerprint;
        const bool mismatch = !pin.empty() && !match;
        const bool ask = pin.empty() && securityLevel_ != pb::SECURITY_LEVEL_REQUIRE_VERIFIED;
        const std::uint64_t id = ask ? certWaiter_.arm() : 0;
        toMain([this, id, info, match, mismatch] {
            sendState(pb::WORKER_CONNECTION_STATE_NEGOTIATING_SECURITY);
            pb::WorkerToCore m;
            auto* p = m.mutable_peer_identity_observed();
            p->set_request_id(id);
            p->mutable_identity()->set_fingerprint_sha256(info.sha256Fingerprint);
            p->mutable_identity()->set_subject(info.subject.substr(0, 512));
            p->mutable_identity()->set_issuer(info.issuer.substr(0, 512));
            p->mutable_identity()->set_encrypted_transport(true);
            p->mutable_identity()->set_chain_trusted(info.chainTrustedBySystem);
            p->set_matches_pinned(match);
            p->set_changed_from_pinned(mismatch);
            send(m);
        });
        if (match)
            return true;
        if (!ask)
            return false;  // mismatch or verified-only without a pin: fail closed
        auto d = certWaiter_.wait(kCertificateTimeout);
        return d && d->first && d->second == info.sha256Fingerprint;
    }
    void waitingForServerApproval(std::chrono::milliseconds timeout) override {
        const std::uint64_t epoch = engineEpoch_.load();
        toMain([this, epoch, timeout] {
            if (epoch != engineEpoch_)
                return;
            // macOS holds the login until the person at the Mac approves it (or its login window is up).
            sendState(pb::WORKER_CONNECTION_STATE_AUTHENTICATING, std::nullopt, false,
                      "waiting_for_remote_approval: the Mac is waiting for someone at it to allow screen sharing "
                      "(gives up after " +
                          std::to_string(timeout.count() / 1000) + " s)");
        });
    }
    void desktopSizeRequestSettled(const rfb::DesktopSizeOutcome& o) override {
        const std::uint64_t epoch = engineEpoch_.load();
        toMain([this, epoch, o] {
            if (epoch == engineEpoch_)
                onDesktopSizeSettled(o);
        });
    }

private:
    static std::uint64_t nowNs() { return frame::monotonicNowNs(); }

    void send(pb::WorkerToCore& m, std::span<const int> fds = {}) {
        m.set_schema_version(ipc::kSchemaVersion);
        m.set_session_id(session_.value.toBytes());
        m.set_sequence(++sequence_);
        m.set_monotonic_time_ns(nowNs());
        (void)(fds.empty() ? client_.send(m) : client_.sendWithFds(m, fds));
    }
    static pb::ErrorCode toPb(ErrorCode c) {
        switch (c) {
            case ErrorCode::Unknown:
                return pb::ERROR_CODE_UNKNOWN;
            case ErrorCode::InvalidArgument:
                return pb::ERROR_CODE_INVALID_ARGUMENT;
            case ErrorCode::NotFound:
                return pb::ERROR_CODE_NOT_FOUND;
            case ErrorCode::AlreadyExists:
                return pb::ERROR_CODE_ALREADY_EXISTS;
            case ErrorCode::PermissionDenied:
                return pb::ERROR_CODE_PERMISSION_DENIED;
            case ErrorCode::Unauthenticated:
                return pb::ERROR_CODE_UNAUTHENTICATED;
            case ErrorCode::IdentityMismatch:
                return pb::ERROR_CODE_IDENTITY_MISMATCH;
            case ErrorCode::Unsupported:
                return pb::ERROR_CODE_UNSUPPORTED;
            case ErrorCode::Unavailable:
                return pb::ERROR_CODE_UNAVAILABLE;
            case ErrorCode::Timeout:
                return pb::ERROR_CODE_TIMEOUT;
            case ErrorCode::ProtocolError:
                return pb::ERROR_CODE_PROTOCOL_ERROR;
            case ErrorCode::ResourceExhausted:
                return pb::ERROR_CODE_RESOURCE_EXHAUSTED;
            case ErrorCode::IoError:
                return pb::ERROR_CODE_IO_ERROR;
            case ErrorCode::Internal:
                return pb::ERROR_CODE_INTERNAL;
            case ErrorCode::Cancelled:
                return pb::ERROR_CODE_CANCELLED;
            case ErrorCode::Locked:
                return pb::ERROR_CODE_LOCKED;
        }
        return pb::ERROR_CODE_UNKNOWN;
    }
    void sendState(pb::WorkerConnectionState st, const std::optional<Error>& err = std::nullopt, bool retryable = false,
                   const std::string& detail = {}) {
        pb::WorkerToCore m;
        auto* s = m.mutable_connection_state_changed();
        s->set_state(st);
        if (err) {
            s->mutable_error()->set_code(toPb(err->code));
            s->mutable_error()->set_message(err->message);
        }
        s->set_retryable(retryable);
        s->set_detail(detail);
        send(m);
    }

    // ---- core -> worker ----
    void onPayload(const QByteArray& payload) {
        // Direct slot of Client::messageReceived: the only place the message's descriptors can be claimed.
        // Anything not consumed by a handler below is closed when `fds` goes out of scope.
        ipc::ReceivedFds fds = client_.takeReceivedFds();
        auto parsed = ipc::parseMessage<pb::CoreToWorker>(payload);
        if (!parsed) {
            shutdown(4, "malformed message from core", false);
            return;
        }
        pb::CoreToWorker& c = *parsed;
        if (!helloAccepted_) {
            if (!c.has_hello_reply() || !c.hello_reply().accepted()) {
                shutdown(5, "hello rejected", false);
                return;
            }
            helloAccepted_ = true;
            if (c.hello_reply().max_message_bytes())
                client_.setMaxMessageBytes(c.hello_reply().max_message_bytes());
            pb::WorkerToCore m;
            auto* r = m.mutable_worker_ready();
            r->set_protocol(pb::PROTOCOL_VNC);
            r->set_worker_version(kWorkerVersion);
            r->set_engine_version("remotewm-rfb 3.8");
            send(m);
            sendState(pb::WORKER_CONNECTION_STATE_IDLE);
            metricsTimer_.start();
            return;
        }
        switch (c.command_case()) {
            case pb::CoreToWorker::kConnect:
                onConnect(c.connect());
                break;
            case pb::CoreToWorker::kProvideCredential:
                onCredential(*c.mutable_provide_credential(), fds);
                break;
            case pb::CoreToWorker::kCertificateDecision: {
                const auto& d = c.certificate_decision();
                certWaiter_.answer(d.request_id(), std::pair<bool, std::string>{d.accept(), d.fingerprint_sha256()});
                break;
            }
            case pb::CoreToWorker::kDisconnect:
                stopEngine(true);
                break;
            case pb::CoreToWorker::kSetVisibility:
                onVisibility(c.set_visibility().tier(), c.set_visibility().target_fps());
                break;
            case pb::CoreToWorker::kRequestResolution:
                onRequestResolution(c.request_resolution());
                break;
            case pb::CoreToWorker::kRequestFullRefresh:
                if (engine_ && connected_)
                    engine_->requestFullRefresh();
                break;
            case pb::CoreToWorker::kReleaseAllInput:
                releaseAll();
                break;
            case pb::CoreToWorker::kSendSpecialKey:
                onSpecialKey(c.send_special_key().key());
                break;
            case pb::CoreToWorker::kSetClipboardPolicy:
                clipPolicy_ = c.set_clipboard_policy().policy();
                break;
            case pb::CoreToWorker::kOfferClipboard:
                onCoreOffer(c.offer_clipboard());
                break;
            case pb::CoreToWorker::kClipboardData:
                onCoreClipboardData(c.clipboard_data());
                break;
            case pb::CoreToWorker::kClipboardRequest:
                onCoreClipboardRequest(c.clipboard_request());
                break;
            case pb::CoreToWorker::kSetAudioPolicy:
                break;  // generic RFB has no audio (capability false)
            case pb::CoreToWorker::kShutdown:
                shutdown(0, "shutdown requested", true);
                break;
            case pb::CoreToWorker::kInput:
                onInput(c.input());
                break;
            case pb::CoreToWorker::kWindowCommand:
                break;  // seamless windows not supported over RFB
            default:
                break;
        }
    }

    static std::string optionValue(const pb::Connect& c, const char* key) {
        const auto it = c.protocol_options().find(key);
        return it == c.protocol_options().end() ? std::string() : it->second;
    }
    static bool optionTrue(const pb::Connect& c, const char* key) {
        const auto it = c.protocol_options().find(key);
        return it != c.protocol_options().end() && (it->second == "true" || it->second == "1");
    }

    void onConnect(const pb::Connect& c) {
        stopEngine(false);
        rfb::ClientConfig cfg;
        cfg.host = c.host();
        cfg.port = static_cast<std::uint16_t>(c.port() ? std::min<std::uint32_t>(c.port(), 65535) : 5900);
        if (c.connect_timeout_ms())
            cfg.connectTimeout = std::chrono::milliseconds(c.connect_timeout_ms());
        // Security policy (design §9.4, §15.6, §26.4): plaintext VNC only on loopback or when the
        // profile explicitly opts in (ALLOW_UNENCRYPTED == trusted tunnel/LAN); never when
        // require_encryption is set. "None" additionally needs vnc.allow_none and loopback.
        auto& pol = cfg.session.policy;
        const auto& sec = c.security();
        pol.trustedTunnel = sec.level() == pb::SECURITY_LEVEL_ALLOW_UNENCRYPTED;
        pol.requireEncryption = sec.require_encryption();
        pol.allowVncAuth = true;  // plaintext use is gated by trustedTunnel/loopback above
        pol.allowNone = optionTrue(c, "vnc.allow_none");
        pol.allowNoAuthOverTls = pol.allowNone;
        pol.allowAnonymousTls = optionTrue(c, "vnc.allow_anonymous_tls");
        // macOS Screen Sharing (ADR 0011): "dh" (default) = security type 30, "rsa" = also type 33 (preferred;
        // unverified wire format, opt-in), "off" = never use Apple authentication (VNC password only).
        const std::string apple = optionValue(c, "vnc.apple_auth");
        pol.allowAppleDh = apple != "off";
        pol.allowAppleRsa = apple == "rsa";
        if (const std::string t = optionValue(c, "vnc.approval_timeout_s"); !t.empty()) {
            const long v = std::strtol(t.c_str(), nullptr, 10);
            if (v >= 5 && v <= 600)
                cfg.session.approvalTimeout = std::chrono::seconds(v);
        }
        cfg.session.shared = !optionTrue(c, "vnc.exclusive");
        cfg.session.initialTier = toTier(c.initial_visibility());
        pinned_ = sec.pinned_fingerprint_sha256();
        securityLevel_ = sec.level();
        clipPolicy_ = c.clipboard_policy();
        viewOnly_ = c.view_only();
        usernameHint_ = c.username();
        if (c.seamless_windows())
            log::info(kLog, "worker.seamless_unsupported");

        credWaiter_.cancel(false);
        certWaiter_.cancel(false);
        ++engineEpoch_;
        caps_ = {};
        connected_ = false;
        sendState(pb::WORKER_CONNECTION_STATE_CONNECTING);
        engine_ = std::make_unique<rfb::Client>(cfg, sink_, *this);
        if (auto st = engine_->start(); !st) {
            engine_.reset();
            sendState(pb::WORKER_CONNECTION_STATE_FAILED, st.error(), false);
        }
    }

    void onCredential(pb::ProvideCredential& c, ipc::ReceivedFds& fds) {
        const bool inlineDelivery = c.secret_case() == pb::ProvideCredential::kInlineSecret;
        // Reads the one-shot descriptor straight into secure memory; wipes any inline bytes in `c`.
        auto secret =
            vault::receiveCredential(c, fds,
                                     options_.allowInlineCredentials ? vault::InlineSecretPolicy::AllowForTestsOnly
                                                                     : vault::InlineSecretPolicy::Forbid);
        if (!secret) {
            if (secret.error().code != ErrorCode::Cancelled)
                log::warn(kLog, "worker.credential_rejected",
                          {{"reason", secret.error().message}});  // never the secret
            credWaiter_.decline(c.request_id());  // wake the engine: no credential => AuthenticationCancelled
            return;
        }
        if (inlineDelivery)
            log::warn(kLog, "worker.credential_inline_deprecated",
                      {{"hint", "use the one-shot descriptor (credential_fd_passed)"}});
        SecretReply r;
        r.username = c.username().empty() ? usernameHint_ : c.username();
        r.password = std::move(*secret);
        credWaiter_.answer(c.request_id(), std::move(r));  // an unmatched reply is zeroised with `r`
    }

    void onEngineState(rfb::SessionState s, const std::optional<rfb::Failure>& f) {
        switch (s) {
            case rfb::SessionState::Handshaking:
                sendState(pb::WORKER_CONNECTION_STATE_NEGOTIATING_SECURITY);
                break;
            case rfb::SessionState::Authenticating:
                sendState(pb::WORKER_CONNECTION_STATE_AUTHENTICATING);
                break;
            case rfb::SessionState::Running:
                connected_ = true;
                sendState(pb::WORKER_CONNECTION_STATE_CONNECTED);
                break;
            case rfb::SessionState::Failed:
            case rfb::SessionState::Closed: {
                connected_ = false;
                ++engineEpoch_;
                failOutstandingResolution(caps_.width, caps_.height);
                engine_.reset();  // joins the (finished) engine thread
                destroySurfaceAndAnnounce();
                if (f && f->kind != rfb::FailureKind::None) {
                    using K = rfb::FailureKind;
                    const bool retry =
                        f->kind == K::ConnectFailed || f->kind == K::Timeout || f->kind == K::ConnectionLost;
                    if (f->kind == K::ProtocolViolation || f->kind == K::LimitExceeded) {
                        pb::WorkerToCore m;
                        auto* e = m.mutable_fatal_protocol_error();
                        e->mutable_error()->set_code(toPb(f->error.code));
                        e->mutable_error()->set_message(f->error.message);
                        e->set_hostile_input_suspected(true);
                        send(m);
                    }
                    sendState(pb::WORKER_CONNECTION_STATE_FAILED, f->error, retry, rfb::toString(f->kind));
                } else {
                    sendState(pb::WORKER_CONNECTION_STATE_DISCONNECTED);
                }
                break;
            }
            default:
                break;
        }
    }

    // ---- resolution requests: exactly one DisplayRequestResult per RequestResolution ----
    void sendDisplayResult(bool applied, const Status& st, std::uint32_t w, std::uint32_t h) {
        pb::WorkerToCore m;
        auto* r = m.mutable_display_request_result();
        r->set_applied(applied);
        if (!st) {
            r->mutable_error()->set_code(toPb(st.error().code));
            r->mutable_error()->set_message(st.error().message);
        }
        r->set_width(w);
        r->set_height(h);
        send(m);
    }
    void onRequestResolution(const pb::RequestResolution& rr) {
        const auto& d = rr.display();
        // `automatic` is not interpreted: the §25.4 area/interval guard is RDP's. For RFB (§26.6) core
        // debounces; here only "one outstanding request" applies, to both kinds.
        Status st;
        if (!engine_ || !connected_)
            st = fail(ErrorCode::Unavailable, "not connected");
        else if (d.width() == 0 || d.height() == 0 || d.width() > kMaxDesktopDimension ||
                 d.height() > kMaxDesktopDimension)
            st = fail(ErrorCode::InvalidArgument, "resize out of range");
        else if (!caps_.resize)
            st = fail(ErrorCode::Unsupported, "server does not support SetDesktopSize (no ExtendedDesktopSize)");
        else if (resolutionOutstanding_)
            st = fail(ErrorCode::Unavailable, "a resize is already outstanding");
        if (!st) {
            // Nothing was sent to the server: answer right away; core falls back to local scaling (§26.6).
            log::info(kLog, "worker.resize_not_applied",
                      {{"code", toString(st.error().code)}, {"reason", st.error().message}});
            sendDisplayResult(false, st, caps_.width, caps_.height);
            return;
        }
        resolutionOutstanding_ = true;  // settled by onDesktopSizeSettled or failOutstandingResolution
        engine_->requestDesktopSize(static_cast<std::uint16_t>(d.width()), static_cast<std::uint16_t>(d.height()));
    }
    void onDesktopSizeSettled(const rfb::DesktopSizeOutcome& o) {
        if (!resolutionOutstanding_)
            return;  // not ours (already answered when its session went away)
        resolutionOutstanding_ = false;
        if (!o.applied)
            log::info(kLog, "worker.resize_not_applied",
                      {{"code", o.status ? "ok" : toString(o.status.error().code)},
                       {"server_status", o.serverStatus},
                       {"width", o.width},
                       {"height", o.height}});
        // Never claim success without a reason for failure, never report failure as success.
        Status st = o.status;
        if (!o.applied && st)
            st = fail(ErrorCode::Unknown, "resize not applied");
        sendDisplayResult(o.applied, o.applied ? Status{} : st, o.width, o.height);
    }
    // The engine is going away (or already gone) with a request unanswered: its callbacks are dropped
    // from here on, so answer now. `w`/`h`: the last desktop size the session had.
    void failOutstandingResolution(std::uint32_t w, std::uint32_t h) {
        if (!resolutionOutstanding_)
            return;
        resolutionOutstanding_ = false;
        sendDisplayResult(
            false, fail(ErrorCode::Unavailable, "session ended before the server answered the resize request"), w, h);
    }

    void stopEngine(bool announce) {
        if (!engine_)
            return;
        ++engineEpoch_;  // drop queued callbacks of the old engine
        failOutstandingResolution(caps_.width, caps_.height);
        credWaiter_.cancel();
        certWaiter_.cancel();
        if (connected_)
            engine_->releaseAll();
        if (announce)
            sendState(pb::WORKER_CONNECTION_STATE_DISCONNECTING);
        if (connected_)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));  // let the key-ups reach the wire
        engine_.reset();
        connected_ = false;
        credWaiter_.cancel(false);
        certWaiter_.cancel(false);
        destroySurfaceAndAnnounce();
        if (announce)
            sendState(pb::WORKER_CONNECTION_STATE_DISCONNECTED);
    }

    void destroySurfaceAndAnnounce() {
        const std::uint64_t gen = announcedGeneration_;
        sink_.destroySurface();
        if (gen) {
            pb::WorkerToCore m;
            auto* d = m.mutable_frame_surface_destroyed();
            d->set_surface_id(surfaceId_.value.toBytes());
            d->set_generation(gen);
            send(m);
            announcedGeneration_ = 0;
        }
    }

    void sendCapabilities(const rfb::Capabilities& c) {
        caps_ = c;
        pb::WorkerToCore m;
        auto* k = m.mutable_capabilities_changed()->mutable_capabilities();
        k->set_session_id(session_.value.toBytes());
        k->set_protocol(pb::PROTOCOL_VNC);
        k->set_mode(pb::SESSION_MODE_CONSOLE_MIRROR);
        k->mutable_video()->set_dynamic_resolution(c.resize);
        k->mutable_video()->set_multi_monitor(false);
        k->mutable_video()->set_remote_cursor(c.remoteCursor);
        k->mutable_video()->set_relative_pointer(false);
        k->mutable_video()->set_max_width(16384);
        k->mutable_video()->set_max_height(16384);
        k->mutable_input()->set_unicode_text(true);  // via Unicode keysyms
        k->mutable_input()->set_physical_scancodes(false);
        k->mutable_input()->set_keysyms(true);
        k->mutable_input()->set_secure_attention_sequence(pb::SECURE_ATTENTION_SUPPORT_NONE);
        k->mutable_clipboard()->set_text(c.clipboardText);
        k->mutable_clipboard()->set_files(false);
        k->mutable_audio()->set_playback(false);
        k->mutable_audio()->set_capture(false);
        k->mutable_session()->set_suppress_output(true);  // update requests are paused while hidden
        k->mutable_identity()->set_encrypted_transport(c.encrypted);
        k->mutable_identity()->set_peer_verified(c.serverIdentityVerified);
        k->set_seamless_windows(false);
        send(m);
    }

    // ---- frames ----
    void onSurface(const SurfaceEvent& e) {
        pb::WorkerToCore m;
        auto* s = m.mutable_frame_surface_created();
        s->set_surface_id(surfaceId_.value.toBytes());
        if (e.ringFd)
            s->set_ring_fd_attached(true);  // shm_name stays empty
        else
            s->set_shm_name(e.name);
        s->set_width(e.width);
        s->set_height(e.height);
        s->set_stride(e.stride);
        s->set_pixel_format(pb::PIXEL_FORMAT_BGRX8888);
        s->set_buffer_count(e.buffers);
        s->set_shm_size_bytes(e.bytes);
        s->set_generation(e.generation);
        if (e.ringFd) {
            const int ringFd = e.ringFd->get();
            send(m,
                 std::span<const int>(&ringFd, 1));  // duplicated by the connection; the event's copy closes with `e`
        } else {
            send(m);
        }
        if (e.destroyedGeneration) {
            pb::WorkerToCore r;
            auto* rr = r.mutable_remote_desktop_resized();
            rr->set_surface_id(surfaceId_.value.toBytes());
            rr->set_width(e.width);
            rr->set_height(e.height);
            send(r);
            pb::WorkerToCore d;
            d.mutable_frame_surface_destroyed()->set_surface_id(surfaceId_.value.toBytes());
            d.mutable_frame_surface_destroyed()->set_generation(e.destroyedGeneration);
            send(d);
        }
        announcedGeneration_ = e.generation;
    }
    void flushFrame() {
        pb::WorkerToCore m;
        auto* f = m.mutable_frame_ready();
        {
            std::lock_guard lk(frameMu_);
            framePending_ = false;
            if (pendingGen_ != announcedGeneration_)
                return;  // stale (surface replaced/destroyed)
            f->set_frame_sequence(pendingSeq_);
            f->set_generation(pendingGen_);
            f->set_full(pendingFull_);
            for (const auto& r : pendingRects_) {
                auto* pr = f->add_dirty_rects();
                pr->set_x(static_cast<std::int32_t>(r.x));
                pr->set_y(static_cast<std::int32_t>(r.y));
                pr->set_width(r.width);
                pr->set_height(r.height);
            }
        }
        f->set_surface_id(surfaceId_.value.toBytes());
        f->set_capture_time_ns(nowNs());
        send(m);
    }

    // ---- input ----
    bool inputAllowed() const { return engine_ && connected_ && !viewOnly_; }
    void onInput(const pb::InputEnvelope& in) {
        if (in.has_release_all()) {
            releaseAll();
            return;
        }
        if (!inputAllowed())
            return;
        if (in.has_keyboard()) {
            const auto& k = in.keyboard();
            if (k.keysym() != 0) {  // layout-resolved symbol supplied by the controller
                if (!(k.repeat() && !k.pressed()))
                    engine_->sendKey(k.keysym(), k.pressed());
                return;
            }
            input::KeyEvent ev;
            // Accept both a bare page-0x07 usage id and the page-qualified form used by remotewm::input.
            if (k.physical_usage() != 0)
                ev.usage = k.physical_usage() < 0x10000u ? (0x00070000u | k.physical_usage()) : k.physical_usage();
            const std::uint32_t u = k.unicode_scalar();
            if (u != 0 && u <= 0x10FFFF && !(u >= 0xD800 && u <= 0xDFFF))
                ev.unicode = static_cast<char32_t>(u);
            ev.platformScancode = k.platform_scancode();
            ev.pressed = k.pressed();
            ev.repeat = k.repeat();
            ev.modifiers = k.active_modifiers() & 0x7F;  // ModifierMask bits coincide with input::Mod
            ev.timeNs = k.monotonic_time_ns();
            const auto mode = k.preference() == pb::INPUT_ENCODING_PREFERENCE_UNICODE ? input::KeyboardMode::Text
                              : k.preference() == pb::INPUT_ENCODING_PREFERENCE_PHYSICAL
                                  ? input::KeyboardMode::Physical
                                  : input::KeyboardMode::Combined;
            for (const auto& e : input::encodeRfbKey(ev, mode))
                engine_->sendKey(e.keysym, e.down);
        } else if (in.has_pointer()) {
            const auto& p = in.pointer();
            if (p.relative())
                return;  // RFB has no relative pointer (capability false)
            lastX_ = static_cast<std::uint16_t>(std::clamp(p.x(), 0, 65535));
            lastY_ = static_cast<std::uint16_t>(std::clamp(p.y(), 0, 65535));
            std::uint8_t mask = 0;
            if (p.buttons() & pb::POINTER_BUTTON_MASK_LEFT)
                mask |= input::rfb::MaskLeft;
            if (p.buttons() & pb::POINTER_BUTTON_MASK_MIDDLE)
                mask |= input::rfb::MaskMiddle;
            if (p.buttons() & pb::POINTER_BUTTON_MASK_RIGHT)
                mask |= input::rfb::MaskRight;
            if (p.buttons() & pb::POINTER_BUTTON_MASK_BACK)
                mask |= input::rfb::MaskBack;
            heldMask_ = mask;
            engine_->sendPointer(lastX_, lastY_, mask);
            auto pulses = [&](std::int32_t delta, std::uint8_t positive, std::uint8_t negative) {
                if (delta == 0)
                    return;
                const int n = std::clamp((std::abs(delta) + 119) / 120, 1, 16);
                const std::uint8_t bit = delta > 0 ? positive : negative;
                for (int i = 0; i < n; ++i) {
                    engine_->sendPointer(lastX_, lastY_, static_cast<std::uint8_t>(mask | bit));
                    engine_->sendPointer(lastX_, lastY_, mask);
                }
            };
            pulses(p.wheel_delta_y(), input::rfb::MaskWheelUp, input::rfb::MaskWheelDown);
            pulses(p.wheel_delta_x(), input::rfb::MaskWheelRight, input::rfb::MaskWheelLeft);
        }
    }
    void releaseAll() {
        heldMask_ = 0;
        if (engine_ && connected_)
            engine_->releaseAll();
    }
    void tap(std::initializer_list<std::uint32_t> keysyms) {
        for (auto it = keysyms.begin(); it != keysyms.end(); ++it)
            engine_->sendKey(*it, true);
        for (auto it = std::rbegin(keysyms); it != std::rend(keysyms); ++it)
            engine_->sendKey(*it, false);
    }
    void onSpecialKey(pb::SpecialKey k) {
        if (!inputAllowed())
            return;
        constexpr std::uint32_t Ctrl = 0xFFE3, Alt = 0xFFE9, Super = 0xFFEB;
        switch (k) {
            case pb::SPECIAL_KEY_SECURE_ATTENTION:
                tap({Ctrl, Alt, 0xFFFF});
                break;  // best effort; server may filter it
            case pb::SPECIAL_KEY_SUPER:
                tap({Super});
                break;
            case pb::SPECIAL_KEY_ALT_TAB:
                tap({Alt, 0xFF09});
                break;
            case pb::SPECIAL_KEY_ALT_F4:
                tap({Alt, 0xFFC1});
                break;
            case pb::SPECIAL_KEY_PRINT_SCREEN:
                tap({0xFF61});
                break;
            case pb::SPECIAL_KEY_CTRL_ESC:
                tap({Ctrl, 0xFF1B});
                break;
            case pb::SPECIAL_KEY_LOCK_SCREEN:
                tap({Super, 0x6C});
                break;
            default:
                break;
        }
    }
    static rfb::VisibilityTier toTier(pb::VisibilityTier t) {
        switch (t) {
            case pb::VISIBILITY_TIER_VISIBLE:
                return rfb::VisibilityTier::Visible;
            case pb::VISIBILITY_TIER_THUMBNAIL:
                return rfb::VisibilityTier::Thumbnail;
            case pb::VISIBILITY_TIER_HIDDEN_PERSISTENT:
            case pb::VISIBILITY_TIER_SHIELDED:
            case pb::VISIBILITY_TIER_DISCONNECTED:
                return rfb::VisibilityTier::Hidden;
            default:
                return rfb::VisibilityTier::Focused;
        }
    }
    void onVisibility(pb::VisibilityTier tier, std::uint32_t targetFps) {
        if (!engine_)
            return;
        engine_->setTargetFps(targetFps);          // 0 = the tier's default pacing
        engine_->setVisibilityTier(toTier(tier));  // reveal triggers a full refresh in the engine
    }

    // ---- clipboard (text; contents never logged) ----
    bool clipToRemote() const {
        return clipPolicy_.direction() == pb::CLIPBOARD_DIRECTION_TO_REMOTE ||
               clipPolicy_.direction() == pb::CLIPBOARD_DIRECTION_BIDIRECTIONAL;
    }
    bool clipFromRemote() const {
        return clipPolicy_.direction() == pb::CLIPBOARD_DIRECTION_FROM_REMOTE ||
               clipPolicy_.direction() == pb::CLIPBOARD_DIRECTION_BIDIRECTIONAL;
    }
    void onRemoteClipboard(std::string text) {
        if (!clipFromRemote())
            return;
        const std::uint64_t cap = clipPolicy_.max_bytes() ? clipPolicy_.max_bytes() : kDefaultClipboardCap;
        if (text.size() > cap) {
            wipe(text);
            return;
        }
        wipe(remoteClip_);
        remoteClip_ = std::move(text);
        char id[16] = {};
        if (!posix::randomBytes(id, sizeof id))
            return;
        remoteOfferId_.assign(id, sizeof id);
        pb::WorkerToCore m;
        auto* o = m.mutable_clipboard_offer();
        o->set_offer_id(remoteOfferId_);
        o->set_origin_session_id(session_.value.toBytes());
        auto* f = o->add_formats();
        f->set_format(pb::CLIPBOARD_FORMAT_TEXT_UTF8);
        f->set_size_bytes(remoteClip_.size());
        o->set_total_size_bytes(remoteClip_.size());
        o->set_monotonic_time_ns(nowNs());
        send(m);
    }
    void onCoreClipboardRequest(const pb::ClipboardRequest& r) {
        pb::WorkerToCore m;
        auto* d = m.mutable_clipboard_data();
        d->set_offer_id(r.offer_id());
        d->set_format(pb::CLIPBOARD_FORMAT_TEXT_UTF8);
        if (!clipFromRemote())
            d->mutable_error()->set_code(pb::ERROR_CODE_PERMISSION_DENIED);
        else if (r.offer_id() != remoteOfferId_ || r.format() != pb::CLIPBOARD_FORMAT_TEXT_UTF8)
            d->mutable_error()->set_code(pb::ERROR_CODE_NOT_FOUND);
        else if (r.max_bytes() && remoteClip_.size() > r.max_bytes())
            d->mutable_error()->set_code(pb::ERROR_CODE_RESOURCE_EXHAUSTED);
        else
            d->set_data(remoteClip_);
        send(m);
    }
    void onCoreOffer(const pb::ClipboardOffer& o) {
        if (!clipToRemote() || !engine_ || !connected_)
            return;
        bool text = false;
        for (const auto& f : o.formats())
            text = text || f.format() == pb::CLIPBOARD_FORMAT_TEXT_UTF8;
        if (!text)
            return;
        coreOfferId_ = o.offer_id();
        pb::WorkerToCore m;
        auto* r = m.mutable_clipboard_request();
        r->set_offer_id(coreOfferId_);
        r->set_format(pb::CLIPBOARD_FORMAT_TEXT_UTF8);
        r->set_max_bytes(clipPolicy_.max_bytes() ? clipPolicy_.max_bytes() : kDefaultClipboardCap);
        send(m);
    }
    void onCoreClipboardData(const pb::ClipboardData& d) {
        if (!clipToRemote() || !engine_ || !connected_ || d.offer_id() != coreOfferId_ || d.has_error())
            return;
        engine_->clientCutText(
            d.data());  // UTF-8 via the extended clipboard when negotiated, else Latin-1 ('?' substitution)
    }

    void sendMetrics() {
        pb::WorkerToCore m;
        auto* x = m.mutable_metrics_updated();
        const std::uint64_t published = sink_.published.load();
        if (engine_) {
            const auto st = engine_->stats();
            x->set_frames_decoded(st.frames);
            x->set_bytes_received(st.bytesIn);
            x->set_bytes_sent(st.bytesOut);
        }
        x->set_frames_published(published);
        x->set_frames_dropped(sink_.dropped.load());
        x->set_current_fps_x10(
            static_cast<std::uint32_t>(std::min<std::uint64_t>((published - lastPublished_) * 10, 100000)));
        lastPublished_ = published;
        if (const std::uint64_t rss = platform::residentSetBytes())
            x->set_rss_bytes(rss);
        send(m);
    }

    void shutdown(int code, const char* reason, bool notify) {
        if (exiting_)
            return;
        exiting_ = true;
        metricsTimer_.stop();
        ++engineEpoch_;
        if (client_.isConnected())
            failOutstandingResolution(caps_.width, caps_.height);
        credWaiter_.cancel();
        certWaiter_.cancel();
        if (engine_) {
            if (connected_) {
                engine_->releaseAll();
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            engine_.reset();
        }
        sink_.destroySurface();
        wipe(remoteClip_);
        if (notify && client_.isConnected()) {
            pb::WorkerToCore m;
            m.mutable_worker_exiting()->set_exit_code(code);
            m.mutable_worker_exiting()->set_reason(reason);
            send(m);
            if (auto* c = client_.connection())
                c->flush(500);
        }
        log::info(kLog, "worker.exiting", {{"code", code}, {"reason", reason}});
        QCoreApplication::exit(code);
    }

    SessionId session_;
    SurfaceId surfaceId_ = SurfaceId::generate();
    ipc::Client client_;
    std::string token_;
    const WorkerOptions options_;
    RingSink sink_;
    std::unique_ptr<rfb::Client> engine_;
    std::atomic<std::uint64_t> engineEpoch_{0};
    Waiter<SecretReply> credWaiter_;
    Waiter<std::pair<bool, std::string>> certWaiter_;
    QTimer metricsTimer_;
    std::uint64_t sequence_ = 0, lastPublished_ = 0, announcedGeneration_ = 0;
    bool helloAccepted_ = false, exiting_ = false, viewOnly_ = false, connected_ = false;
    bool resolutionOutstanding_ = false;  // a RequestResolution is with the engine, its result not yet sent
    std::atomic<int> securityLevel_{pb::SECURITY_LEVEL_UNSPECIFIED};
    std::string pinned_;
    pb::ClipboardPolicy clipPolicy_;
    std::string usernameHint_, remoteClip_, remoteOfferId_, coreOfferId_;
    rfb::Capabilities caps_;
    std::uint8_t heldMask_ = 0;
    std::uint16_t lastX_ = 0, lastY_ = 0;
    std::mutex frameMu_;
    bool framePending_ = false, pendingFull_ = false;
    std::uint64_t pendingSeq_ = 0, pendingGen_ = 0;
    std::vector<frame::Rect> pendingRects_;
};

rfb::FrameBufferView RingSink::resize(std::uint16_t w, std::uint16_t h) {
    const std::uint64_t gen = generation.load() + 1;
    auto created = fdRings_ ? frame::FrameRingWriter::createMemfd(w, h, 3, frame::PixelFormat::Bgrx8888)
                            : frame::FrameRingWriter::create(frame::makeRingName(session_, gen), w, h, 3,
                                                             frame::PixelFormat::Bgrx8888);
    if (!created) {
        log::error(kLog, "worker.ring_create_failed", {{"reason", created.error().message}});
        return {};  // engine fails the session with ResourceExhausted
    }
    SurfaceEvent e;
    if (created->isMemfd()) {  // the descriptor travels inside the event (this is the engine thread)
        auto dup = created->dupFd();
        if (!dup) {
            log::error(kLog, "worker.ring_dup_failed", {{"reason", dup.error().message}});
            return {};
        }
        e.ringFd = std::make_shared<vault::UniqueFd>(*dup);
    }
    e.destroyedGeneration = writer_ ? generation.load() : 0;
    if (writer_)
        droppedBase_ += writer_->droppedFrames();
    writer_.emplace(std::move(*created));  // the new ring exists before the old one goes away
    generation.store(gen);
    rects_.clear();
    overflow_ = false;
    first_ = true;
    w_ = w;
    h_ = h;
    fb_.assign(static_cast<std::size_t>(w) * h, 0xFF000000u);
    e.name = writer_->name();
    e.width = w;
    e.height = h;
    e.stride = writer_->stride();
    e.buffers = writer_->geometry().bufferCount;
    e.bytes = writer_->geometry().totalSize;
    e.generation = gen;
    worker_.postSurface(std::move(e));
    return {reinterpret_cast<std::uint8_t*>(fb_.data()), static_cast<std::size_t>(w) * 4};
}

void RingSink::frameComplete() {
    if (!writer_)
        return;
    if (rects_.empty() && !overflow_ && !first_)
        return;  // empty update: nothing new to show
    const bool full = overflow_ || first_;
    auto span = writer_->beginFrame(frame::BeginMode::PreserveLatest);
    if (span.empty()) {
        log::warn(kLog, "worker.begin_frame_failed");
        return;  // keep the accumulated damage for the next attempt
    }
    auto* dst = reinterpret_cast<std::uint8_t*>(span.data());
    const std::size_t stride = writer_->stride();
    auto copyRect = [&](std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
        if (x >= w_ || y >= h_)
            return;
        w = std::min(w, w_ - x);
        h = std::min(h, h_ - y);
        for (std::uint32_t j = 0; j < h; ++j)
            std::memcpy(dst + (y + j) * stride + static_cast<std::size_t>(x) * 4,
                        fb_.data() + static_cast<std::size_t>(y + j) * w_ + x, static_cast<std::size_t>(w) * 4);
    };
    if (full)
        copyRect(0, 0, w_, h_);
    else
        for (const auto& r : rects_)
            copyRect(r.x, r.y, r.width, r.height);
    const auto pub = writer_->publish(rects_, full);
    if (pub) {
        first_ = false;
        published.fetch_add(1);
        dropped.store(droppedBase_ + writer_->droppedFrames());
        worker_.postFrame(generation.load(), writer_->publishedFrame(), std::move(rects_), full);
    } else {
        log::warn(kLog, "worker.publish_failed",
                  {{"code", toString(pub.error().code)}, {"reason", pub.error().message}});
    }
    rects_.clear();
    overflow_ = false;
}

void RingSink::cursor(const rfb::CursorShape& s) {
    worker_.postCursor(s);
}
void RingSink::serverCutText(const std::string& utf8) {
    worker_.postRemoteClipboard(utf8);
}

void RingSink::destroySurface() {
    writer_.reset();
    fb_.clear();
    fb_.shrink_to_fit();
    rects_.clear();
}

}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    log::setProcessName("remotewm-vnc-worker");
    QString ipcPath;
    std::optional<SessionId> session;
    bool tokenStdin = false;
    const char* usage =
        "usage: remotewm-vnc-worker --session-id <uuid> --ipc <socket-path> --token-stdin\n"
        "       [--fd-rings | --legacy-shm] [--allow-inline-credentials | --forbid-inline-credentials]\n";
    WorkerOptions options;
    if (const char* v = std::getenv("REMOTEWM_FD_RINGS"); v && *v)
        options.fdRings = std::strcmp(v, "0") != 0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--session-id" && i + 1 < argc)
            session = SessionId::parse(argv[++i]);
        else if (a == "--ipc" && i + 1 < argc)
            ipcPath = QString::fromLocal8Bit(argv[++i]);
        else if (a == "--token-stdin")
            tokenStdin = true;
        else if (a == "--fd-rings")
            options.fdRings = true;
        else if (a == "--legacy-shm")
            options.fdRings = false;
        else if (a == "--allow-inline-credentials" || a == "--test-allow-inline-credential")
            options.allowInlineCredentials = true;
        else if (a == "--forbid-inline-credentials")
            options.allowInlineCredentials = false;
        else if (a == "--version") {
            std::printf("remotewm-vnc-worker %s (in-house RFB 3.8 engine)\n", kWorkerVersion);
            return 0;
        } else {
            std::fputs(usage, stderr);
            return 2;
        }
    }
    if (!session || ipcPath.isEmpty() || !tokenStdin) {
        std::fputs(usage, stderr);
        return 2;
    }
    std::string hex;
    std::getline(std::cin, hex);
    std::string token;
    auto nib = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    bool bad = hex.empty() || hex.size() % 2 != 0 || hex.size() > 512;
    for (std::size_t i = 0; !bad && i < hex.size(); i += 2) {
        const int hi = nib(hex[i]), lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0)
            bad = true;
        else
            token.push_back(static_cast<char>(hi * 16 + lo));
    }
    rfb::secureZero(hex.data(), hex.size());
    if (bad) {
        std::fputs("remotewm-vnc-worker: invalid token on stdin\n", stderr);
        return 2;
    }
    Worker worker(*session, ipcPath, std::move(token), options);
    return worker.run();
}
