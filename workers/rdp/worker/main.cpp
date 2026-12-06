// remotewm-rdp-worker: one RDP session per process (design §20.2, §25; docs/protocol/worker-launch.md).
//   remotewm-rdp-worker --session-id <uuid> --ipc <socket-path> --token-stdin
//                  [--fd-rings | --legacy-shm] [--allow-inline-credentials | --forbid-inline-credentials]
// Frame rings: sealed memfd announced with the descriptor attached (fd mode) or a named POSIX shm
// ring (legacy mode). Credentials (session AND gateway): one-shot descriptor (always accepted) or,
// while the transition lasts, ProvideCredential.inline_secret. The two defaults are
// kFdRingsByDefault and kInlineCredentialsByDefault below (docs/protocol/fd-transport-migration.md).
// Threads: the Qt main thread owns IPC and all worker state; the engine thread only calls the
// RingSink and the RdpCallbacks below, which marshal to the Qt thread with queued invocations.
// The engine thread blocks on core only inside Waiter::wait (bounded).
// Audio: rdpsnd PCM -> rdp::AudioPlayer (bounded queue) -> its own thread -> PulseAudio/PipeWire-pulse;
// never the engine or Qt thread. The player's status callback is marshalled to the Qt thread.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>

// frame_ring.h has a member named `slots`: it must precede every Qt header (Qt keyword macro).
#include <QCoreApplication>
#include <QTimer>

#include "clipboard.pb.h"
#include "common.pb.h"
#include "file_clip_bridge.h"  // clipboard files, ADR 0012
#include "frame_transport.pb.h"
#include "remotewm/base/ids.h"
#include "remotewm/base/log.h"
#include "remotewm/base/net.h"
#include "remotewm/base/platform.h"
#include "remotewm/base/posix.h"
#include "remotewm/frame/frame_ring.h"
#include "remotewm/input/keymap.h"
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/client.h"
#include "remotewm/rdp/engine.h"
#include "remotewm/rdp/logic.h"
#include "remotewm/rdp/rail.h"
#include "remotewm/vault/credential_delivery.h"  // also brings vault::UniqueFd / SecureBuffer
#include "worker_control.pb.h"

using namespace remotewm;
namespace pb = remotewm::v1;
using rdp::RdpEngine;

namespace {
constexpr const char* kLog = "rdp.worker";
constexpr auto kCredentialTimeout = std::chrono::seconds(120);
constexpr auto kCertificateTimeout = std::chrono::seconds(120);
constexpr const char* kWorkerVersion = "0.1.0";

// ---- Transition switches: the integrator flips these two lines once core + shell are migrated. ----
// Frame rings as sealed memfds passed over IPC (security review 2026-12-05 finding 4). While false the
// worker publishes named POSIX shm rings unless started with --fd-rings or REMOTEWM_FD_RINGS=1.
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
    // Qt thread: the pending question `id` gets no answer (wait() returns nullopt right away). Sticky
    // until the waiter has seen it, unlike cancel()/cancel(false) in a row, which can lose the wake-up.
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

class Worker;

// IFrameSink writing into the shared-memory ring (engine thread only, except counters).
class RingSink : public rdp::IFrameSink {
public:
    RingSink(Worker& w, SessionId session, bool fdRings) : worker_(w), session_(session), fdRings_(fdRings) {}
    Result<rdp::FrameBuffer> resize(std::uint32_t w, std::uint32_t h, rdp::PixelFormat) override;
    rdp::FrameBuffer beginFrame() override;
    void damage(const rdp::Rect& r) override {
        if (rects_.size() < frame::kMaxDirtyRects)
            rects_.push_back(frame::Rect{static_cast<std::uint32_t>(r.x), static_cast<std::uint32_t>(r.y),
                                         static_cast<std::uint32_t>(r.w), static_cast<std::uint32_t>(r.h)});
        else
            overflow_ = true;
    }
    void frameComplete(const rdp::FrameInfo&) override;
    void desktopResized(std::uint32_t w, std::uint32_t h) override;
    void destroySurface();  // Qt thread, only after the engine thread has been joined
    // Qt thread: every generation up to this one is gone (its writer destroyed by destroySurface()).
    std::uint64_t destroyedThrough() const noexcept { return destroyedThrough_; }

    std::atomic<std::uint64_t> published{0}, dropped{0};
    std::atomic<std::uint64_t> generation{0};

private:
    Worker& worker_;
    SessionId session_;  // legacy ring names only
    const bool fdRings_;
    std::uint64_t destroyedThrough_ = 0;  // Qt thread only
    std::optional<frame::FrameRingWriter> writer_;
    std::vector<std::uint8_t> staging_;  // only used as the "resize() buffer"; pixels go to ring slots
    std::vector<frame::Rect> rects_;
    bool overflow_ = false, begun_ = false;
    rdp::FrameBuffer current_{};
    std::uint64_t droppedBase_ = 0;
};

class Worker {
public:
    Worker(SessionId session, QString socketPath, std::string token, WorkerOptions options)
        : session_(session),
          options_(options),
          client_(std::move(socketPath)),
          token_(std::move(token)),
          sink_(*this, session, options.fdRings) {
        // Without a compiled-in backend rdpsnd is never negotiated (capability stays false).
        if (rdp::pulseBackendBuilt())
            audio_ = std::make_unique<rdp::AudioPlayer>(
                rdp::makePulseBackendFactory("RemoteWM", "RDP session " + session.toString().substr(0, 8)),
                [this](const rdp::AudioStatus& st) { toMain([this, st] { onAudioStatus(st); }); });
    }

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
        h->set_protocol(pb::PROTOCOL_RDP);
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

    // ---- called from the engine thread (thread-safe: only queue to Qt thread) ----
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
    void postResized(std::uint32_t w, std::uint32_t h) {
        toMain([this, w, h] {
            pb::WorkerToCore m;
            auto* r = m.mutable_remote_desktop_resized();
            r->set_surface_id(surfaceId_.value.toBytes());
            r->set_width(w);
            r->set_height(h);
            // Monitor rects only when they describe this very size (the layout event follows otherwise).
            if (layout_.desktopWidth == w && layout_.desktopHeight == h)
                for (const auto& mon : layout_.monitors)
                    fillRect(*r->add_monitors(), mon.rect);
            send(m);
        });
    }

private:
    static void wipe(std::string& s) {
        volatile char* v = s.data();
        for (std::size_t i = 0; i < s.size(); ++i)
            v[i] = 0;
        s.clear();
    }
    static std::uint64_t nowNs() { return frame::monotonicNowNs(); }
    static void fillRect(pb::Rect& out, const rdp::Rect& r) {
        out.set_x(r.x);
        out.set_y(r.y);
        out.set_width(static_cast<std::uint32_t>(std::max(r.w, 0)));
        out.set_height(static_cast<std::uint32_t>(std::max(r.h, 0)));
    }

    void send(pb::WorkerToCore& m, std::span<const int> fds = {}) {
        m.set_schema_version(ipc::kSchemaVersion);
        m.set_session_id(session_.value.toBytes());
        m.set_sequence(++sequence_);
        m.set_monotonic_time_ns(nowNs());
        (void)(fds.empty() ? client_.send(m) : client_.sendWithFds(m, fds));  // sendWithFds duplicates the descriptors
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
        // Direct slot: the only place the message's descriptors can be claimed. Only ProvideCredential
        // uses them; on any other message they are closed when `fds` goes out of scope.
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
            if (c.hello_reply().max_message_bytes()) {
                client_.setMaxMessageBytes(c.hello_reply().max_message_bytes());
                ipcMaxBytes_ = c.hello_reply().max_message_bytes();
            }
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
                onVisibility(c.set_visibility().tier());
                break;
            case pb::CoreToWorker::kRequestResolution:
                onRequestResolution(c.request_resolution());
                break;
            case pb::CoreToWorker::kRequestFullRefresh:
                if (engine_)
                    (void)engine_->requestRefresh();
                break;
            case pb::CoreToWorker::kReleaseAllInput:
                releaseAll();
                break;
            case pb::CoreToWorker::kSendSpecialKey:
                onSpecialKey(c.send_special_key().key());
                break;
            case pb::CoreToWorker::kSetClipboardPolicy:
                onClipboardPolicy(c.set_clipboard_policy().policy());
                break;
            case pb::CoreToWorker::kOfferClipboard:
                onCoreOffer(c.offer_clipboard());
                break;
            case pb::CoreToWorker::kClipboardData:
                onCoreClipboardData(*c.mutable_clipboard_data());
                break;
            case pb::CoreToWorker::kClipboardRequest:
                onCoreClipboardRequest(c.clipboard_request());
                break;
            case pb::CoreToWorker::kSetAudioPolicy:
                audioPolicy_ = c.set_audio_policy().policy();
                applyAudioPolicy();
                break;
            case pb::CoreToWorker::kShutdown:
                shutdown(0, "shutdown requested", true);
                break;
            case pb::CoreToWorker::kInput:
                onInput(c.input());
                break;
            case pb::CoreToWorker::kWindowCommand:
                onWindowCommand(c.window_command());
                break;
            case pb::CoreToWorker::kLaunchRemoteApp:
                onLaunchRemoteApp(c.launch_remote_app());
                break;
            // clipboard files (ADR 0012): descriptors ride on FileClipboardFds
            case pb::CoreToWorker::kFileClipboardOffer:
                files_.onOffer(c.file_clipboard_offer());
                break;
            case pb::CoreToWorker::kFileClipboardFds:
                files_.onFds(c.file_clipboard_fds(), fds);
                break;
            case pb::CoreToWorker::kFileClipboardCancel:
                files_.onCancel(c.file_clipboard_cancel());
                break;
            case pb::CoreToWorker::kRemoteFileRead:
                files_.onRemoteRead(c.remote_file_read());
                break;
            case pb::CoreToWorker::kRemoteFileCancel:
                files_.onRemoteCancel(c.remote_file_cancel());
                break;
            default:
                break;
        }
    }

