// rws-rdp-worker: one RDP session per process (design §20.2, §25; docs/protocol/worker-launch.md).
//   rws-rdp-worker --session-id <uuid> --ipc <socket-path> --token-stdin
// Threads: the Qt main thread owns IPC and all worker state; the engine thread only calls the
// RingSink and the RdpCallbacks below, which marshal to the Qt thread with queued invocations.
// The engine thread blocks on core only inside Waiter::wait (bounded).
#include <sys/random.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>

// frame_ring.h has a member named `slots`: it must precede every Qt header (Qt keyword macro).
#include "rws/frame/frame_ring.h"

#include <QCoreApplication>
#include <QTimer>

#include "clipboard.pb.h"
#include "common.pb.h"
#include "frame_transport.pb.h"
#include "worker_control.pb.h"

#include "rws/base/ids.h"
#include "rws/base/log.h"
#include "rws/input/keymap.h"
#include "rws/ipc/auth.h"
#include "rws/ipc/client.h"
#include "rws/rdp/engine.h"
#include "rws/rdp/logic.h"

using namespace rws;
namespace pb = rws::v1;
using rdp::RdpEngine;

namespace {
constexpr const char* kLog = "rdp.worker";
constexpr auto kCredentialTimeout = std::chrono::seconds(120);
constexpr auto kCertificateTimeout = std::chrono::seconds(120);
constexpr const char* kWorkerVersion = "0.1.0";

template <typename F>
void toMain(F&& f) {
    QMetaObject::invokeMethod(QCoreApplication::instance(), std::forward<F>(f), Qt::QueuedConnection);
}

// One pending question from the engine thread to core, answered on the Qt thread.
template <typename T>
class Waiter {
public:
    std::uint64_t arm() {
        std::lock_guard lk(m_);
        value_.reset();
        id_ = ++next_;
        return id_;
    }
    std::optional<T> wait(std::chrono::seconds timeout) {  // engine thread; bounded
        std::unique_lock lk(m_);
        cv_.wait_for(lk, timeout, [&] { return value_.has_value() || cancelled_; });
        id_ = 0;
        return std::exchange(value_, std::nullopt);
    }
    bool answer(std::uint64_t id, T v) {  // Qt thread
        std::lock_guard lk(m_);
        if (id == 0 || id != id_) return false;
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
    bool cancelled_ = false;
};

struct SurfaceEvent {  // engine thread -> Qt thread
    std::string name;
    std::uint32_t width = 0, height = 0, stride = 0, buffers = 0;
    std::uint64_t bytes = 0, generation = 0, destroyedGeneration = 0;
};

class Worker;

// IFrameSink writing into the shared-memory ring (engine thread only, except counters).
class RingSink : public rdp::IFrameSink {
public:
    RingSink(Worker& w, SessionId session) : worker_(w), session_(session) {}
    Result<rdp::FrameBuffer> resize(std::uint32_t w, std::uint32_t h, rdp::PixelFormat) override;
    rdp::FrameBuffer beginFrame() override;
    void damage(const rdp::Rect& r) override {
        if (rects_.size() < frame::kMaxDirtyRects)
            rects_.push_back(frame::Rect{static_cast<std::uint32_t>(r.x), static_cast<std::uint32_t>(r.y),
                                         static_cast<std::uint32_t>(r.w), static_cast<std::uint32_t>(r.h)});
        else overflow_ = true;
    }
    void frameComplete(const rdp::FrameInfo&) override;
    void desktopResized(std::uint32_t w, std::uint32_t h) override;
    void destroySurface();  // Qt thread, only after the engine thread has been joined

    std::atomic<std::uint64_t> published{0}, dropped{0};
    std::atomic<std::uint64_t> generation{0};

private:
    Worker& worker_;
    SessionId session_;
    std::optional<frame::FrameRingWriter> writer_;
    std::vector<std::uint8_t> staging_;  // only used as the "resize() buffer"; pixels go to ring slots
    std::vector<frame::Rect> rects_;
    bool overflow_ = false, begun_ = false;
    rdp::FrameBuffer current_{};
    std::uint64_t droppedBase_ = 0;
};

class Worker {
public:
    Worker(SessionId session, QString socketPath, std::string token)
        : session_(session), client_(std::move(socketPath)), token_(std::move(token)), sink_(*this, session) {}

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
        QObject::connect(&client_, &ipc::Client::protocolError, qApp, [this](const QString&) { shutdown(4, "ipc protocol error", false); });
        pb::WorkerToCore m;
        auto* h = m.mutable_hello();
        h->set_schema_version(ipc::kSchemaVersion);
        h->set_min_schema_version(ipc::kMinSchemaVersion);
        h->set_session_id(session_.value.toBytes());
        h->set_token(token_);
        h->set_protocol(pb::PROTOCOL_RDP);
        h->set_worker_version(kWorkerVersion);
        h->set_pid(static_cast<std::uint32_t>(getpid()));
        send(m);
        wipe(token_);
        metricsTimer_.setInterval(1000);
        QObject::connect(&metricsTimer_, &QTimer::timeout, qApp, [this] { sendMetrics(); });
        QTimer::singleShot(10000, qApp, [this] { if (!helloAccepted_) shutdown(5, "no hello reply", false); });
        return QCoreApplication::exec();
    }

