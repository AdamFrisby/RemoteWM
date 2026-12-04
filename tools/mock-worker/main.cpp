// rws-mock-worker: simulated protocol worker implementing docs/protocol/worker-launch.md.
// Behaviour is scripted through Connect.protocol_options (all optional):
//   mock.width / mock.height     surface size (default 320x200)
//   mock.fingerprint             peer fingerprint to report (enables the identity step)
//   mock.fingerprint_file        read the fingerprint from this file at every connect (tests: change it)
//   mock.expect_password         request a credential and require it to equal this value
//   mock.expect_password_sha256  same, but compares the SHA-256 (hex) so no secret sits in settings
//   mock.auth_fail=1             always fail authentication
//   mock.crash_after_ms          abort() this long after connecting
//   mock.drop_after_ms           drop the simulated transport (DISCONNECTED, retryable) after this long
//   mock.unreachable_file        while this file exists every connect fails UNAVAILABLE/retryable (rebooting host)
//   mock.audio=1                 report audio playback capability
//   mock.caps_protocol=vnc|rdp   protocol reported in the capability snapshot (default fake)
//   mock.remote_lock_after_ms    report RemoteSessionLocked{true} this long after connecting
//   mock.metrics_ms              metrics period (default 1000)
//   mock.record_file             append one line per received directive (tests read it):
//                                  audio mode=<n> playback=<0|1> volume=<f>
//                                  visibility tier=<n> fps=<effective fps>
//                                  clipboard_received <hex of text>
//   mock.control_file            polled every 50 ms for appended command lines:
//                                  clip <hex text>   remote clipboard changed (announces an offer)
//                                  remote_lock 0|1   drop   crash
// Metrics: frames_published = frames; bytes_sent = input events received; bytes_received =
// ReleaseAllInput count; input_latency_us_avg = now - event.monotonic_time_ns averaged since the
// last report. SetVisibility.target_fps is honoured (0 = tier default). Input contents are never logged.
#include "rws/frame/frame_ring.h"  // must precede Qt headers (member named `slots`)

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QTimer>

#include <algorithm>
#include <map>

#include "rws/base/ids.h"
#include "rws/base/log.h"
#include "rws/ipc/auth.h"
#include "rws/ipc/client.h"
#include "worker_control.pb.h"

using namespace rws;

namespace {

const char* kGlyphs[16] = {"111101101101111", "010110010010111", "111001111100111", "111001111001111",
                           "101101111001001", "111100111001111", "111100111101111", "111001001001001",
                           "111101111101111", "111101111001111", "111101111101101", "110101110101110",
                           "111100100100111", "110101101101110", "111100111100111", "111100111100100"};

class MockWorker : public QObject {
public:
    MockWorker(SessionId session, QString path, std::string token)
        : session_(session), client_(std::move(path)), token_(std::move(token)) {
        client_.setAutoReconnect(false);
        frameTimer_.setTimerType(Qt::PreciseTimer);
        connect(&frameTimer_, &QTimer::timeout, this, [this] { paint(); });
        connect(&metricsTimer_, &QTimer::timeout, this, [this] { sendMetrics(); });
        scriptTimer_.setSingleShot(true);
        lockTimer_.setSingleShot(true);
        connect(&lockTimer_, &QTimer::timeout, this, [this] { remoteLock(true); });
        connect(&controlTimer_, &QTimer::timeout, this, [this] { pollControl(); });
    }

    int start() {
        if (auto s = client_.connectBlocking(5000); !s) {
            log::error("mock-worker", "ipc.connect_failed", {{"reason", s.error().message}});
            return 2;
        }
        auto* conn = client_.connection();
        conn->onMessage<v1::CoreToWorker>(this, [this](const v1::CoreToWorker& m) { onMessage(m); });
        connect(&client_, &ipc::Client::disconnected, this, [this] {
            // Contract: a worker exits when its IPC connection closes (no orphan sessions).
            teardown(false);
            QCoreApplication::exit(0);
        });
        v1::WorkerToCore m;
        auto* h = m.mutable_hello();
        h->set_schema_version(ipc::kSchemaVersion);
        h->set_min_schema_version(ipc::kMinSchemaVersion);
        h->set_session_id(session_.value.toBytes());
        h->set_token(token_);
        h->set_protocol(v1::PROTOCOL_FAKE);
        h->set_worker_version("mock-0.1");
        h->set_pid(static_cast<std::uint32_t>(QCoreApplication::applicationPid()));
        send(m);
        token_.assign(token_.size(), '\0');
        return 0;
    }

private:
    void send(v1::WorkerToCore& m) {
        m.set_schema_version(ipc::kSchemaVersion);
        m.set_session_id(session_.value.toBytes());
        m.set_sequence(++seq_);
        m.set_monotonic_time_ns(frame::monotonicNowNs());
        (void)client_.send(m);
    }