    void onConnect(const pb::Connect& c) {
        stopEngine(false);
        rdp::RdpConnectParams p;
        p.host = c.host();
        p.port = static_cast<std::uint16_t>(c.port() ? std::min<std::uint32_t>(c.port(), 65535) : 3389);
        p.username = c.username();
        p.domain = c.domain();
        if (c.display().width())
            p.width = c.display().width();
        if (c.display().height())
            p.height = c.display().height();
        if (c.display().scale_percent())
            p.scalePercent = c.display().scale_percent();
        if (c.display().color_depth())
            p.colorDepth = c.display().color_depth();
        // Multi-monitor (§25.5): explicit rects; a single rect is just the desktop size.
        if (auto mons = monitorsFrom(c.display()); !mons.empty())
            p.monitors = std::move(mons);
        p.security = c.security().require_nla() ? rdp::SecurityPolicy::NlaRequired : rdp::SecurityPolicy::NlaOrTls;
        if (auto it = c.protocol_options().find("rdp.security"); it != c.protocol_options().end()) {
            if (it->second == "nla")
                p.security = rdp::SecurityPolicy::NlaRequired;
            else if (it->second == "tls") {
                if (c.security().require_nla())
                    log::warn(kLog, "worker.option_ignored",
                              {{"option", "rdp.security=tls"}, {"reason", "profile requires NLA"}});
                else
                    p.security = rdp::SecurityPolicy::TlsOnly;
            }
        }
        p.pinnedCertSha256 = c.security().pinned_fingerprint_sha256();
        // RDP Gateway (UC-110): separate host, account, credential kind and certificate pin.
        p.gateway.host = c.gateway_host();
        if (!p.gateway.host.empty()) {
            p.gateway.port =
                static_cast<std::uint16_t>(c.gateway_port() ? std::min<std::uint32_t>(c.gateway_port(), 65535) : 443);
            p.gateway.username = c.gateway_username();
            p.gateway.domain = c.gateway_domain();
            p.gateway.pinnedCertSha256 = c.gateway_pinned_fingerprint_sha256();
        }
        gatewayUsernameHint_ = c.gateway_username();
        // File transfer (§16.6): one explicit broker directory, off unless core enables it.
        if (c.has_drive_redirection() && c.drive_redirection().enabled()) {
            p.drive.enabled = true;
            p.drive.path = c.drive_redirection().directory();
            p.drive.name = c.drive_redirection().name().empty() ? "RemoteWM" : c.drive_redirection().name();
            p.drive.readOnly = c.drive_redirection().read_only();
        }
        if (c.connect_timeout_ms())
            p.connectTimeoutMs = c.connect_timeout_ms();
        clipPolicy_ = c.clipboard_policy();
        p.clipboardText = clipPolicy_.direction() != pb::CLIPBOARD_DIRECTION_DISABLED;
        p.clipboardCapBytes = textCap();
        p.clipboardImageCapBytes = imageCap();
        // Audio (§25.8): negotiated whenever a backend is built, unless the profile opts out with
        // protocol option rdp.audio=off. Whether anything is audible is policy (starts muted; core's
        // SetAudioPolicy un-mutes the focused/pinned session).
        {
            auto it = c.protocol_options().find("rdp.audio");
            p.audioPlayback = audio_ != nullptr && !(it != c.protocol_options().end() && it->second == "off");
        }
        // H.264 (RDPGFX AVC420/AVC444): protocol option rdp.gfx_h264=auto (default) | off. "auto" advertises it only
        // when the linked FreeRDP has a decoder (Ubuntu's FreeRDP has none; see README "H.264").
        {
            auto it = c.protocol_options().find("rdp.gfx_h264");
            const std::string v = it == c.protocol_options().end() ? std::string() : it->second;
            auto opt = rdp::parseGfxH264Option(v);
            if (!opt)
                log::warn(kLog, "worker.option_ignored", {{"option", "rdp.gfx_h264"}, {"reason", "expected auto|off"}});
            const auto d = rdp::decideGfxH264(opt.value_or(rdp::GfxH264Option::Auto), p.gfx, RdpEngine::h264Support());
            p.gfxH264 = d.enable;
            log::info(kLog, "worker.gfx_h264", {{"enabled", d.enable}, {"reason", d.reason}});
        }
        audioPolicy_ = c.audio_policy();
        tier_ = c.initial_visibility();
        if (audio_)
            audio_->reset();
        applyAudioPolicy();
        remoteOfferId_.clear();
        coreOfferId_.clear();
        remoteOfferFormats_ = {};
        clipFetches_.clear();
        pendingLocalClip_.reset();
        layout_ = {};
        layoutSent_ = false;
        audioSent_.reset();
        securityLevel_ = c.security().level();
        viewOnly_ = c.view_only();
        wantHidden_ = c.initial_visibility() == pb::VISIBILITY_TIER_HIDDEN_PERSISTENT ||
                      c.initial_visibility() == pb::VISIBILITY_TIER_SHIELDED;
        suppressed_ = false;
        publishedAtConnect_ = sink_.published.load();
        usernameHint_ = c.username();
        // RemoteApp (RAIL, ADR 0011): protocol option seamless=rail|auto. "auto" falls back to the full desktop, a
        // decision core takes when this worker reports RailStatus{refused}: the worker only negotiates.
        {
            const auto opt = [&](const char* k) {
                auto it = c.protocol_options().find(k);
                return it == c.protocol_options().end() ? std::string() : it->second;
            };
            railMode_ = rdp::parseRailMode(opt("seamless")).value_or(rdp::RailMode::Off);
            p.remoteApp = railMode_ != rdp::RailMode::Off;
            p.railInitialProgram = opt("rail.initial");
            p.railInitialWorkingDir = opt("rail.initial_dir");
            p.railInitialArguments = opt("rail.initial_args");
            railViews_.clear();
            railState_.clear();
            if (p.remoteApp)
                sendRailStatus("negotiating", "connecting in RemoteApp mode", 0);
        }

        credWaiter_.cancel(false);
        certWaiter_.cancel(false);
        engine_ = std::make_unique<RdpEngine>(sink_, makeCallbacks(), audio_.get());
        if (auto st = engine_->start(p); !st) {
            engine_.reset();
            sendState(pb::WORKER_CONNECTION_STATE_FAILED, st.error(), false);
        }
    }