    // ---- called from the engine thread (thread-safe: only queue to Qt thread) ----
    void postSurface(SurfaceEvent e) { toMain([this, e = std::move(e)] { onSurface(e); }); }
    void postFrame(std::uint64_t gen, std::uint64_t seq, std::vector<frame::Rect> rects, bool full) {
        {
            std::lock_guard lk(frameMu_);
            if (framePending_) {  // coalesce: latest wins, damage unknown => full
                pendingSeq_ = seq; pendingGen_ = gen; pendingFull_ = true; pendingRects_.clear();
                return;
            }
            framePending_ = true; pendingSeq_ = seq; pendingGen_ = gen; pendingFull_ = full; pendingRects_ = std::move(rects);
        }
        toMain([this] { flushFrame(); });
    }
    void postResized(std::uint32_t w, std::uint32_t h) {
        toMain([this, w, h] {
            pb::WorkerToCore m;
            auto* r = m.mutable_remote_desktop_resized();
            r->set_surface_id(surfaceId_.value.toBytes());
            r->set_width(w);
            r->set_height(h);
            send(m);
        });
    }

private:
    static void wipe(std::string& s) {
        volatile char* v = s.data();
        for (std::size_t i = 0; i < s.size(); ++i) v[i] = 0;
        s.clear();
    }
    static std::uint64_t nowNs() { return frame::monotonicNowNs(); }

    void send(pb::WorkerToCore& m) {
        m.set_schema_version(ipc::kSchemaVersion);
        m.set_session_id(session_.value.toBytes());
        m.set_sequence(++sequence_);
        m.set_monotonic_time_ns(nowNs());
        (void)client_.send(m);
    }
    static pb::ErrorCode toPb(ErrorCode c) {
        switch (c) {
            case ErrorCode::Unknown: return pb::ERROR_CODE_UNKNOWN;
            case ErrorCode::InvalidArgument: return pb::ERROR_CODE_INVALID_ARGUMENT;
            case ErrorCode::NotFound: return pb::ERROR_CODE_NOT_FOUND;
            case ErrorCode::AlreadyExists: return pb::ERROR_CODE_ALREADY_EXISTS;
            case ErrorCode::PermissionDenied: return pb::ERROR_CODE_PERMISSION_DENIED;
            case ErrorCode::Unauthenticated: return pb::ERROR_CODE_UNAUTHENTICATED;
            case ErrorCode::IdentityMismatch: return pb::ERROR_CODE_IDENTITY_MISMATCH;
            case ErrorCode::Unsupported: return pb::ERROR_CODE_UNSUPPORTED;
            case ErrorCode::Unavailable: return pb::ERROR_CODE_UNAVAILABLE;
            case ErrorCode::Timeout: return pb::ERROR_CODE_TIMEOUT;
            case ErrorCode::ProtocolError: return pb::ERROR_CODE_PROTOCOL_ERROR;
            case ErrorCode::ResourceExhausted: return pb::ERROR_CODE_RESOURCE_EXHAUSTED;
            case ErrorCode::IoError: return pb::ERROR_CODE_IO_ERROR;
            case ErrorCode::Internal: return pb::ERROR_CODE_INTERNAL;
            case ErrorCode::Cancelled: return pb::ERROR_CODE_CANCELLED;
            case ErrorCode::Locked: return pb::ERROR_CODE_LOCKED;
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
            if (c.hello_reply().max_message_bytes()) client_.setMaxMessageBytes(c.hello_reply().max_message_bytes());
            pb::WorkerToCore m;
            auto* r = m.mutable_worker_ready();
            r->set_protocol(pb::PROTOCOL_RDP);
            r->set_worker_version(kWorkerVersion);
            r->set_engine_version("FreeRDP " + RdpEngine::freerdpVersion());
            send(m);
            sendState(pb::WORKER_CONNECTION_STATE_IDLE);
            metricsTimer_.start();
            return;
        }
        switch (c.command_case()) {
            case pb::CoreToWorker::kConnect: onConnect(c.connect()); break;
            case pb::CoreToWorker::kProvideCredential: onCredential(*c.mutable_provide_credential()); break;
            case pb::CoreToWorker::kCertificateDecision: {
                const auto& d = c.certificate_decision();
                certWaiter_.answer(d.request_id(), std::pair<bool, std::string>{d.accept(), d.fingerprint_sha256()});
                break;
            }
            case pb::CoreToWorker::kDisconnect: stopEngine(true); break;
            case pb::CoreToWorker::kSetVisibility: onVisibility(c.set_visibility().tier()); break;
            case pb::CoreToWorker::kRequestResolution: {
                const auto& d = c.request_resolution().display();
                if (engine_) {
                    auto st = engine_->requestResize(d.width(), d.height(), d.scale_percent() ? d.scale_percent() : 100, true);
                    if (!st) log::info(kLog, "worker.resize_not_applied", {{"code", toString(st.error().code)}, {"reason", st.error().message}});
                }
                break;
            }
            case pb::CoreToWorker::kRequestFullRefresh: if (engine_) (void)engine_->requestRefresh(); break;
            case pb::CoreToWorker::kReleaseAllInput: releaseAll(); break;
            case pb::CoreToWorker::kSendSpecialKey: onSpecialKey(c.send_special_key().key()); break;
            case pb::CoreToWorker::kSetClipboardPolicy: clipPolicy_ = c.set_clipboard_policy().policy(); break;
            case pb::CoreToWorker::kOfferClipboard: onCoreOffer(c.offer_clipboard()); break;
            case pb::CoreToWorker::kClipboardData: onCoreClipboardData(c.clipboard_data()); break;
            case pb::CoreToWorker::kClipboardRequest: onCoreClipboardRequest(c.clipboard_request()); break;
            case pb::CoreToWorker::kSetAudioPolicy: break;  // audio not implemented (capability false)
            case pb::CoreToWorker::kShutdown: shutdown(0, "shutdown requested", true); break;
            case pb::CoreToWorker::kInput: onInput(c.input()); break;
            case pb::CoreToWorker::kWindowCommand: break;   // seamless windows not supported by this worker
            default: break;
        }
    }