    void state(v1::WorkerConnectionState st, v1::ErrorCode code = v1::ERROR_CODE_OK, const char* text = "",
               bool retryable = false) {
        v1::WorkerToCore m;
        auto* c = m.mutable_connection_state_changed();
        c->set_state(st);
        if (code != v1::ERROR_CODE_OK) {
            c->mutable_error()->set_code(code);
            c->mutable_error()->set_message(text);
        }
        c->set_retryable(retryable);
        c->set_detail(text);
        send(m);
    }

    std::string opt(const char* key) const {
        auto it = connect_.protocol_options().find(key);
        return it == connect_.protocol_options().end() ? std::string() : it->second;
    }

    void onMessage(const v1::CoreToWorker& m) {
        using C = v1::CoreToWorker;
        if (!helloOk_) {
            if (m.command_case() != C::kHelloReply || !m.hello_reply().accepted()) {
                QCoreApplication::exit(3);
                return;
            }
            helloOk_ = true;
            v1::WorkerToCore r;
            r.mutable_worker_ready()->set_protocol(v1::PROTOCOL_FAKE);
            r.mutable_worker_ready()->set_worker_version("mock-0.1");
            r.mutable_worker_ready()->set_engine_version("pattern");
            send(r);
            return;
        }
        switch (m.command_case()) {
            case C::kConnect:
                teardown(true);
                connect_ = m.connect();
                tier_ = connect_.initial_visibility();
                beginConnect();
                break;
            case C::kCertificateDecision:
                if (phase_ != Phase::AwaitIdentity || m.certificate_decision().request_id() != identityReq_) break;
                if (!m.certificate_decision().accept()) {
                    phase_ = Phase::Idle;
                    state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_IDENTITY_MISMATCH, "identity rejected");
                } else {
                    beginAuth();
                }
                break;
            case C::kProvideCredential: {
                if (phase_ != Phase::AwaitCredential || m.provide_credential().request_id() != authReq_) break;
                const auto& pc = m.provide_credential();
                const std::string expected = opt("mock.expect_password");
                const std::string expectedHash = opt("mock.expect_password_sha256");
                bool match = false;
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
                const bool ok = match && opt("mock.auth_fail") != "1";
                if (ok) {
                    becomeConnected();
                } else {
                    phase_ = Phase::Idle;
                    state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_UNAUTHENTICATED, "authentication failed");
                }
                break;
            }
            case C::kDisconnect:
                teardown(true);
                state(v1::WORKER_CONNECTION_STATE_DISCONNECTED, v1::ERROR_CODE_OK, "disconnected by request", false);
                break;
            case C::kSetVisibility:
                tier_ = m.set_visibility().tier();
                targetFps_ = m.set_visibility().target_fps();
                applyTier();
                break;
            case C::kInput: {
                if (phase_ != Phase::Connected) break;
                ++inputEvents_;
                if (m.input().has_keyboard()) m.input().keyboard().pressed() ? ++keysDown_ : (keysDown_ > 0 ? --keysDown_ : 0);
                const std::uint64_t t = m.input().has_keyboard() ? m.input().keyboard().monotonic_time_ns()
                                        : m.input().has_pointer() ? m.input().pointer().monotonic_time_ns() : 0;
                const std::uint64_t now = frame::monotonicNowNs();
                if (t != 0 && now >= t) {
                    latencySumUs_ += (now - t) / 1000;
                    ++latencySamples_;
                }
                break;
            }
            case C::kSetAudioPolicy: {
                const auto& p = m.set_audio_policy().policy();
                record("audio mode=" + std::to_string(static_cast<int>(p.mode())) + " playback=" +
                       (p.playback_enabled() ? "1" : "0") + " volume=" + std::to_string(p.volume()));
                break;
            }
            case C::kClipboardRequest: {  // core fetches the text of an offer we announced
                v1::WorkerToCore r;
                auto* d = r.mutable_clipboard_data();
                d->set_offer_id(m.clipboard_request().offer_id());
                d->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
                auto it = offers_.find(m.clipboard_request().offer_id());
                if (it == offers_.end()) d->mutable_error()->set_code(v1::ERROR_CODE_NOT_FOUND);
                else d->set_data(it->second);
                send(r);
                break;
            }
            case C::kOfferClipboard: {  // explicit paste from the broker: fetch it like a remote would
                v1::WorkerToCore r;
                r.mutable_clipboard_request()->set_offer_id(m.offer_clipboard().offer_id());
                r.mutable_clipboard_request()->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
                r.mutable_clipboard_request()->set_max_bytes(1u << 20);
                send(r);
                break;
            }
            case C::kClipboardData:
                if (m.clipboard_data().error().code() == v1::ERROR_CODE_OK)
                    record("clipboard_received " +
                           QByteArray::fromStdString(m.clipboard_data().data()).toHex().toStdString());
                break;
            case C::kReleaseAllInput:
                ++releases_;
                keysDown_ = 0;
                break;
            case C::kRequestFullRefresh:
                paint();
                break;
            case C::kShutdown: {
                teardown(true);
                v1::WorkerToCore e;
                e.mutable_worker_exiting()->set_exit_code(0);
                e.mutable_worker_exiting()->set_reason("shutdown");
                send(e);
                if (client_.connection()) client_.connection()->flush(500);
                QCoreApplication::exit(0);
                break;
            }
            default:
                break;  // clipboard/audio/window commands: the mock has nothing to do
        }
    }

    void beginConnect() {
        state(v1::WORKER_CONNECTION_STATE_CONNECTING);
        std::string fp = opt("mock.fingerprint");
        if (const std::string file = opt("mock.fingerprint_file"); !file.empty()) {
            QFile f(QString::fromStdString(file));
            if (f.open(QIODevice::ReadOnly)) fp = f.readAll().trimmed().toStdString();
        }
        if (const std::string gate = opt("mock.unreachable_file"); !gate.empty() && QFile::exists(QString::fromStdString(gate))) {
            phase_ = Phase::Idle;
            state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_UNAVAILABLE, "host unreachable (simulated)", true);
            return;
        }
        if (fp.empty()) {
            beginAuth();
            return;
        }
        const std::string pinned = connect_.security().pinned_fingerprint_sha256();
        state(v1::WORKER_CONNECTION_STATE_NEGOTIATING_SECURITY);
        v1::WorkerToCore m;
        auto* o = m.mutable_peer_identity_observed();
        o->mutable_identity()->set_fingerprint_sha256(fp);
        o->mutable_identity()->set_subject("CN=mock");
        o->mutable_identity()->set_encrypted_transport(true);
        o->set_matches_pinned(!pinned.empty() && pinned == fp);
        o->set_changed_from_pinned(!pinned.empty() && pinned != fp);
        if (o->changed_from_pinned()) {  // fail closed (UC-017): report and disconnect
            o->set_request_id(0);
            send(m);
            phase_ = Phase::Idle;
            state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_IDENTITY_MISMATCH, "pinned fingerprint mismatch");
            return;
        }
        identityReq_ = ++reqCounter_;
        o->set_request_id(identityReq_);
        phase_ = Phase::AwaitIdentity;
        send(m);
    }

    void beginAuth() {
        if (opt("mock.expect_password").empty() && opt("mock.expect_password_sha256").empty() &&
            opt("mock.auth_fail") != "1") {
            becomeConnected();
            return;
        }
        state(v1::WORKER_CONNECTION_STATE_AUTHENTICATING);
        v1::WorkerToCore m;
        auto* a = m.mutable_authentication_requested();
        authReq_ = ++reqCounter_;
        a->set_request_id(authReq_);
        a->set_kind(v1::CREDENTIAL_KIND_PASSWORD);
        a->set_username_hint(connect_.username());
        a->set_prompt("mock password");
        phase_ = Phase::AwaitCredential;
        send(m);
    }

    void becomeConnected() {
        const auto num = [&](const char* k, std::uint32_t def) {
            const std::string v = opt(k);
            const long n = v.empty() ? 0 : std::strtol(v.c_str(), nullptr, 10);
            return n > 0 && n <= 4096 ? static_cast<std::uint32_t>(n) : def;
        };
        auto ring = frame::FrameRingWriter::create(frame::makeRingName(session_, ++generation_), num("mock.width", 320),
                                                   num("mock.height", 200), 3);
        if (!ring) {
            state(v1::WORKER_CONNECTION_STATE_FAILED, v1::ERROR_CODE_INTERNAL, "cannot create frame ring");
            return;
        }
        ring_.emplace(std::move(*ring));
        surface_ = SurfaceId::generate();
        v1::WorkerToCore caps;
        auto* c = caps.mutable_capabilities_changed()->mutable_capabilities();
        const std::string capsProto = opt("mock.caps_protocol");
        c->set_protocol(capsProto == "vnc" ? v1::PROTOCOL_VNC : capsProto == "rdp" ? v1::PROTOCOL_RDP : v1::PROTOCOL_FAKE);
        c->set_mode(connect_.session_mode());
        c->mutable_audio()->set_playback(opt("mock.audio") == "1");
        c->mutable_clipboard()->set_text(true);
        c->mutable_input()->set_unicode_text(true);
        c->mutable_input()->set_keysyms(true);
        c->mutable_session()->set_suppress_output(true);
        c->mutable_identity()->set_encrypted_transport(!opt("mock.fingerprint").empty());
        send(caps);
        v1::WorkerToCore sc;
        auto* f = sc.mutable_frame_surface_created();
        f->set_surface_id(surface_.value.toBytes());
        f->set_shm_name(ring_->name());
        f->set_width(ring_->width());
        f->set_height(ring_->height());
        f->set_stride(ring_->stride());
        f->set_pixel_format(v1::PIXEL_FORMAT_BGRX8888);
        f->set_buffer_count(ring_->geometry().bufferCount);
        f->set_shm_size_bytes(ring_->geometry().totalSize);
        f->set_generation(generation_);
        send(sc);
        phase_ = Phase::Connected;
        state(v1::WORKER_CONNECTION_STATE_CONNECTED);
        paint();
        applyTier();
        metricsTimer_.start(static_cast<int>(num("mock.metrics_ms", 1000)));
        if (!opt("mock.control_file").empty()) controlTimer_.start(50);
        if (const std::string v = opt("mock.remote_lock_after_ms"); !v.empty()) lockTimer_.start(std::atoi(v.c_str()));
        scriptTimer_.disconnect();
        if (const std::string v = opt("mock.crash_after_ms"); !v.empty()) {
            connect(&scriptTimer_, &QTimer::timeout, this, [] { std::abort(); });
            scriptTimer_.start(std::atoi(v.c_str()));
        } else if (const std::string d = opt("mock.drop_after_ms"); !d.empty()) {
            connect(&scriptTimer_, &QTimer::timeout, this, [this] {
                teardown(true);
                state(v1::WORKER_CONNECTION_STATE_DISCONNECTED, v1::ERROR_CODE_UNAVAILABLE, "simulated transport drop", true);
            });
            scriptTimer_.start(std::atoi(d.c_str()));
        }
    }

    void applyTier() {
        if (phase_ != Phase::Connected) return;
        int fps = 0;
        switch (tier_) {
            case v1::VISIBILITY_TIER_FOCUSED: fps = 30; break;
            case v1::VISIBILITY_TIER_VISIBLE:
            case v1::VISIBILITY_TIER_UNSPECIFIED: fps = 10; break;
            case v1::VISIBILITY_TIER_THUMBNAIL: fps = 2; break;
            default: fps = 0; break;  // hidden / shielded / disconnected: no output at all
        }
        if (fps != 0 && targetFps_ != 0) fps = static_cast<int>(std::min<std::uint32_t>(targetFps_, 60));
        if (fps == 0) frameTimer_.stop();
        else frameTimer_.start(1000 / fps);
        record("visibility tier=" + std::to_string(static_cast<int>(tier_)) + " fps=" + std::to_string(fps));
    }

    void record(const std::string& line) {
        const std::string path = opt("mock.record_file");
        if (path.empty()) return;
        QFile f(QString::fromStdString(path));
        if (f.open(QIODevice::WriteOnly | QIODevice::Append)) f.write(QByteArray::fromStdString(line) + "\n");
    }

    void remoteLock(bool locked) {
        if (phase_ != Phase::Connected) return;
        v1::WorkerToCore m;
        m.mutable_remote_session_locked()->set_locked(locked);
        send(m);
    }

    void pollControl() {
        QFile f(QString::fromStdString(opt("mock.control_file")));
        if (!f.open(QIODevice::ReadOnly) || !f.seek(controlOffset_)) return;
        while (!f.atEnd()) {
            const QByteArray line = f.readLine();
            if (!line.endsWith('\n')) break;  // partial line: wait for the writer
            controlOffset_ = f.pos();
            const QList<QByteArray> parts = line.trimmed().split(' ');
            if (parts.isEmpty() || phase_ != Phase::Connected) continue;
            if (parts[0] == "clip" && parts.size() == 2) {
                const std::string text = QByteArray::fromHex(parts[1]).toStdString();
                auto id = ipc::generateToken(16);
                if (!id) continue;
                offers_[*id] = text;
                while (offers_.size() > 8) offers_.erase(offers_.begin());
                v1::WorkerToCore m;
                auto* o = m.mutable_clipboard_offer();
                o->set_offer_id(*id);
                auto* fmt = o->add_formats();
                fmt->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
                fmt->set_size_bytes(text.size());
                o->set_total_size_bytes(text.size());
                send(m);
            } else if (parts[0] == "remote_lock" && parts.size() == 2) {
                remoteLock(parts[1] == "1");
            } else if (parts[0] == "drop") {
                teardown(true);
                state(v1::WORKER_CONNECTION_STATE_DISCONNECTED, v1::ERROR_CODE_UNAVAILABLE, "simulated transport drop", true);
                return;
            } else if (parts[0] == "crash") {
                std::abort();
            }
        }
    }

    void paint() {
        if (phase_ != Phase::Connected || !ring_) return;
        auto px = ring_->beginFrame(frame::BeginMode::Discard);
        if (px.empty()) return;
        const std::uint32_t w = ring_->width(), h = ring_->height(), stride = ring_->stride();
        const auto& id = session_.value.bytes;
        ++tick_;
        for (std::uint32_t y = 0; y < h; ++y) {
            auto* row = reinterpret_cast<std::uint8_t*>(px.data()) + std::size_t{y} * stride;
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::uint32_t band = (x * 8 / w);
                const bool bar = ((x + tick_ * 4) % w) < 12;
                row[x * 4 + 0] = bar ? 255 : static_cast<std::uint8_t>(id[band] ^ (y & 0x1f));
                row[x * 4 + 1] = bar ? 255 : id[(band + 5) % 16];
                row[x * 4 + 2] = bar ? 255 : id[(band + 11) % 16];
                row[x * 4 + 3] = 255;
            }
        }
        // Label: first 8 hex digits of the session id, 3x5 font scaled x4.
        const int scale = 4;
        for (int d = 0; d < 8; ++d) {
            const int nib = (id[static_cast<std::size_t>(d / 2)] >> (d % 2 ? 0 : 4)) & 15;
            for (int gy = 0; gy < 5; ++gy)
                for (int gx = 0; gx < 3; ++gx) {
                    const bool on = kGlyphs[nib][gy * 3 + gx] == '1';
                    for (int sy = 0; sy < scale; ++sy)
                        for (int sx = 0; sx < scale; ++sx) {
                            const std::uint32_t x = static_cast<std::uint32_t>(8 + d * 4 * scale + gx * scale + sx);
                            const std::uint32_t y = static_cast<std::uint32_t>(8 + gy * scale + sy);
                            if (x >= w || y >= h) continue;
                            auto* p = reinterpret_cast<std::uint8_t*>(px.data()) + std::size_t{y} * stride + x * 4;
                            p[0] = p[1] = p[2] = on ? 255 : 0;
                        }
                }
        }
        if (!ring_->publish({}, true)) return;
        ++frames_;
        v1::WorkerToCore m;
        auto* f = m.mutable_frame_ready();
        f->set_surface_id(surface_.value.toBytes());
        f->set_frame_sequence(ring_->publishedFrame());
        f->set_full(true);
        f->set_generation(generation_);
        f->set_capture_time_ns(frame::monotonicNowNs());
        send(m);
    }

    void sendMetrics() {
        v1::WorkerToCore m;
        auto* x = m.mutable_metrics_updated();
        x->set_frames_decoded(frames_);
        x->set_frames_published(frames_);
        x->set_bytes_sent(inputEvents_);
        x->set_bytes_received(releases_);
        x->set_input_latency_us_avg(latencySamples_ ? static_cast<std::uint32_t>(latencySumUs_ / latencySamples_) : 0);
        latencySumUs_ = latencySamples_ = 0;
        x->set_current_fps_x10(frameTimer_.isActive() ? static_cast<std::uint32_t>(10000 / std::max(1, frameTimer_.interval())) : 0);
        send(m);
    }

    void teardown(bool announce) {
        frameTimer_.stop();
        metricsTimer_.stop();
        scriptTimer_.stop();
        lockTimer_.stop();
        keysDown_ = 0;  // release everything on disconnect
        if (ring_) {
            if (announce) {
                v1::WorkerToCore m;
                m.mutable_frame_surface_destroyed()->set_surface_id(surface_.value.toBytes());
                m.mutable_frame_surface_destroyed()->set_generation(generation_);
                send(m);
            }
            ring_.reset();
        }
        phase_ = Phase::Idle;
    }

    enum class Phase { Idle, AwaitIdentity, AwaitCredential, Connected };
    SessionId session_;
    ipc::Client client_;
    std::string token_;
    bool helloOk_ = false;
    std::uint64_t seq_ = 0;
    v1::Connect connect_;
    Phase phase_ = Phase::Idle;
    std::uint64_t reqCounter_ = 0, identityReq_ = 0, authReq_ = 0;
    std::optional<frame::FrameRingWriter> ring_;
    SurfaceId surface_;
    std::uint64_t generation_ = 0;
    v1::VisibilityTier tier_ = v1::VISIBILITY_TIER_VISIBLE;
    std::uint32_t targetFps_ = 0;
    QTimer frameTimer_, metricsTimer_, scriptTimer_, lockTimer_, controlTimer_;
    qint64 controlOffset_ = 0;
    std::map<std::string, std::string> offers_;  // announced offer id -> text
    std::uint64_t latencySumUs_ = 0, latencySamples_ = 0;
    std::uint32_t tick_ = 0;
    std::uint64_t frames_ = 0, inputEvents_ = 0, releases_ = 0;
    int keysDown_ = 0;
};