    rdp::RdpCallbacks makeCallbacks() {
        rdp::RdpCallbacks cb;
        const std::uint64_t epoch = ++engineEpoch_;
        cb.onState = [this, epoch](rdp::ConnectionState s, const std::optional<rdp::RdpError>& e) {
            toMain([this, epoch, s, e] {
                if (epoch == engineEpoch_)
                    onEngineState(s, e);
            });
        };
        cb.onCredentials = [this](const rdp::CredentialRequest& r) -> std::optional<rdp::Credentials> {
            const std::uint64_t id = credWaiter_.arm();
            toMain([this, id, r] {
                sendState(pb::WORKER_CONNECTION_STATE_AUTHENTICATING);
                pb::WorkerToCore m;
                auto* a = m.mutable_authentication_requested();
                a->set_request_id(id);
                const bool gw = r.reason == rdp::AuthReason::Gateway;
                a->set_kind(gw ? pb::CREDENTIAL_KIND_GATEWAY_PASSWORD : pb::CREDENTIAL_KIND_PASSWORD);
                a->set_username_hint(!r.usernameHint.empty() ? r.usernameHint
                                     : gw                    ? gatewayUsernameHint_
                                                             : usernameHint_);
                a->set_domain_hint(r.domainHint);
                send(m);
            });
            return credWaiter_.wait(kCredentialTimeout);  // nullopt on timeout/cancel => Cancelled
        };
        cb.onCertificate = [this](const rdp::CertificateInfo& info) {
            // No pin from core => first-use unknown identity: always ask core (the only pin authority),
            // except when the profile demands a pre-verified identity.
            const bool needDecision =
                info.pin == rdp::PinStatus::NoPin && securityLevel_ != pb::SECURITY_LEVEL_REQUIRE_VERIFIED;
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
                p->set_gateway(info.gateway);
                send(m);
            });
            if (!needDecision)
                return rdp::CertDecision::Reject;  // Match is accepted by the engine regardless
            auto d = certWaiter_.wait(kCertificateTimeout);
            if (d && d->first && rdp::checkPin(d->second, info.fingerprintSha256) == rdp::PinStatus::Match)
                return rdp::CertDecision::AcceptOnce;
            return rdp::CertDecision::Reject;
        };
        cb.onCapabilities = [this, epoch](const rdp::RdpCapabilities& c) {
            toMain([this, epoch, c] {
                if (epoch == engineEpoch_)
                    sendCapabilities(c);
            });
        };
        cb.onPointerShape = [this](const rdp::PointerShape& s) {
            if (s.width == 0 || s.height == 0 || s.width > 256 || s.height > 256)
                return;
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
                if (mode == rdp::PointerMode::Hidden)
                    c->set_hidden(true);
                else
                    c->set_system_default(true);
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
        cb.onRemoteClipboardFormats = [this, epoch](const rdp::ClipFormatSet& f) {
            toMain([this, epoch, f] {
                if (epoch == engineEpoch_)
                    onRemoteClipboardFormats(f);
            });
        };
        cb.onRemoteClipboardData = [this, epoch](std::uint64_t id, rdp::ClipFormat f,
                                                 Result<std::vector<std::uint8_t>> r) {
            auto shared = std::make_shared<Result<std::vector<std::uint8_t>>>(std::move(r));
            toMain([this, epoch, id, f, shared] {
                if (epoch == engineEpoch_)
                    onRemoteClipboardData(id, f, std::move(*shared));
            });
        };
        cb.onLocalClipboardRequest = [this, epoch](std::uint64_t id, rdp::ClipFormat f) {
            toMain([this, epoch, id, f] {
                if (epoch == engineEpoch_)
                    onRemotePasteRequest(id, f);
            });
        };
        cb.onClipboardFilesEvent = [this, epoch](std::uint64_t id, rdp::ClipFilesEvent ev, std::uint64_t bytes,
                                                 std::uint64_t reads, std::uint32_t touched) {
            toMain([this, epoch, id, ev, bytes, reads, touched] {
                if (epoch == engineEpoch_)
                    files_.onFilesEvent(id, ev, bytes, reads, touched);
            });
        };
        cb.onRemoteClipboardFiles = [this, epoch](std::uint64_t serial, std::vector<rdp::ClipFileEntry> entries,
                                                  std::string error) {
            auto shared = std::make_shared<std::vector<rdp::ClipFileEntry>>(std::move(entries));
            toMain([this, epoch, serial, shared, error] {
                if (epoch == engineEpoch_)
                    files_.onRemoteFiles(serial, std::move(*shared), error);
            });
        };
        cb.onRemoteFileData = [this, epoch](std::uint64_t id, Result<std::vector<std::uint8_t>> r) {
            auto shared = std::make_shared<Result<std::vector<std::uint8_t>>>(std::move(r));
            toMain([this, epoch, id, shared] {
                if (epoch == engineEpoch_)
                    files_.onRemoteData(id, std::move(*shared));
            });
        };
        cb.onMonitorLayout = [this, epoch](const rdp::MonitorLayout& l) {
            toMain([this, epoch, l] {
                if (epoch == engineEpoch_)
                    sendMonitorLayout(l);
            });
        };
        cb.onDisplayRequestResult = [this, epoch](const rdp::DisplayRequestResult& r) {
            toMain([this, epoch, r] {
                if (epoch == engineEpoch_)
                    sendDisplayResult(r.applied, r.status, r.width, r.height);
            });
        };
        cb.onRailState = [this, epoch](rdp::RailState st, const std::string& detail, std::uint32_t build) {
            toMain([this, epoch, st, detail, build] {
                if (epoch == engineEpoch_)
                    sendRailStatus(rdp::toString(st), detail, build);
            });
        };
        cb.onRailWindows = [this, epoch](const std::vector<rdp::RailChange>& cs) {
            toMain([this, epoch, cs] {
                if (epoch == engineEpoch_)
                    onRailWindows(cs);
            });
        };
        cb.onRailExecResult = [this, epoch](std::uint64_t id, std::uint16_t result, std::uint32_t raw) {
            toMain([this, epoch, id, result, raw] {
                if (epoch == engineEpoch_)
                    sendLaunchResult(id, result, raw, {});
            });
        };
        cb.onRailWindowPixels = [this, epoch](std::uint32_t id, std::uint32_t w, std::uint32_t h,
                                              const std::vector<rdp::Rect>& damage, const std::uint8_t* px,
                                              std::uint32_t stride) {
            railWindowPixels(epoch, id, w, h, damage, px, stride);  // engine thread
        };
        cb.onRailIcon = [this, epoch](std::uint32_t id, std::uint32_t serial, std::uint32_t w, std::uint32_t h,
                                      const std::vector<std::uint8_t>& bgra) {
            std::string data(bgra.begin(), bgra.end());
            toMain([this, epoch, id, serial, w, h, data = std::move(data)]() mutable {
                if (epoch != engineEpoch_)
                    return;
                pb::WorkerToCore m;
                auto* ic = m.mutable_window_icon();
                ic->set_window_id(id);
                ic->set_serial(serial);
                ic->set_width(w);
                ic->set_height(h);
                ic->set_bgra(std::move(data));
                send(m);
            });
        };
        return cb;
    }

    // Session and gateway credentials (CREDENTIAL_KIND_PASSWORD / _GATEWAY_PASSWORD) take the same path:
    // one pending engine question (credWaiter_), answered by one ProvideCredential.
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
            credWaiter_.decline(c.request_id());                  // wake the engine: no credential => Cancelled
            return;
        }
        if (inlineDelivery)
            log::warn(kLog, "worker.credential_inline_deprecated",
                      {{"hint", "use the one-shot descriptor (credential_fd_passed)"}});
        rdp::Credentials cr;
        cr.username = c.username().empty() ? usernameHint_ : c.username();
        cr.domain = c.domain();
        // The only copy besides the SecureBuffer: rdp::SecureString wipes itself on move/destruction and
        // the engine wipes it right after handing the bytes to FreeRDP.
        cr.password =
            rdp::SecureString(std::string_view(reinterpret_cast<const char*>(secret->data()), secret->size()));
        secret->release();                                  // zero + free now rather than at scope exit
        credWaiter_.answer(c.request_id(), std::move(cr));  // an unmatched reply is wiped with `cr`
    }

    void onEngineState(rdp::ConnectionState s, const std::optional<rdp::RdpError>& e) {
        switch (s) {
            case rdp::ConnectionState::Connecting:
                sendState(pb::WORKER_CONNECTION_STATE_CONNECTING);
                break;
            case rdp::ConnectionState::Connected:
                sendState(pb::WORKER_CONNECTION_STATE_CONNECTED);
                applyVisibility(false);
                if (engine_)
                    sendMonitorLayout(engine_->monitorLayout());
                break;
            case rdp::ConnectionState::Disconnecting:
                sendState(pb::WORKER_CONNECTION_STATE_DISCONNECTING);
                break;
            case rdp::ConnectionState::Disconnected: {
                engine_.reset();  // joins the (finished) engine thread
                if (audio_)
                    audio_->reset();
                railForgetWindows();
                destroySurfaceAndAnnounce();
                heldButtons_ = 0;
                if (e) {
                    // Capability refusals (e.g. a server that requires H.264) are never retryable: the next attempt
                    // would advertise the same capabilities.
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
            default:
                break;
        }
    }

    void stopEngine(bool announce) {
        if (!engine_)
            return;
        ++engineEpoch_;  // drop queued callbacks of the old engine
        files_.reset();
        credWaiter_.cancel();
        certWaiter_.cancel();
        (void)engine_->releaseAllKeys();
        if (announce)
            sendState(pb::WORKER_CONNECTION_STATE_DISCONNECTING);
        engine_.reset();
        if (audio_)
            audio_->reset();
        credWaiter_.cancel(false);
        certWaiter_.cancel(false);
        railForgetWindows();
        destroySurfaceAndAnnounce();
        heldButtons_ = 0;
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

    void sendCapabilities(const rdp::RdpCapabilities& c) {
        caps_ = c;
        pb::WorkerToCore m;
        auto* k = m.mutable_capabilities_changed()->mutable_capabilities();
        k->set_session_id(session_.value.toBytes());
        k->set_protocol(pb::PROTOCOL_RDP);
        k->set_mode(pb::SESSION_MODE_SESSION);
        k->mutable_video()->set_dynamic_resolution(c.dynamicResolution);
        k->mutable_video()->set_multi_monitor(c.multiMonitor);
        k->mutable_video()->set_remote_cursor(true);
        k->mutable_video()->set_relative_pointer(c.relativeMouse);
        k->mutable_video()->set_max_width(rdp::kMaxDesktopDim);
        k->mutable_video()->set_max_height(rdp::kMaxDesktopDim);
        k->mutable_input()->set_unicode_text(c.unicodeInput);
        k->mutable_input()->set_physical_scancodes(true);
        k->mutable_input()->set_secure_attention_sequence(pb::SECURE_ATTENTION_SUPPORT_NATIVE);
        k->mutable_clipboard()->set_text(c.clipboardText);
        k->mutable_clipboard()->set_html(c.clipboardHtml);
        k->mutable_clipboard()->set_images(c.clipboardImages);
        // cliprdr file streams (ADR 0012): drop by paste and files copied on the remote, when the clipboard is on.
        k->mutable_clipboard()->set_files(c.clipboardFiles && (clipToRemote() || clipFromRemote()));
        k->mutable_audio()->set_playback(c.audioPlayback);  // only once the server announced rdpsnd formats
        k->mutable_audio()->set_capture(false);
        k->set_drive_redirection(c.driveRedirection);
        k->set_drive_redirection_read_only(c.driveReadOnly);
        k->mutable_session()->set_suppress_output(c.suppressOutput);
        k->mutable_identity()->set_encrypted_transport(c.securityProtocol != "rdp");
        k->mutable_identity()->set_peer_verified(true);  // connected => pin matched or TOFU accepted by core
        k->set_seamless_windows(c.remoteApp);            // RemoteApp windows (crops of the desktop surface)
        send(m);
    }

    // ---- RemoteApp (RAIL, ADR 0011) ----
    void sendRailStatus(const std::string& state, const std::string& detail, std::uint32_t build) {
        if (state == railState_ && detail == railDetail_)
            return;
        railState_ = state;
        railDetail_ = detail;
        pb::WorkerToCore m;
        auto* r = m.mutable_rail_status();
        r->set_state(state);
        r->set_detail(detail.substr(0, 512));
        r->set_server_build(build);
        send(m);
    }
    void sendLaunchResult(std::uint64_t id, std::uint16_t result, std::uint32_t raw, const std::optional<Error>& err) {
        pb::WorkerToCore m;
        auto* r = m.mutable_remote_app_launch_result();
        r->set_request_id(id);
        r->set_rail_result(result);
        r->set_raw_result(raw);
        if (err) {
            r->mutable_error()->set_code(toPb(err->code));
            r->mutable_error()->set_message(err->message);
        } else if (result != rdp::rail::kExecOk) {
            ErrorCode code = ErrorCode::Unavailable;
            if (result == rdp::rail::kExecFileNotFound)
                code = ErrorCode::NotFound;
            else if (result == rdp::rail::kExecNotInAllowList)
                code = ErrorCode::PermissionDenied;
            else if (result == rdp::rail::kExecHookNotLoaded)
                code = ErrorCode::Unsupported;
            else if (result == rdp::rail::kExecSessionLocked)
                code = ErrorCode::Locked;
            r->mutable_error()->set_code(toPb(code));
            r->mutable_error()->set_message(rdp::railExecResultText(result, raw));
        }
        send(m);
    }
    void onLaunchRemoteApp(const pb::LaunchRemoteApp& l) {
        if (!engine_ || railMode_ == rdp::RailMode::Off) {
            sendLaunchResult(l.request_id(), rdp::rail::kExecHookNotLoaded, 0,
                             Error{ErrorCode::Unsupported, "this session is not a RemoteApp session"});
            return;
        }
        if (auto st = engine_->railExecute(l.request_id(), {l.program(), l.working_dir(), l.arguments()}); !st)
            sendLaunchResult(l.request_id(), rdp::rail::kExecFail, 0, st.error());
    }
    static std::uint32_t railFlags(const rdp::RailWindowView& v) {
        std::uint32_t f = 0;
        if (!v.minimized)
            f |= pb::WINDOW_STATE_FLAG_VISIBLE;
        if (v.focused)
            f |= pb::WINDOW_STATE_FLAG_FOCUSED;
        if (v.minimized)
            f |= pb::WINDOW_STATE_FLAG_MINIMIZED;
        if (v.maximized)
            f |= pb::WINDOW_STATE_FLAG_MAXIMIZED;
        if (v.modal)
            f |= pb::WINDOW_STATE_FLAG_MODAL;
        if (v.role == rdp::RailRole::Popup)
            f |= pb::WINDOW_STATE_FLAG_POPUP;
        else
            f |= pb::WINDOW_STATE_FLAG_DECORATED;
        if (v.resizable)
            f |= pb::WINDOW_STATE_FLAG_RESIZABLE;
        return f;
    }
    void onRailWindows(const std::vector<rdp::RailChange>& cs) {
        for (const auto& c : cs) {
            pb::WorkerToCore m;
            if (c.kind == rdp::RailChangeKind::Removed) {
                if (!railViews_.erase(c.view.id))
                    continue;
                m.mutable_window_removed()->set_session_id(session_.value.toBytes());
                m.mutable_window_removed()->set_window_id(c.view.id);
                send(m);
                continue;
            }
            const bool isNew = !railViews_.count(c.view.id);
            railViews_[c.view.id] = c.view;
            pb::RemoteWindow* w =
                isNew ? m.mutable_window_added()->mutable_window() : m.mutable_window_changed()->mutable_window();
            const auto& v = c.view;
            w->set_window_id(v.id);
            w->set_session_id(session_.value.toBytes());
            w->set_title(v.title);
            w->set_app_id(v.appId.substr(0, 256));
            const std::string key = rdp::railAppKey(v.appId);
            w->set_wm_class(key);
            w->set_wm_instance(key);
            fillRect(*w->mutable_rect(), v.rect);
            w->set_state_flags(railFlags(v));
            w->set_z_order(v.z);
            w->set_parent_window_id(v.parent);
            w->set_transient_for(v.transientFor);
            w->set_modal(v.modal);
            w->set_maximised(v.maximized);
            w->set_min_width(static_cast<std::uint32_t>(std::max(0, v.minW)));
            w->set_min_height(static_cast<std::uint32_t>(std::max(0, v.minH)));
            w->set_max_width(static_cast<std::uint32_t>(std::max(0, v.maxW)));
            w->set_max_height(static_cast<std::uint32_t>(std::max(0, v.maxH)));
            w->set_icon_serial(v.iconSerial);
            send(m);
        }
    }
    // ---- per-window rings of RemoteApp windows (RDPGFX window-mapped surfaces). Engine thread writes; the Qt
    // thread announces. Only with memfd rings (named rings would need names of their own).
    struct RailRing {
        std::optional<frame::FrameRingWriter> writer;
        SurfaceId surface = SurfaceId::generate();
        std::uint64_t generation = 0;
    };
    std::map<std::uint32_t, RailRing> railRings_;  // engine thread while an engine runs; Qt thread after it stopped
    std::mutex railRingsMu_;
    void railWindowPixels(std::uint64_t epoch, std::uint32_t id, std::uint32_t w, std::uint32_t h,
                          const std::vector<rdp::Rect>& damage, const std::uint8_t* px, std::uint32_t stride) {
        if (!options_.fdRings)
            return;
        std::lock_guard lk(railRingsMu_);
        if (w == 0) {
            auto it = railRings_.find(id);
            if (it == railRings_.end())
                return;
            const SurfaceId sid = it->second.surface;
            const std::uint64_t gen = it->second.generation;
            railRings_.erase(it);
            toMain([this, epoch, sid, gen] {
                if (epoch != engineEpoch_)
                    return;
                sendWindowSurfaceDestroyed(sid, gen);
            });
            return;
        }
        if (railRings_.size() >= 128 && !railRings_.count(id))
            return;
        RailRing& r = railRings_[id];
        bool full = false;
        if (!r.writer || r.writer->width() != w || r.writer->height() != h) {
            auto created = frame::FrameRingWriter::createMemfd(w, h, 3, frame::PixelFormat::Bgrx8888);
            if (!created)
                return;
            auto dup = created->dupFd();
            if (!dup)
                return;
            const std::uint64_t old = r.writer ? r.generation : 0;
            r.writer.emplace(std::move(*created));
            ++r.generation;
            full = true;
            auto fd = std::make_shared<vault::UniqueFd>(*dup);
            const SurfaceId sid = r.surface;
            const std::uint64_t gen = r.generation;
            const std::uint32_t rstride = r.writer->stride(), buffers = r.writer->geometry().bufferCount;
            const std::uint64_t bytes = r.writer->geometry().totalSize;
            toMain([this, epoch, id, sid, gen, old, fd, w, h, rstride, buffers, bytes] {
                if (epoch != engineEpoch_)
                    return;
                pb::WorkerToCore m;
                auto* f = m.mutable_frame_surface_created();
                f->set_surface_id(sid.value.toBytes());
                f->set_ring_fd_attached(true);
                f->set_width(w);
                f->set_height(h);
                f->set_stride(rstride);
                f->set_pixel_format(pb::PIXEL_FORMAT_BGRX8888);
                f->set_buffer_count(buffers);
                f->set_shm_size_bytes(bytes);
                f->set_generation(gen);
                f->set_window_id(id);
                const int ringFd = fd->get();
                send(m, std::span<const int>(&ringFd, 1));
                if (old)
                    sendWindowSurfaceDestroyed(sid, old);
            });
        }
        auto span = r.writer->beginFrame(frame::BeginMode::PreserveLatest);
        if (span.empty())
            return;
        auto* dst = reinterpret_cast<std::uint8_t*>(span.data());
        const std::uint32_t dstride = r.writer->stride();
        std::vector<frame::Rect> rects;
        const std::vector<rdp::Rect> all{rdp::Rect{0, 0, static_cast<std::int32_t>(w), static_cast<std::int32_t>(h)}};
        for (const rdp::Rect& d : full ? all : damage) {
            if (d.x < 0 || d.y < 0 || d.w <= 0 || d.h <= 0 || static_cast<std::uint32_t>(d.x + d.w) > w ||
                static_cast<std::uint32_t>(d.y + d.h) > h)
                continue;
            for (std::int32_t row = 0; row < d.h; ++row)
                std::memcpy(dst + static_cast<std::size_t>(d.y + row) * dstride + static_cast<std::size_t>(d.x) * 4,
                            px + static_cast<std::size_t>(d.y + row) * stride + static_cast<std::size_t>(d.x) * 4,
                            static_cast<std::size_t>(d.w) * 4);
            rects.push_back(frame::Rect{static_cast<std::uint32_t>(d.x), static_cast<std::uint32_t>(d.y),
                                        static_cast<std::uint32_t>(d.w), static_cast<std::uint32_t>(d.h)});
        }
        if (!r.writer->publish(rects, full))
            return;
        const SurfaceId sid = r.surface;
        const std::uint64_t gen = r.generation, seq = r.writer->publishedFrame();
        toMain([this, epoch, sid, gen, seq, full, rects = std::move(rects)] {
            if (epoch != engineEpoch_)
                return;
            pb::WorkerToCore m;
            auto* f = m.mutable_frame_ready();
            f->set_surface_id(sid.value.toBytes());
            f->set_frame_sequence(seq);
            f->set_generation(gen);
            f->set_full(full || rects.size() > 32);
            if (!f->full())
                for (const auto& rc : rects) {
                    auto* pr = f->add_dirty_rects();
                    pr->set_x(static_cast<std::int32_t>(rc.x));
                    pr->set_y(static_cast<std::int32_t>(rc.y));
                    pr->set_width(rc.width);
                    pr->set_height(rc.height);
                }
            f->set_capture_time_ns(nowNs());
            send(m);
        });
    }
    void sendWindowSurfaceDestroyed(const SurfaceId& sid, std::uint64_t gen) {
        pb::WorkerToCore d;
        d.mutable_frame_surface_destroyed()->set_surface_id(sid.value.toBytes());
        d.mutable_frame_surface_destroyed()->set_generation(gen);
        send(d);
    }
    // Qt thread, engine stopped: every window ring goes away.
    void railForgetRings() {
        std::map<std::uint32_t, RailRing> rings;
        {
            std::lock_guard lk(railRingsMu_);
            rings.swap(railRings_);
        }
        for (const auto& [id, r] : rings)
            if (r.generation)
                sendWindowSurfaceDestroyed(r.surface, r.generation);
    }
    void railForgetWindows() {
        railForgetRings();
        for (const auto& [id, v] : railViews_) {
            pb::WorkerToCore m;
            m.mutable_window_removed()->set_session_id(session_.value.toBytes());
            m.mutable_window_removed()->set_window_id(id);
            send(m);
        }
        railViews_.clear();
    }
    void onWindowCommand(const pb::WindowCommand& wc) {
        if (!engine_ || railMode_ == rdp::RailMode::Off || viewOnly_)
            return;
        const auto it =
            railViews_.find(static_cast<std::uint32_t>(std::min<std::uint64_t>(wc.window_id(), 0xFFFFFFFFu)));
        if (it == railViews_.end())
            return;
        const rdp::RailWindowView& v = it->second;
        namespace R = rdp::rail;
        const auto clampDim = [](std::uint32_t d) {
            return static_cast<std::int32_t>(std::min<std::uint32_t>(d, 16384));
        };
        Status st;
        switch (wc.action()) {
            case pb::WINDOW_ACTION_FOCUS:
                st = engine_->railActivate(v.id);
                break;
            case pb::WINDOW_ACTION_CLOSE:
                st = engine_->railSysCommand(v.id, R::SC_CLOSE_);
                break;
            case pb::WINDOW_ACTION_MINIMIZE:
                st = engine_->railSysCommand(v.id, R::SC_MINIMIZE_);
                break;
            case pb::WINDOW_ACTION_MAXIMIZE:
                st = engine_->railSysCommand(v.id, R::SC_MAXIMIZE_);
                break;
            case pb::WINDOW_ACTION_RESTORE:
                st = engine_->railSysCommand(v.id, R::SC_RESTORE_);
                break;
            case pb::WINDOW_ACTION_MOVE:
                st = engine_->railMoveWindow(v.id, rdp::Rect{wc.rect().x(), wc.rect().y(), v.rect.w, v.rect.h});
                break;
            case pb::WINDOW_ACTION_RESIZE:
                st = engine_->railMoveWindow(
                    v.id, rdp::Rect{v.rect.x, v.rect.y, clampDim(wc.rect().width()), clampDim(wc.rect().height())});
                break;
            case pb::WINDOW_ACTION_MOVE_RESIZE:
                st = engine_->railMoveWindow(v.id, rdp::Rect{wc.rect().x(), wc.rect().y(), clampDim(wc.rect().width()),
                                                             clampDim(wc.rect().height())});
                break;
            default:
                st = fail(ErrorCode::Unsupported, "window action not supported by RemoteApp");
                break;
        }
        if (!st)
            log::info(kLog, "worker.rail_command_failed",
                      {{"action", static_cast<int>(wc.action())}, {"reason", st.error().message}});
    }

    // ---- frames ----
    void onSurface(const SurfaceEvent& e) {
        // Posted by an engine that has been stopped since: the ring is already gone (never announce a dead
        // ring; the event's descriptor closes with it).
        if (e.generation <= sink_.destroyedThrough())
            return;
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
            const bool first = firstFrameGeneration_ != pendingGen_;
            firstFrameGeneration_ = pendingGen_;
            f->set_full(pendingFull_ || first);
            if (!first)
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
        if (wantHidden_ && !suppressed_)
            applyVisibility(false);  // deferred suppression after the first frame
    }

    // ---- input ----
    bool inputAllowed() const { return engine_ && !viewOnly_ && engine_->state() == rdp::ConnectionState::Connected; }
    void onInput(const pb::InputEnvelope& in) {
        if (in.has_release_all()) {
            releaseAll();
            return;
        }
        if (!inputAllowed())
            return;
        if (in.has_keyboard()) {
            const auto& k = in.keyboard();
            if (k.physical_usage() != 0 && k.preference() != pb::INPUT_ENCODING_PREFERENCE_UNICODE) {
                // Accept both a bare page-0x07 usage id and the page-qualified form used by remotewm::input.
                const input::Usage usage =
                    k.physical_usage() < 0x10000u ? (0x00070000u | k.physical_usage()) : k.physical_usage();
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
            // A RemoteApp window shown from its own surface: the shell sends window-local pixels.
            std::int32_t ox = 0, oy = 0;
            if (p.window_id() != 0 && !p.surface_id().empty())
                if (auto it = railViews_.find(
                        static_cast<std::uint32_t>(std::min<std::uint64_t>(p.window_id(), 0xFFFFFFFFu)));
                    it != railViews_.end()) {
                    ox = it->second.rect.x;
                    oy = it->second.rect.y;
                }
            const auto x = static_cast<std::uint16_t>(std::clamp(p.x() + ox, 0, 65535));
            const auto y = static_cast<std::uint16_t>(std::clamp(p.y() + oy, 0, 65535));
            if (p.relative()) {
                (void)engine_->sendRelativeMouse(static_cast<std::int16_t>(std::clamp(p.dx(), -32768, 32767)),
                                                 static_cast<std::int16_t>(std::clamp(p.dy(), -32768, 32767)));
            } else {
                (void)engine_->sendMouseMove(x, y);
                lastX_ = x;
                lastY_ = y;
            }
            const std::uint32_t changed = (p.buttons() ^ heldButtons_) & 0x1F;
            static constexpr std::pair<std::uint32_t, rdp::MouseButton> kMap[] = {
                {pb::POINTER_BUTTON_MASK_LEFT, rdp::MouseButton::Left},
                {pb::POINTER_BUTTON_MASK_RIGHT, rdp::MouseButton::Right},
                {pb::POINTER_BUTTON_MASK_MIDDLE, rdp::MouseButton::Middle},
                {pb::POINTER_BUTTON_MASK_BACK, rdp::MouseButton::X1},
                {pb::POINTER_BUTTON_MASK_FORWARD, rdp::MouseButton::X2}};
            for (const auto& [bit, btn] : kMap)
                if (changed & bit)
                    (void)engine_->sendMouseButton(btn, (p.buttons() & bit) != 0, lastX_, lastY_);
            heldButtons_ = p.buttons() & 0x1F;
            if (p.wheel_delta_y())
                (void)engine_->sendWheel(p.wheel_delta_y(), false, lastX_, lastY_);
            if (p.wheel_delta_x())
                (void)engine_->sendWheel(p.wheel_delta_x(), true, lastX_, lastY_);
        }
    }
    void releaseAll() {
        if (!engine_)
            return;
        (void)engine_->releaseAllKeys();
        static constexpr std::pair<std::uint32_t, rdp::MouseButton> kMap[] = {{1, rdp::MouseButton::Left},
                                                                              {2, rdp::MouseButton::Right},
                                                                              {4, rdp::MouseButton::Middle},
                                                                              {8, rdp::MouseButton::X1},
                                                                              {16, rdp::MouseButton::X2}};
        for (const auto& [bit, btn] : kMap)
            if (heldButtons_ & bit)
                (void)engine_->sendMouseButton(btn, false, lastX_, lastY_);
        heldButtons_ = 0;
    }
    void tap(std::initializer_list<std::pair<std::uint8_t, bool>> keys) {
        for (auto it = keys.begin(); it != keys.end(); ++it)
            (void)engine_->sendKey(it->first, it->second, true);
        for (auto it = std::rbegin(keys); it != std::rend(keys); ++it)
            (void)engine_->sendKey(it->first, it->second, false);
    }
    void onSpecialKey(pb::SpecialKey k) {
        if (!inputAllowed())
            return;
        switch (k) {
            case pb::SPECIAL_KEY_SECURE_ATTENTION:
                (void)engine_->sendCtrlAltDel();
                break;
            case pb::SPECIAL_KEY_SUPER:
                tap({{0x5B, true}});
                break;
            case pb::SPECIAL_KEY_ALT_TAB:
                tap({{0x38, false}, {0x0F, false}});
                break;
            case pb::SPECIAL_KEY_ALT_F4:
                tap({{0x38, false}, {0x3E, false}});
                break;
            case pb::SPECIAL_KEY_PRINT_SCREEN:
                tap({{0x37, true}});
                break;
            case pb::SPECIAL_KEY_CTRL_ESC:
                tap({{0x1D, false}, {0x01, false}});
                break;
            case pb::SPECIAL_KEY_LOCK_SCREEN:
                tap({{0x5B, true}, {0x26, false}});
                break;
            default:
                break;
        }
    }
    // Only Hidden/Shielded suppress output; every other tier (incl. unspecified) is output-enabled.
    // Suppression is deferred until the first frame of this connection has been published, so a
    // surface always carries an initial full frame; returning to an enabled tier un-suppresses and
    // requests a full refresh.
    void onVisibility(pb::VisibilityTier tier) {
        tier_ = tier;
        applyAudioPolicy();  // Shielded mutes regardless of the audio policy
        wantHidden_ = tier == pb::VISIBILITY_TIER_HIDDEN_PERSISTENT || tier == pb::VISIBILITY_TIER_SHIELDED;
        applyVisibility(true);
    }
    void applyVisibility(bool tierChanged) {
        if (!engine_ || engine_->state() != rdp::ConnectionState::Connected)
            return;
        const bool haveFrame = sink_.published.load() > publishedAtConnect_;
        if (wantHidden_) {
            if (!suppressed_ && haveFrame && engine_->setOutputSuppressed(true))
                suppressed_ = true;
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

    // ---- display (§25.4, §25.5) ----
    static std::vector<rdp::MonitorRequest> monitorsFrom(const pb::DisplayRequest& d) {
        std::vector<rdp::MonitorRequest> out;
        const int n = std::min<int>(d.monitors_size(), static_cast<int>(rdp::kMaxMonitors) + 1);
        for (int i = 0; i < n; ++i) {
            const auto& r = d.monitors(i);
            rdp::MonitorRequest m;
            m.rect = rdp::Rect{r.x(), r.y(), static_cast<std::int32_t>(std::min<std::uint32_t>(r.width(), 65535)),
                               static_cast<std::int32_t>(std::min<std::uint32_t>(r.height(), 65535))};
            m.primary = static_cast<std::uint32_t>(i) == d.primary_monitor_index();
            std::uint32_t scale = i < d.monitor_scale_percent_size() ? d.monitor_scale_percent(i) : 0;
            if (!scale)
                scale = d.scale_percent() ? d.scale_percent() : 100;
            m.scalePercent = scale;
            out.push_back(m);
        }
        return out;
    }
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
        Status st = fail(ErrorCode::Unavailable, "not connected");
        if (engine_) {
            const bool force = !rr.automatic();  // automatic requests obey the §25.4 debounce guard
            auto mons = monitorsFrom(d);
            if (!mons.empty())
                st = engine_->requestMonitorLayout(mons, force);
            else
                st = engine_->requestResize(d.width(), d.height(), d.scale_percent() ? d.scale_percent() : 100, force);
        }
        if (!st) {
            // Nothing was sent to the server: answer right away (the engine reports sent requests).
            log::info(kLog, "worker.resize_not_applied",
                      {{"code", toString(st.error().code)}, {"reason", st.error().message}});
            sendDisplayResult(false, st, caps_.desktopWidth, caps_.desktopHeight);
        }
    }
    void sendMonitorLayout(const rdp::MonitorLayout& l) {
        if (l == layout_ && layoutSent_)
            return;
        layout_ = l;
        layoutSent_ = true;
        pb::WorkerToCore m;
        auto* e = m.mutable_remote_monitor_layout_changed();
        e->set_surface_id(surfaceId_.value.toBytes());
        e->set_desktop_width(l.desktopWidth);
        e->set_desktop_height(l.desktopHeight);
        e->set_matches_request(l.matchesRequest);
        e->set_max_monitors(l.maxMonitors);
        for (const auto& mon : l.monitors) {
            auto* pm = e->add_monitors();
            fillRect(*pm->mutable_rect(), mon.rect);
            pm->set_primary(mon.primary);
            pm->set_scale_percent(mon.scalePercent);
        }
        send(m);
    }

    // ---- audio (§17, §25.8) ----
    // Audible only when core's policy says this session plays (follow-focus / pinned) and the
    // session is not Shielded. Everything else keeps the channel alive but discards the PCM.
    void applyAudioPolicy() {
        if (!audio_)
            return;
        const bool play = audioPolicy_.playback_enabled() && (audioPolicy_.mode() == pb::AUDIO_MODE_FOLLOW_FOCUS ||
                                                              audioPolicy_.mode() == pb::AUDIO_MODE_PINNED);
        const bool shielded = tier_ == pb::VISIBILITY_TIER_SHIELDED;
        const float v = audioPolicy_.volume();
        audio_->setVolume(v > 0.0f ? v : 1.0f);  // 0 / unset = full gain; silence is expressed by the mode
        audio_->setMuted(!play || shielded);
        onAudioStatus(audio_->status());
    }
    void onAudioStatus(const rdp::AudioStatus& st) {
        if (!st.negotiated) {  // nothing to report before the channel exists
            audioSent_.reset();
            return;
        }
        rdp::AudioStatus effective = st;
        if (audioSent_ && audioSent_->sameAs(effective))
            return;
        audioSent_ = effective;
        pb::WorkerToCore m;
        auto* a = m.mutable_audio_format_changed();
        a->set_sample_rate(st.format.sampleRate);
        a->set_channels(st.format.channels);
        a->set_bits_per_sample(st.format.bitsPerSample);
        a->set_codec("pcm_s16le");
        a->set_playback_active(st.state == rdp::AudioOutputState::Playing);
        switch (st.state) {
            case rdp::AudioOutputState::Idle:
                a->set_output_state(pb::AUDIO_OUTPUT_STATE_IDLE);
                break;
            case rdp::AudioOutputState::Playing:
                a->set_output_state(pb::AUDIO_OUTPUT_STATE_PLAYING);
                break;
            case rdp::AudioOutputState::Muted:
                a->set_output_state(pb::AUDIO_OUTPUT_STATE_MUTED);
                break;
            case rdp::AudioOutputState::NoAudioServer:
                a->set_output_state(pb::AUDIO_OUTPUT_STATE_NO_AUDIO_SERVER);
                break;
            case rdp::AudioOutputState::NotBuilt:
                a->set_output_state(pb::AUDIO_OUTPUT_STATE_NOT_BUILT);
                break;
        }
        a->set_muted(st.muted);
        a->set_volume(st.volume);
        a->set_detail(st.detail);
        a->set_frames_played(st.framesPlayed);
        a->set_frames_dropped(st.framesDropped);
        send(m);
    }

    // ---- clipboard (text / HTML / PNG; lazy both ways; contents never logged) ----
    bool clipToRemote() const {
        return clipPolicy_.direction() == pb::CLIPBOARD_DIRECTION_TO_REMOTE ||
               clipPolicy_.direction() == pb::CLIPBOARD_DIRECTION_BIDIRECTIONAL;
    }
    bool clipFromRemote() const {
        return clipPolicy_.direction() == pb::CLIPBOARD_DIRECTION_FROM_REMOTE ||
               clipPolicy_.direction() == pb::CLIPBOARD_DIRECTION_BIDIRECTIONAL;
    }
    // Format allow-list (SetClipboardPolicy): text follows the direction; rich formats are opt-in.
    bool formatAllowed(rdp::ClipFormat f) const {
        switch (f) {
            case rdp::ClipFormat::Text:
                return true;
            case rdp::ClipFormat::Html:
                return clipPolicy_.allow_html();
            case rdp::ClipFormat::Png:
                return clipPolicy_.allow_images();
        }
        return false;
    }
    std::size_t textCap() const {
        return static_cast<std::size_t>(
            clipPolicy_.max_bytes() ? std::min<std::uint64_t>(clipPolicy_.max_bytes(), rdp::kDefaultClipboardCapBytes)
                                    : rdp::kDefaultClipboardCapBytes);
    }
    // Images may be larger than text but must still fit one IPC message.
    std::size_t imageCap() const {
        const std::uint64_t ipc = ipcMaxBytes_ > 65536 ? ipcMaxBytes_ - 65536 : 0;
        const std::uint64_t policy = clipPolicy_.max_bytes() ? clipPolicy_.max_bytes() : rdp::kMaxClipboardImageBytes;
        return static_cast<std::size_t>(
            std::min({ipc, policy, static_cast<std::uint64_t>(rdp::kMaxClipboardImageBytes)}));
    }
    std::size_t capFor(rdp::ClipFormat f) const { return f == rdp::ClipFormat::Png ? imageCap() : textCap(); }
    static std::optional<rdp::ClipFormat> fromPb(pb::ClipboardFormat f) {
        switch (f) {
            case pb::CLIPBOARD_FORMAT_TEXT_UTF8:
                return rdp::ClipFormat::Text;
            case pb::CLIPBOARD_FORMAT_HTML:
                return rdp::ClipFormat::Html;
            case pb::CLIPBOARD_FORMAT_IMAGE_PNG:
                return rdp::ClipFormat::Png;
            default:
                return std::nullopt;
        }
    }
    static pb::ClipboardFormat toPbFormat(rdp::ClipFormat f) {
        return f == rdp::ClipFormat::Text   ? pb::CLIPBOARD_FORMAT_TEXT_UTF8
               : f == rdp::ClipFormat::Html ? pb::CLIPBOARD_FORMAT_HTML
                                            : pb::CLIPBOARD_FORMAT_IMAGE_PNG;
    }
    rdp::ClipFormatSet filterAllowed(rdp::ClipFormatSet f) const {
        f.html = f.html && formatAllowed(rdp::ClipFormat::Html);
        f.image = f.image && formatAllowed(rdp::ClipFormat::Png);
        return f;
    }
    void onClipboardPolicy(const pb::ClipboardPolicy& p) {
        clipPolicy_ = p;
        // Withdraw whatever the new policy no longer permits.
        if (!clipToRemote()) {
            if (engine_ && !coreOfferId_.empty())
                (void)engine_->clearClipboard();
            coreOfferId_.clear();
            coreOfferFormats_ = {};
        } else if (engine_ && !coreOfferId_.empty()) {
            const auto allowed = filterAllowed(coreOfferFormats_);
            if (allowed.any())
                (void)engine_->setClipboardOffer(allowed);
            else
                (void)engine_->clearClipboard();
        }
        if (!clipFromRemote()) {
            remoteOfferId_.clear();
            remoteOfferFormats_ = {};
        } else {
            remoteOfferFormats_ = filterAllowed(remoteOfferFormats_);
        }
    }
    // remote -> controller: announce only; data is fetched when core asks (paste).
    void onRemoteClipboardFormats(rdp::ClipFormatSet formats) {
        remoteOfferId_.clear();
        remoteOfferFormats_ = {};
        if (!clipFromRemote())
            return;
        formats = filterAllowed(formats);
        if (!formats.any())
            return;
        char id[16] = {};
        if (!posix::randomBytes(id, sizeof id))
            return;
        remoteOfferId_.assign(id, sizeof id);
        remoteOfferFormats_ = formats;
        pb::WorkerToCore m;
        auto* o = m.mutable_clipboard_offer();
        o->set_offer_id(remoteOfferId_);
        o->set_origin_session_id(session_.value.toBytes());
        for (auto f : {rdp::ClipFormat::Text, rdp::ClipFormat::Html, rdp::ClipFormat::Png})
            if (formats.has(f))
                o->add_formats()->set_format(toPbFormat(f));  // size unknown until requested
        o->set_monotonic_time_ns(nowNs());
        send(m);
    }
    void sendClipboardError(const std::string& offerId, pb::ClipboardFormat f, pb::ErrorCode code,
                            const std::string& msg = {}) {
        pb::WorkerToCore m;
        auto* d = m.mutable_clipboard_data();
        d->set_offer_id(offerId);
        d->set_format(f);
        d->mutable_error()->set_code(code);
        d->mutable_error()->set_message(msg);
        send(m);
    }
    void onCoreClipboardRequest(const pb::ClipboardRequest& r) {
        const auto fmt = fromPb(r.format());
        if (!clipFromRemote() || (fmt && !formatAllowed(*fmt)))
            return sendClipboardError(r.offer_id(), r.format(), pb::ERROR_CODE_PERMISSION_DENIED);
        if (!fmt || remoteOfferId_.empty() || r.offer_id() != remoteOfferId_ || !remoteOfferFormats_.has(*fmt))
            return sendClipboardError(r.offer_id(), r.format(), pb::ERROR_CODE_NOT_FOUND);
        if (!engine_)
            return sendClipboardError(r.offer_id(), r.format(), pb::ERROR_CODE_UNAVAILABLE);
        if (clipFetches_.size() >= 16)
            return sendClipboardError(r.offer_id(), r.format(), pb::ERROR_CODE_RESOURCE_EXHAUSTED);
        auto id = engine_->requestRemoteClipboard(*fmt);
        if (!id)
            return sendClipboardError(r.offer_id(), r.format(), toPb(id.error().code), id.error().message);
        clipFetches_[*id] = ClipFetch{r.offer_id(), r.max_bytes()};
    }
    void onRemoteClipboardData(std::uint64_t id, rdp::ClipFormat fmt, Result<std::vector<std::uint8_t>> r) {
        auto it = clipFetches_.find(id);
        if (it == clipFetches_.end())
            return;
        const ClipFetch fetch = it->second;
        clipFetches_.erase(it);
        const pb::ClipboardFormat pf = toPbFormat(fmt);
        if (!clipFromRemote() || !formatAllowed(fmt))
            return sendClipboardError(fetch.offerId, pf, pb::ERROR_CODE_PERMISSION_DENIED);
        if (!r)
            return sendClipboardError(fetch.offerId, pf, toPb(r.error().code), r.error().message);
        const std::uint64_t cap = std::min<std::uint64_t>(capFor(fmt), fetch.maxBytes ? fetch.maxBytes : UINT64_MAX);
        if (r->size() > cap)
            return sendClipboardError(fetch.offerId, pf, pb::ERROR_CODE_RESOURCE_EXHAUSTED,
                                      "clipboard data exceeds the size cap");
        pb::WorkerToCore m;
        auto* d = m.mutable_clipboard_data();
        d->set_offer_id(fetch.offerId);
        d->set_format(pf);
        d->set_data(r->data(), r->size());
        send(m);
        wipe(*d->mutable_data());
        volatile std::uint8_t* v = r->data();
        for (std::size_t i = 0; i < r->size(); ++i)
            v[i] = 0;
    }
    // controller -> remote: announce the formats; core is asked for bytes only when the remote pastes.
    void onCoreOffer(const pb::ClipboardOffer& o) {
        if (!clipToRemote() || !engine_)
            return;
        rdp::ClipFormatSet set;
        for (const auto& f : o.formats()) {
            if (f.format() == pb::CLIPBOARD_FORMAT_TEXT_UTF8)
                set.text = true;
            else if (f.format() == pb::CLIPBOARD_FORMAT_HTML)
                set.html = true;
            else if (f.format() == pb::CLIPBOARD_FORMAT_IMAGE_PNG)
                set.image = true;
        }
        if (!caps_.clipboardImages)
            set.image = false;
        coreOfferFormats_ = set;
        const auto allowed = filterAllowed(set);
        pendingLocalClip_.reset();
        if (!allowed.any()) {
            coreOfferId_.clear();
            (void)engine_->clearClipboard();
            return;
        }
        coreOfferId_ = o.offer_id();
        if (auto st = engine_->setClipboardOffer(allowed); !st)
            log::info(kLog, "worker.clipboard_not_offered", {{"code", toString(st.error().code)}});
    }
    void onRemotePasteRequest(std::uint64_t engineId, rdp::ClipFormat fmt) {
        if (!engine_)
            return;
        if (!clipToRemote() || !formatAllowed(fmt) || coreOfferId_.empty()) {
            (void)engine_->provideClipboardData(engineId, fail(ErrorCode::PermissionDenied, "clipboard policy"));
            return;
        }
        if (pendingLocalClip_)
            (void)engine_->provideClipboardData(pendingLocalClip_->engineId, fail(ErrorCode::Cancelled, "superseded"));
        pendingLocalClip_ = PendingLocalClip{engineId, fmt, coreOfferId_};
        pb::WorkerToCore m;
        auto* r = m.mutable_clipboard_request();
        r->set_offer_id(coreOfferId_);
        r->set_format(toPbFormat(fmt));
        r->set_max_bytes(capFor(fmt));
        send(m);
    }
    void onCoreClipboardData(pb::ClipboardData& d) {
        if (!pendingLocalClip_ || d.offer_id() != pendingLocalClip_->offerId ||
            fromPb(d.format()) != pendingLocalClip_->fmt)
            return;
        const PendingLocalClip p = *pendingLocalClip_;
        pendingLocalClip_.reset();
        if (!engine_)
            return;
        if (!clipToRemote() || !formatAllowed(p.fmt) || d.has_error() || d.data().size() > capFor(p.fmt)) {
            (void)engine_->provideClipboardData(p.engineId,
                                                fail(ErrorCode::PermissionDenied, "clipboard data unavailable"));
        } else {
            std::string* bytes = d.mutable_data();
            (void)engine_->provideClipboardData(p.engineId, std::vector<std::uint8_t>(bytes->begin(), bytes->end()));
            wipe(*bytes);
        }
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
            if (mt.bytesIn)
                x->set_bytes_received(*mt.bytesIn);
            if (mt.bytesOut)
                x->set_bytes_sent(*mt.bytesOut);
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
        credWaiter_.cancel();
        certWaiter_.cancel();
        if (engine_) {
            (void)engine_->releaseAllKeys();
            engine_.reset();
        }
        sink_.destroySurface();
        audio_.reset();  // joins the audio thread (bounded)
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
    WorkerOptions options_;
    SurfaceId surfaceId_ = SurfaceId::generate();
    ipc::Client client_;
    std::string token_;
    RingSink sink_;
    std::unique_ptr<rdp::AudioPlayer> audio_;  // declared before engine_: must outlive it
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
    rdp_worker::FileClipBridge files_{{[this](pb::WorkerToCore& m) { send(m); }, [this] { return engine_.get(); },
                                       [this] { return clipToRemote(); }, [this] { return clipFromRemote(); }}};
    std::string usernameHint_, gatewayUsernameHint_, remoteOfferId_, coreOfferId_;
    rdp::ClipFormatSet remoteOfferFormats_, coreOfferFormats_;
    struct ClipFetch {
        std::string offerId;
        std::uint64_t maxBytes = 0;
    };
    std::map<std::uint64_t, ClipFetch> clipFetches_;  // engine request id -> core request
    struct PendingLocalClip {
        std::uint64_t engineId = 0;
        rdp::ClipFormat fmt = rdp::ClipFormat::Text;
        std::string offerId;
    };
    std::optional<PendingLocalClip> pendingLocalClip_;
    pb::AudioPolicy audioPolicy_;
    rdp::RailMode railMode_ = rdp::RailMode::Off;
    std::map<std::uint32_t, rdp::RailWindowView> railViews_;  // reported RAIL windows (Qt thread)
    std::string railState_, railDetail_;
    std::optional<rdp::AudioStatus> audioSent_;
    pb::VisibilityTier tier_ = pb::VISIBILITY_TIER_UNSPECIFIED;
    rdp::MonitorLayout layout_;
    bool layoutSent_ = false;
    std::uint32_t ipcMaxBytes_ = ipc::kDefaultMaxMessageBytes;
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
        if (staging_.size() != static_cast<std::size_t>(w) * h * 4)
            staging_.assign(static_cast<std::size_t>(w) * h * 4, 0);
        return rdp::FrameBuffer{staging_.data(), w, h, w * 4};
    }
    const std::uint64_t gen = generation.load() + 1;
    auto created = fdRings_ ? frame::FrameRingWriter::createMemfd(w, h, 3, frame::PixelFormat::Bgrx8888)
                            : frame::FrameRingWriter::create(frame::makeRingName(session_, gen), w, h, 3,
                                                             frame::PixelFormat::Bgrx8888);
    if (!created)
        return std::unexpected(created.error());
    SurfaceEvent e;
    if (created->isMemfd()) {  // the descriptor travels inside the event (this is the engine thread)
        auto dup = created->dupFd();
        if (!dup)
            return std::unexpected(dup.error());
        e.ringFd = std::make_shared<vault::UniqueFd>(*dup);
    }
    e.destroyedGeneration = writer_ ? generation.load() : 0;
    if (writer_)
        droppedBase_ += writer_->droppedFrames();
    writer_.emplace(std::move(*created));  // the new ring exists before the old one goes away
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
    if (!writer_)
        return {};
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
    if (!writer_ || !begun_)
        return;
    const bool full = overflow_;
    const auto pub = writer_->publish(rects_, full);
    const bool ok = pub.has_value();
    if (!ok)
        log::warn(kLog, "worker.publish_failed",
                  {{"code", toString(pub.error().code)}, {"reason", pub.error().message}});
    begun_ = false;
    if (ok) {
        published.fetch_add(1);
        dropped.store(droppedBase_ + writer_->droppedFrames());
        worker_.postFrame(generation.load(), writer_->publishedFrame(), std::move(rects_), full);
    }
    rects_.clear();
    overflow_ = false;
}

void RingSink::desktopResized(std::uint32_t w, std::uint32_t h) {
    worker_.postResized(w, h);
}

void RingSink::destroySurface() {
    writer_.reset();
    destroyedThrough_ = generation.load();
    begun_ = false;
    staging_.clear();
    staging_.shrink_to_fit();
}

}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    log::setProcessName("remotewm-rdp-worker");
#ifdef _WIN32
    net::startup();  // FreeRDP's sockets need WSAStartup, which its library leaves to the client (ADR 0016)
#endif
    QString ipcPath;
    std::optional<SessionId> session;
    bool tokenStdin = false;
    const char* usage =
        "usage: remotewm-rdp-worker --session-id <uuid> --ipc <socket-path> --token-stdin\n"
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
        else if (a == "--forbid-inline-credentials" || a == "--no-inline-credentials")
            options.allowInlineCredentials = false;
        else if (a == "--version") {
            const auto h264 = RdpEngine::h264Support();
            std::printf("remotewm-rdp-worker %s (FreeRDP %s)\nh264: %s (%s)\n", kWorkerVersion,
                        RdpEngine::freerdpVersion().c_str(), h264.available() ? "available" : "unavailable",
                        h264.detail.c_str());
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
    {
        volatile char* v = hex.data();
        for (std::size_t i = 0; i < hex.size(); ++i)
            v[i] = 0;
    }
    if (bad) {
        std::fprintf(stderr, "remotewm-rdp-worker: invalid token on stdin\n");
        return 2;
    }
    {
        const auto h264 = RdpEngine::h264Support();
        log::info(kLog, "worker.h264_support", {{"available", h264.available()}, {"detail", h264.detail}});
    }
    Worker worker(*session, ipcPath, std::move(token), options);
    return worker.run();
}