    void onConnect(const pb::Connect& c) {
        stopEngine(false);
        rdp::RdpConnectParams p;
        p.host = c.host();
        p.port = static_cast<std::uint16_t>(c.port() ? std::min<std::uint32_t>(c.port(), 65535) : 3389);
        p.username = c.username();
        p.domain = c.domain();
        if (c.display().width()) p.width = c.display().width();
        if (c.display().height()) p.height = c.display().height();
        if (c.display().scale_percent()) p.scalePercent = c.display().scale_percent();
        if (c.display().color_depth()) p.colorDepth = c.display().color_depth();
        p.multiMonitor = c.display().monitors_size() > 1;
        p.security = c.security().require_nla() ? rdp::SecurityPolicy::NlaRequired : rdp::SecurityPolicy::NlaOrTls;
        if (auto it = c.protocol_options().find("rdp.security"); it != c.protocol_options().end()) {
            if (it->second == "nla") p.security = rdp::SecurityPolicy::NlaRequired;
            else if (it->second == "tls") {
                if (c.security().require_nla())
                    log::warn(kLog, "worker.option_ignored", {{"option", "rdp.security=tls"}, {"reason", "profile requires NLA"}});
                else p.security = rdp::SecurityPolicy::TlsOnly;
            }
        }
        p.pinnedCertSha256 = c.security().pinned_fingerprint_sha256();
        p.gatewayHost = c.gateway_host();
        if (c.connect_timeout_ms()) p.connectTimeoutMs = c.connect_timeout_ms();
        clipPolicy_ = c.clipboard_policy();
        p.clipboardText = clipPolicy_.direction() != pb::CLIPBOARD_DIRECTION_DISABLED;
        if (clipPolicy_.max_bytes()) p.clipboardCapBytes = std::min<std::uint64_t>(clipPolicy_.max_bytes(), rdp::kDefaultClipboardCapBytes);
        p.audioPlayback = false;
        securityLevel_ = c.security().level();
        viewOnly_ = c.view_only();
        wantHidden_ = c.initial_visibility() == pb::VISIBILITY_TIER_HIDDEN_PERSISTENT ||
                      c.initial_visibility() == pb::VISIBILITY_TIER_SHIELDED;
        suppressed_ = false;
        publishedAtConnect_ = sink_.published.load();
        usernameHint_ = c.username();
        if (c.seamless_windows()) log::info(kLog, "worker.seamless_unsupported");

        credWaiter_.cancel(false);
        certWaiter_.cancel(false);
        engine_ = std::make_unique<RdpEngine>(sink_, makeCallbacks());
        if (auto st = engine_->start(p); !st) {
            engine_.reset();
            sendState(pb::WORKER_CONNECTION_STATE_FAILED, st.error(), false);
        }
    }