std::string unhex(const std::string& hex) {
    std::string out;
    auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        const int a = v(hex[i]), b = v(hex[i + 1]);
        if (a < 0 || b < 0) return {};
        out.push_back(static_cast<char>((a << 4) | b));
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    log::setProcessName("rws-mock-worker");
    QString ipcPath;
    std::optional<SessionId> session;
    bool tokenStdin = false;
    const QStringList args = app.arguments();
    for (int i = 1; i < args.size(); ++i) {
        if (args[i] == "--session-id" && i + 1 < args.size()) session = SessionId::parse(args[++i].toStdString());
        else if (args[i] == "--ipc" && i + 1 < args.size()) ipcPath = args[++i];
        else if (args[i] == "--token-stdin") tokenStdin = true;
    }
    if (!session || ipcPath.isEmpty() || !tokenStdin) {
        std::fprintf(stderr, "usage: rws-mock-worker --session-id <uuid> --ipc <socket> --token-stdin\n");
        return 64;
    }
    std::string hex;
    std::getline(std::cin, hex);
    std::string token = unhex(hex);
    hex.assign(hex.size(), '\0');
    if (token.empty()) return 65;
    MockWorker worker(*session, ipcPath, std::move(token));
    if (int rc = worker.start(); rc != 0) return rc;
    return app.exec();
}