    rdp::RdpCallbacks makeCallbacks() {
        rdp::RdpCallbacks cb;
        const std::uint64_t epoch = ++engineEpoch_;
        cb.onState = [this, epoch](rdp::ConnectionState s, const std::optional<rdp::RdpError>& e) {
            toMain([this, epoch, s, e] { if (epoch == engineEpoch_) onEngineState(s, e); });
        };
        cb.onCredentials = [this](const rdp::CredentialRequest& r) -> std::optional<rdp::Credentials> {
            const std::uint64_t id = credWaiter_.arm();
            toMain([this, id, r] {
                sendState(pb::WORKER_CONNECTION_STATE_AUTHENTICATING);
                pb::WorkerToCore m;
                auto* a = m.mutable_authentication_requested();
                a->set_request_id(id);
                a->set_kind(pb::CREDENTIAL_KIND_PASSWORD);
                a->set_username_hint(r.usernameHint.empty() ? usernameHint_ : r.usernameHint);
                a->set_domain_hint(r.domainHint);
                send(m);
            });
            return credWaiter_.wait(kCredentialTimeout);  // nullopt on timeout/cancel => Cancelled
        };
        cb.onCertificate = [this](const rdp::CertificateInfo& info) {
            // No pin from core => first-use unknown identity: always ask core (the only pin authority),
            // except when the profile demands a pre-verified identity.
            const bool needDecision = info.pin == rdp::PinStatus::NoPin &&
                                      securityLevel_ != pb::SECURITY_LEVEL_REQUIRE_VERIFIED;
            const std::uint64_t id = needDecision ? certWaiter_.arm() : 0;
            toMain([this, id, info] {
                sendState(pb::WORKER_CONNECTION_STATE_NEGOTIATING_SECURITY);
                pb::WorkerToCore m;
                auto* p = m.mutable_peer_identity_observed();
                p->set_request_id(id);
                p->mutable_identity()->set_fingerprint_sha256(info.fingerprintSha256);
                p->mutable_identity()->set_subject(info.subject.substr(0, 512));
                p->mutable_identity()->set_issuer(info.issuer.substr(0, 512));
                p->mutable_identity()->set_encrypted_transport(true);
                p->mutable_identity()->set_chain_trusted(false);  // chain is not evaluated: pin/TOFU only
                p->set_matches_pinned(info.pin == rdp::PinStatus::Match);
                p->set_changed_from_pinned(info.pin == rdp::PinStatus::Mismatch);
                send(m);
            });
            if (!needDecision) return rdp::CertDecision::Reject;  // Match is accepted by the engine regardless
            auto d = certWaiter_.wait(kCertificateTimeout);
            if (d && d->first && rdp::checkPin(d->second, info.fingerprintSha256) == rdp::PinStatus::Match)
                return rdp::CertDecision::AcceptOnce;
            return rdp::CertDecision::Reject;
        };
        cb.onCapabilities = [this, epoch](const rdp::RdpCapabilities& c) {
            toMain([this, epoch, c] { if (epoch == engineEpoch_) sendCapabilities(c); });
        };
        cb.onPointerShape = [this](const rdp::PointerShape& s) {
            if (s.width == 0 || s.height == 0 || s.width > 256 || s.height > 256) return;
            std::string bgra(s.bgra.begin(), s.bgra.end());
            for (std::size_t i = 0; i + 3 < bgra.size(); i += 4) {  // premultiply (CursorShape contract)
                const unsigned a = static_cast<std::uint8_t>(bgra[i + 3]);
                for (int k = 0; k < 3; ++k)
                    bgra[i + k] = static_cast<char>((static_cast<std::uint8_t>(bgra[i + k]) * a + 127) / 255);
            }
            toMain([this, s, bgra = std::move(bgra)]() mutable {
                pb::WorkerToCore m;
                auto* c = m.mutable_cursor_changed();
                c->set_surface_id(surfaceId_.value.toBytes());
                auto* sh = c->mutable_shape();
                sh->set_width(s.width);
                sh->set_height(s.height);
                sh->set_hotspot_x(s.hotX);
                sh->set_hotspot_y(s.hotY);
                sh->set_bgra(std::move(bgra));
                send(m);
            });
        };
        cb.onPointerMode = [this](rdp::PointerMode mode) {
            toMain([this, mode] {
                pb::WorkerToCore m;
                auto* c = m.mutable_cursor_changed();
                c->set_surface_id(surfaceId_.value.toBytes());
                if (mode == rdp::PointerMode::Hidden) c->set_hidden(true);
                else c->set_system_default(true);
                send(m);
            });
        };
        cb.onPointerPosition = [this](std::uint32_t x, std::uint32_t y) {
            toMain([this, x, y] {
                pb::WorkerToCore m;
                auto* c = m.mutable_cursor_changed();
                c->set_surface_id(surfaceId_.value.toBytes());
                c->set_warp(true);
                c->mutable_position()->set_x(static_cast<std::int32_t>(x));
                c->mutable_position()->set_y(static_cast<std::int32_t>(y));
                send(m);
            });
        };
        cb.onRemoteClipboardText = [this](std::string text) {
            toMain([this, text = std::move(text)]() mutable { onRemoteClipboard(std::move(text)); });
        };
        return cb;
    }

    void onCredential(pb::ProvideCredential& c) {
        if (c.secret_case() == pb::ProvideCredential::kInlineSecret) {
            rdp::Credentials cr;
            cr.username = c.username().empty() ? usernameHint_ : c.username();
            cr.domain = c.domain();
            std::string* secret = c.mutable_inline_secret();  // in-place access: no intermediate copy
            cr.password = rdp::SecureString(std::string_view(*secret));
            wipe(*secret);  // zeroise the protobuf-owned bytes before the message is destroyed
            credWaiter_.answer(c.request_id(), std::move(cr));
        } else {
            if (c.secret_case() == pb::ProvideCredential::kCredentialFdPassed)
                log::warn(kLog, "worker.credential_fd_unsupported");
            credWaiter_.cancel();        // wake the engine: no credential => Cancelled
            credWaiter_.cancel(false);
        }
    }

    void onEngineState(rdp::ConnectionState s, const std::optional<rdp::RdpError>& e) {
        switch (s) {
            case rdp::ConnectionState::Connecting: sendState(pb::WORKER_CONNECTION_STATE_CONNECTING); break;
            case rdp::ConnectionState::Connected:
                sendState(pb::WORKER_CONNECTION_STATE_CONNECTED);
                applyVisibility(false);
                break;
            case rdp::ConnectionState::Disconnecting: sendState(pb::WORKER_CONNECTION_STATE_DISCONNECTING); break;
            case rdp::ConnectionState::Disconnected: {
                engine_.reset();  // joins the (finished) engine thread
                destroySurfaceAndAnnounce();
                heldButtons_ = 0;
                if (e) {
                    const bool retry = e->kind == rdp::RdpErrorKind::Network || e->kind == rdp::RdpErrorKind::Timeout ||
                                       e->kind == rdp::RdpErrorKind::ServerDisconnect;
                    if (e->error.code == ErrorCode::ProtocolError || e->error.code == ErrorCode::ResourceExhausted) {
                        pb::WorkerToCore m;
                        auto* f = m.mutable_fatal_protocol_error();
                        f->mutable_error()->set_code(toPb(e->error.code));
                        f->mutable_error()->set_message(e->error.message);
                        f->set_hostile_input_suspected(e->error.code == ErrorCode::ResourceExhausted);
                        send(m);
                    }
                    sendState(pb::WORKER_CONNECTION_STATE_FAILED, e->error, retry, rdp::toString(e->kind));
                } else {
                    sendState(pb::WORKER_CONNECTION_STATE_DISCONNECTED);
                }
                break;
            }
            default: break;
        }
    }

    void stopEngine(bool announce) {
        if (!engine_) return;
        ++engineEpoch_;  // drop queued callbacks of the old engine
        credWaiter_.cancel();
        certWaiter_.cancel();
        (void)engine_->releaseAllKeys();
        if (announce) sendState(pb::WORKER_CONNECTION_STATE_DISCONNECTING);
        engine_.reset();
        credWaiter_.cancel(false);
        certWaiter_.cancel(false);
        destroySurfaceAndAnnounce();
        heldButtons_ = 0;
        if (announce) sendState(pb::WORKER_CONNECTION_STATE_DISCONNECTED);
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

    void sendCapabilities(const rdp::RdpCapabilities& c) {
        caps_ = c;
        pb::WorkerToCore m;
        auto* k = m.mutable_capabilities_changed()->mutable_capabilities();
        k->set_session_id(session_.value.toBytes());
        k->set_protocol(pb::PROTOCOL_RDP);
        k->set_mode(pb::SESSION_MODE_SESSION);
        k->mutable_video()->set_dynamic_resolution(c.dynamicResolution);
        k->mutable_video()->set_multi_monitor(false);
        k->mutable_video()->set_remote_cursor(true);
        k->mutable_video()->set_relative_pointer(c.relativeMouse);
        k->mutable_video()->set_max_width(rdp::kMaxDesktopDim);
        k->mutable_video()->set_max_height(rdp::kMaxDesktopDim);
        k->mutable_input()->set_unicode_text(c.unicodeInput);
        k->mutable_input()->set_physical_scancodes(true);
        k->mutable_input()->set_secure_attention_sequence(pb::SECURE_ATTENTION_SUPPORT_NATIVE);
        k->mutable_clipboard()->set_text(c.clipboardText);
        k->mutable_audio()->set_playback(false);
        k->mutable_audio()->set_capture(false);
        k->mutable_session()->set_suppress_output(c.suppressOutput);
        k->mutable_identity()->set_encrypted_transport(c.securityProtocol != "rdp");
        k->mutable_identity()->set_peer_verified(true);  // connected => pin matched or TOFU accepted by core
        k->set_seamless_windows(false);
        send(m);
    }

    // ---- frames ----
    void onSurface(const SurfaceEvent& e) {
        pb::WorkerToCore m;
        auto* s = m.mutable_frame_surface_created();
        s->set_surface_id(surfaceId_.value.toBytes());
        s->set_shm_name(e.name);
        s->set_width(e.width);
        s->set_height(e.height);
        s->set_stride(e.stride);
        s->set_pixel_format(pb::PIXEL_FORMAT_BGRX8888);
        s->set_buffer_count(e.buffers);
        s->set_shm_size_bytes(e.bytes);
        s->set_generation(e.generation);
        send(m);
        if (e.destroyedGeneration) {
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
            if (pendingGen_ != announcedGeneration_) return;  // stale (surface replaced/destroyed)
            f->set_frame_sequence(pendingSeq_);
            f->set_generation(pendingGen_);
            const bool first = firstFrameGeneration_ != pendingGen_;
            firstFrameGeneration_ = pendingGen_;
            f->set_full(pendingFull_ || first);
            if (!first) for (const auto& r : pendingRects_) {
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
        if (wantHidden_ && !suppressed_) applyVisibility(false);  // deferred suppression after the first frame
    }

    // ---- input ----
    bool inputAllowed() const { return engine_ && !viewOnly_ && engine_->state() == rdp::ConnectionState::Connected; }
    void onInput(const pb::InputEnvelope& in) {
        if (in.has_release_all()) { releaseAll(); return; }
        if (!inputAllowed()) return;
        if (in.has_keyboard()) {
            const auto& k = in.keyboard();
            if (k.physical_usage() != 0 && k.preference() != pb::INPUT_ENCODING_PREFERENCE_UNICODE) {
                // Accept both a bare page-0x07 usage id and the page-qualified form used by rws::input.
                const input::Usage usage = k.physical_usage() < 0x10000u ? (0x00070000u | k.physical_usage()) : k.physical_usage();
                if (auto sc = input::usageToRdpScancode(usage); sc && !sc->extended1) {
                    (void)engine_->sendKey(sc->code, sc->extended, k.pressed());
                    return;
                }
            }
            if (const std::uint32_t u = k.unicode_scalar(); u != 0 && u <= 0x10FFFF && !(u >= 0xD800 && u <= 0xDFFF)) {
                if (u >= 0x10000) {
                    (void)engine_->sendUnicode(static_cast<char16_t>(0xD800 + ((u - 0x10000) >> 10)), k.pressed());
                    (void)engine_->sendUnicode(static_cast<char16_t>(0xDC00 + ((u - 0x10000) & 0x3FF)), k.pressed());
                } else {
                    (void)engine_->sendUnicode(static_cast<char16_t>(u), k.pressed());
                }
            }
        } else if (in.has_pointer()) {
            const auto& p = in.pointer();
            const auto x = static_cast<std::uint16_t>(std::clamp(p.x(), 0, 65535));
            const auto y = static_cast<std::uint16_t>(std::clamp(p.y(), 0, 65535));
            if (p.relative()) {
                (void)engine_->sendRelativeMouse(static_cast<std::int16_t>(std::clamp(p.dx(), -32768, 32767)),
                                                 static_cast<std::int16_t>(std::clamp(p.dy(), -32768, 32767)));
            } else {
                (void)engine_->sendMouseMove(x, y);
                lastX_ = x; lastY_ = y;
            }
            const std::uint32_t changed = (p.buttons() ^ heldButtons_) & 0x1F;
            static constexpr std::pair<std::uint32_t, rdp::MouseButton> kMap[] = {
                {pb::POINTER_BUTTON_MASK_LEFT, rdp::MouseButton::Left}, {pb::POINTER_BUTTON_MASK_RIGHT, rdp::MouseButton::Right},
                {pb::POINTER_BUTTON_MASK_MIDDLE, rdp::MouseButton::Middle}, {pb::POINTER_BUTTON_MASK_BACK, rdp::MouseButton::X1},
                {pb::POINTER_BUTTON_MASK_FORWARD, rdp::MouseButton::X2}};
            for (const auto& [bit, btn] : kMap)
                if (changed & bit) (void)engine_->sendMouseButton(btn, (p.buttons() & bit) != 0, lastX_, lastY_);
            heldButtons_ = p.buttons() & 0x1F;
            if (p.wheel_delta_y()) (void)engine_->sendWheel(p.wheel_delta_y(), false, lastX_, lastY_);
            if (p.wheel_delta_x()) (void)engine_->sendWheel(p.wheel_delta_x(), true, lastX_, lastY_);
        }
    }
    void releaseAll() {
        if (!engine_) return;
        (void)engine_->releaseAllKeys();
        static constexpr std::pair<std::uint32_t, rdp::MouseButton> kMap[] = {
            {1, rdp::MouseButton::Left}, {2, rdp::MouseButton::Right}, {4, rdp::MouseButton::Middle},
            {8, rdp::MouseButton::X1}, {16, rdp::MouseButton::X2}};
        for (const auto& [bit, btn] : kMap)
            if (heldButtons_ & bit) (void)engine_->sendMouseButton(btn, false, lastX_, lastY_);
        heldButtons_ = 0;
    }
    void tap(std::initializer_list<std::pair<std::uint8_t, bool>> keys) {
        for (auto it = keys.begin(); it != keys.end(); ++it) (void)engine_->sendKey(it->first, it->second, true);
        for (auto it = std::rbegin(keys); it != std::rend(keys); ++it) (void)engine_->sendKey(it->first, it->second, false);
    }
    void onSpecialKey(pb::SpecialKey k) {
        if (!inputAllowed()) return;
        switch (k) {
            case pb::SPECIAL_KEY_SECURE_ATTENTION: (void)engine_->sendCtrlAltDel(); break;
            case pb::SPECIAL_KEY_SUPER: tap({{0x5B, true}}); break;
            case pb::SPECIAL_KEY_ALT_TAB: tap({{0x38, false}, {0x0F, false}}); break;
            case pb::SPECIAL_KEY_ALT_F4: tap({{0x38, false}, {0x3E, false}}); break;
            case pb::SPECIAL_KEY_PRINT_SCREEN: tap({{0x37, true}}); break;
            case pb::SPECIAL_KEY_CTRL_ESC: tap({{0x1D, false}, {0x01, false}}); break;
            case pb::SPECIAL_KEY_LOCK_SCREEN: tap({{0x5B, true}, {0x26, false}}); break;
            default: break;
        }
    }
    // Only Hidden/Shielded suppress output; every other tier (incl. unspecified) is output-enabled.
    // Suppression is deferred until the first frame of this connection has been published, so a
    // surface always carries an initial full frame; returning to an enabled tier un-suppresses and
    // requests a full refresh.
    void onVisibility(pb::VisibilityTier tier) {
        wantHidden_ = tier == pb::VISIBILITY_TIER_HIDDEN_PERSISTENT || tier == pb::VISIBILITY_TIER_SHIELDED;
        applyVisibility(true);
    }
    void applyVisibility(bool tierChanged) {
        if (!engine_ || engine_->state() != rdp::ConnectionState::Connected) return;
        const bool haveFrame = sink_.published.load() > publishedAtConnect_;
        if (wantHidden_) {
            if (!suppressed_ && haveFrame && engine_->setOutputSuppressed(true)) suppressed_ = true;
        } else {
            if (suppressed_) {
                (void)engine_->setOutputSuppressed(false);
                suppressed_ = false;
                (void)engine_->requestRefresh();
            } else if (tierChanged && !haveFrame) {
                (void)engine_->requestRefresh();
            }
        }
    }

    // ---- clipboard (text; contents never logged) ----
    bool clipToRemote() const {
        return clipPolicy_.direction() == pb::CLIPBOARD_DIRECTION_TO_REMOTE || clipPolicy_.direction() == pb::CLIPBOARD_DIRECTION_BIDIRECTIONAL;
    }
    bool clipFromRemote() const {
        return clipPolicy_.direction() == pb::CLIPBOARD_DIRECTION_FROM_REMOTE || clipPolicy_.direction() == pb::CLIPBOARD_DIRECTION_BIDIRECTIONAL;
    }
    void onRemoteClipboard(std::string text) {
        if (!clipFromRemote()) return;
        wipe(remoteClip_);
        remoteClip_ = std::move(text);
        char id[16] = {};
        if (getrandom(id, sizeof id, 0) != sizeof id) return;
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
        if (!clipFromRemote()) {
            d->mutable_error()->set_code(pb::ERROR_CODE_PERMISSION_DENIED);
        } else if (r.offer_id() != remoteOfferId_ || r.format() != pb::CLIPBOARD_FORMAT_TEXT_UTF8) {
            d->mutable_error()->set_code(pb::ERROR_CODE_NOT_FOUND);
        } else if (r.max_bytes() && remoteClip_.size() > r.max_bytes()) {
            d->mutable_error()->set_code(pb::ERROR_CODE_RESOURCE_EXHAUSTED);
        } else {
            d->set_data(remoteClip_);
        }
        send(m);
    }
    void onCoreOffer(const pb::ClipboardOffer& o) {
        if (!clipToRemote() || !engine_) return;
        bool text = false;
        for (const auto& f : o.formats()) text = text || f.format() == pb::CLIPBOARD_FORMAT_TEXT_UTF8;
        if (!text) { (void)engine_->clearClipboard(); return; }
        coreOfferId_ = o.offer_id();
        pb::WorkerToCore m;
        auto* r = m.mutable_clipboard_request();
        r->set_offer_id(coreOfferId_);
        r->set_format(pb::CLIPBOARD_FORMAT_TEXT_UTF8);
        r->set_max_bytes(clipPolicy_.max_bytes() ? clipPolicy_.max_bytes() : rdp::kDefaultClipboardCapBytes);
        send(m);
    }
    void onCoreClipboardData(const pb::ClipboardData& d) {
        if (!clipToRemote() || !engine_ || d.offer_id() != coreOfferId_ || d.has_error()) return;
        if (auto st = engine_->setClipboardText(d.data()); !st)
            log::info(kLog, "worker.clipboard_not_set", {{"code", toString(st.error().code)}});
    }

    void sendMetrics() {
        pb::WorkerToCore m;
        auto* x = m.mutable_metrics_updated();
        const std::uint64_t published = sink_.published.load();
        if (engine_) {
            const auto mt = engine_->metrics();
            x->set_frames_decoded(mt.frames);
            if (mt.droppedRects != lastDroppedRects_) {
                lastDroppedRects_ = mt.droppedRects;
                log::warn(kLog, "worker.paint_rects_dropped", {{"total", mt.droppedRects}, {"frames", mt.frames}});
            }
            if (mt.bytesIn) x->set_bytes_received(*mt.bytesIn);
            if (mt.bytesOut) x->set_bytes_sent(*mt.bytesOut);
        }
        x->set_frames_published(published);
        x->set_frames_dropped(sink_.dropped.load());
        x->set_current_fps_x10(static_cast<std::uint32_t>(std::min<std::uint64_t>((published - lastPublished_) * 10, 100000)));
        lastPublished_ = published;
        if (std::ifstream f("/proc/self/statm"); f) {
            std::uint64_t size = 0, rss = 0;
            f >> size >> rss;
            x->set_rss_bytes(rss * static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE)));
        }
        send(m);
    }

    void shutdown(int code, const char* reason, bool notify) {
        if (exiting_) return;
        exiting_ = true;
        metricsTimer_.stop();
        ++engineEpoch_;
        credWaiter_.cancel();
        certWaiter_.cancel();
        if (engine_) {
            (void)engine_->releaseAllKeys();
            engine_.reset();
        }
        sink_.destroySurface();
        wipe(remoteClip_);
        if (notify && client_.isConnected()) {
            pb::WorkerToCore m;
            m.mutable_worker_exiting()->set_exit_code(code);
            m.mutable_worker_exiting()->set_reason(reason);
            send(m);
            if (auto* c = client_.connection()) c->flush(500);
        }
        log::info(kLog, "worker.exiting", {{"code", code}, {"reason", reason}});
        QCoreApplication::exit(code);
    }

    SessionId session_;
    SurfaceId surfaceId_ = SurfaceId::generate();
    ipc::Client client_;
    std::string token_;
    RingSink sink_;
    std::unique_ptr<RdpEngine> engine_;
    std::atomic<std::uint64_t> engineEpoch_{0};
    Waiter<rdp::Credentials> credWaiter_;
    Waiter<std::pair<bool, std::string>> certWaiter_;
    QTimer metricsTimer_;
    std::uint64_t lastDroppedRects_ = 0, firstFrameGeneration_ = 0;
    std::uint64_t sequence_ = 0, lastPublished_ = 0, announcedGeneration_ = 0;
    bool helloAccepted_ = false, exiting_ = false, viewOnly_ = false, suppressed_ = false;
    std::atomic<int> securityLevel_{pb::SECURITY_LEVEL_UNSPECIFIED};
    bool wantHidden_ = false;
    std::uint64_t publishedAtConnect_ = 0;
    pb::ClipboardPolicy clipPolicy_;
    std::string usernameHint_, remoteClip_, remoteOfferId_, coreOfferId_;
    rdp::RdpCapabilities caps_;
    std::uint32_t heldButtons_ = 0;
    std::uint16_t lastX_ = 0, lastY_ = 0;
    std::mutex frameMu_;
    bool framePending_ = false, pendingFull_ = false;
    std::uint64_t pendingSeq_ = 0, pendingGen_ = 0;
    std::vector<frame::Rect> pendingRects_;
};

Result<rdp::FrameBuffer> RingSink::resize(std::uint32_t w, std::uint32_t h, rdp::PixelFormat) {
    if (writer_ && writer_->width() == w && writer_->height() == h) {
        // Server re-announced the same desktop size (deactivate/reactivate): keep the ring; the
        // server repaints, so no new surface generation is needed.
        if (staging_.size() != static_cast<std::size_t>(w) * h * 4) staging_.assign(static_cast<std::size_t>(w) * h * 4, 0);
        return rdp::FrameBuffer{staging_.data(), w, h, w * 4};
    }
    const std::uint64_t gen = generation.load() + 1;
    auto created = frame::FrameRingWriter::create(frame::makeRingName(session_, gen), w, h, 3, frame::PixelFormat::Bgrx8888);
    if (!created) return std::unexpected(created.error());
    SurfaceEvent e;
    e.destroyedGeneration = writer_ ? generation.load() : 0;
    if (writer_) droppedBase_ += writer_->droppedFrames();
    writer_.emplace(std::move(*created));  // new ring exists before the old one is unlinked
    generation.store(gen);
    begun_ = false;
    rects_.clear();
    overflow_ = false;
    e.name = writer_->name();
    e.width = w;
    e.height = h;
    e.stride = writer_->stride();
    e.buffers = writer_->geometry().bufferCount;
    e.bytes = writer_->geometry().totalSize;
    e.generation = gen;
    worker_.postSurface(std::move(e));
    staging_.assign(static_cast<std::size_t>(w) * h * 4, 0);  // never painted in practice (beginFrame overrides)
    return rdp::FrameBuffer{staging_.data(), w, h, w * 4};
}

rdp::FrameBuffer RingSink::beginFrame() {
    if (!writer_) return {};
    if (!begun_) {
        auto span = writer_->beginFrame(frame::BeginMode::PreserveLatest);
        if (span.empty()) {
            log::warn(kLog, "worker.begin_frame_failed");
            return {};
        }
        current_ = rdp::FrameBuffer{reinterpret_cast<std::uint8_t*>(span.data()), writer_->width(), writer_->height(),
                                    writer_->stride()};
        begun_ = true;
    }
    return current_;
}

void RingSink::frameComplete(const rdp::FrameInfo&) {
    if (!writer_ || !begun_) return;
    const bool full = overflow_;
    const auto pub = writer_->publish(rects_, full);
    const bool ok = pub.has_value();
    if (!ok) log::warn(kLog, "worker.publish_failed", {{"code", toString(pub.error().code)}, {"reason", pub.error().message}});
    begun_ = false;
    if (ok) {
        published.fetch_add(1);
        dropped.store(droppedBase_ + writer_->droppedFrames());
        worker_.postFrame(generation.load(), writer_->publishedFrame(), std::move(rects_), full);
    }
    rects_.clear();
    overflow_ = false;
}

void RingSink::desktopResized(std::uint32_t w, std::uint32_t h) { worker_.postResized(w, h); }

void RingSink::destroySurface() {
    writer_.reset();
    begun_ = false;
    staging_.clear();
    staging_.shrink_to_fit();
}

}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    log::setProcessName("rws-rdp-worker");
    QString ipcPath;
    std::optional<SessionId> session;
    bool tokenStdin = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--session-id" && i + 1 < argc) session = SessionId::parse(argv[++i]);
        else if (a == "--ipc" && i + 1 < argc) ipcPath = QString::fromLocal8Bit(argv[++i]);
        else if (a == "--token-stdin") tokenStdin = true;
        else if (a == "--version") {
            std::printf("rws-rdp-worker %s (FreeRDP %s)\n", kWorkerVersion, RdpEngine::freerdpVersion().c_str());
            return 0;
        } else {
            std::fprintf(stderr, "usage: rws-rdp-worker --session-id <uuid> --ipc <socket-path> --token-stdin\n");
            return 2;
        }
    }
    if (!session || ipcPath.isEmpty() || !tokenStdin) {
        std::fprintf(stderr, "usage: rws-rdp-worker --session-id <uuid> --ipc <socket-path> --token-stdin\n");
        return 2;
    }
    std::string hex;
    std::getline(std::cin, hex);
    std::string token;
    auto nib = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    bool bad = hex.empty() || hex.size() % 2 != 0 || hex.size() > 512;
    for (std::size_t i = 0; !bad && i < hex.size(); i += 2) {
        const int hi = nib(hex[i]), lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) bad = true;
        else token.push_back(static_cast<char>(hi * 16 + lo));
    }
    {
        volatile char* v = hex.data();
        for (std::size_t i = 0; i < hex.size(); ++i) v[i] = 0;
    }
    if (bad) {
        std::fprintf(stderr, "rws-rdp-worker: invalid token on stdin\n");
        return 2;
    }
    Worker worker(*session, ipcPath, std::move(token));
    return worker.run();
}
