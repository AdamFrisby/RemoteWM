// remotewm-stream-worker: client side of the RemoteWM native stream (ADR 0013), one session per process, speaking the
// standard worker contract (docs/protocol/worker-launch.md) exactly like remotewm-vnc-worker / remotewm-rdp-worker:
//   remotewm-stream-worker --session-id <uuid> --ipc <socket-path> --token-stdin
// Connect.host/port = the sender; Connect.protocol_options (all non-secret):
//   stream.transport      udp (default) | quic
//   stream.codec          tiles-lz4 | tiles-zstd | h264 | hevc | av1     (requested; the sender may refuse)
//   stream.bitrate_kbps / stream.max_fps
//   stream.hw_decode      true (default) | false        stream.decode_threads (default 4)
//   stream.psk_file       udp prototype only: 32-byte key file (0600). Without it the worker asks core for the session
//                         secret with AuthenticationRequested(PASSWORD) and receives it over the one-shot descriptor.
//   stream.cert / stream.key   quic: own certificate + 0600 key; the sender's pin is
//   Connect.security.pinned_fingerprint_sha256 stream.cc / stream.video_streams / stream.input_datagrams   quic tuning
//   (see remotewm/stream/quic_transport.h) stream.timing_log     path: one JSON line per decoded frame with every
//   pipeline timestamp stream.shared_clock   true (lab only): stamp frames with the SENDER's capture time (both ends
//   share
//                         CLOCK_MONOTONIC); default: the worker's own receive time, like the other workers
// Threads: the Qt main thread owns IPC; the engine thread owns the socket, the session, the decoder and the frame ring.
// The engine never blocks on core; input reaches it through a mutex-protected queue and an eventfd.
#ifdef _WIN32
#include <windows.h>
// after windows.h
#include <timeapi.h>

#include "shared_video_win.h"
#endif

#include <QCoreApplication>
#include <QTimer>
#include <atomic>
#include <cstdio>
#include <deque>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "common.pb.h"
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
#include "remotewm/stream/session.h"
#include "remotewm/stream/transport_factory.h"
#include "remotewm/vault/credential_delivery.h"
#include "worker_control.pb.h"

using namespace remotewm;
namespace st = remotewm::stream;

namespace {
namespace pb = remotewm::v1;
constexpr const char* kLog = "stream.worker";
constexpr const char* kWorkerVersion = "0.1.0";
// Not yet in common.proto (owned by core): the exact patch is in workers/stream/README.md ("Core integration").
constexpr auto kProtocolRemoteWMStream = static_cast<pb::Protocol>(4);

template <typename F>
void toMain(F&& f) {
    QMetaObject::invokeMethod(QCoreApplication::instance(), std::forward<F>(f), Qt::QueuedConnection);
}

std::string opt(const pb::Connect& c, const char* k, const std::string& def = {}) {
    auto it = c.protocol_options().find(k);
    return it == c.protocol_options().end() ? def : it->second;
}
bool optTrue(const pb::Connect& c, const char* k, bool def) {
    const std::string v = opt(c, k);
    return v.empty() ? def : (v == "true" || v == "1");
}

class Worker;

// ---------------------------------------------------------------------------------------------------- engine ------
class Engine final : public st::FrameSink {
public:
    Engine(Worker& w, st::TransportSpec spec, st::ReceiverConfig rc, std::string timingLog, bool sharedClock)
        : worker_(w),
          spec_(std::move(spec)),
          rc_(std::move(rc)),
          timingPath_(std::move(timingLog)),
          sharedClock_(sharedClock) {}
    ~Engine() override { stop(); }

    void start() {
        thread_ = std::thread([this] { run(); });
    }
    void stop() {
        stop_ = true;
        wake();
        if (thread_.joinable())
            thread_.join();
    }
    void post(st::InputEvent e) {
        {
            std::lock_guard lk(m_);
            input_.push_back(e);
        }
        wake();
    }
    void requestKeyframe() {
        keyReq_ = true;
        wake();
    }

    // stats (read from the Qt thread)
    std::atomic<std::uint64_t> published{0}, decoded{0}, dropped{0}, bytesIn{0}, bytesOut{0}, rttNs{0}, decodeUsAvg{0},
        inputLatUs{0};
    std::atomic<st::Codec> videoCodec{st::Codec::None};
    std::atomic<std::uint32_t> captureUs{0}, encodeUs{0}, receiveUs{0};

    // FrameSink (engine thread)
    std::optional<st::DecodeTarget> beginFrame(std::uint32_t w, std::uint32_t h, bool preserve) override;
    void publish(const st::DecodeResult& r, st::FrameTiming& t) override;
    void cursorShape(std::uint16_t w, std::uint16_t h, std::uint16_t hx, std::uint16_t hy,
                     std::span<const std::uint8_t> bgra) override;
    // The controller draws its own cursor (zero-latency pointer); only visibility changes are forwarded.
    void cursorPosition(std::int32_t, std::int32_t, bool visible) override;
    void consoleState(std::uint8_t flags) override;

private:
    void run();
    void wake() { posix::signalWake(wake_); }
    void writeTiming(const st::FrameTiming& t);

    Worker& worker_;
    st::TransportSpec spec_;
    st::ReceiverConfig rc_;
    std::string timingPath_;
    bool sharedClock_ = false;
    int cursorVisible_ = -1;  // -1 unknown
    std::ofstream timing_;
    std::thread thread_;
    std::atomic<bool> stop_{false}, keyReq_{false};
    posix::WakeFd wake_ = [] {
        posix::WakeFd w;
        (void)posix::openWake(w);  // eventfd on Linux, a loopback socket pair on Windows
        return w;
    }();
    std::mutex m_;
    std::deque<st::InputEvent> input_;
    std::optional<frame::FrameRingWriter> writer_;
#ifdef _WIN32
    st::SharedVideo sharedVideo_;
#endif
    std::uint64_t generation_ = 0;
};

// ---------------------------------------------------------------------------------------------------- worker ------
class Worker {
public:
    Worker(SessionId s, QString path, std::string token)
        : session_(s), client_(std::move(path)), token_(std::move(token)) {}

    int run() {
        client_.setAutoReconnect(false);
        if (auto s = client_.connectBlocking(5000); !s) {
            log::error(kLog, "worker.ipc_connect_failed", {{"error", s.error().message}});
            return 3;
        }
        QObject::connect(&client_, &ipc::Client::messageReceived, qApp, [this](const QByteArray& p) { onPayload(p); });
        QObject::connect(&client_, &ipc::Client::disconnected, qApp, [this] { shutdown(0, "ipc closed", false); });
        QObject::connect(&client_, &ipc::Client::protocolError, qApp,
                         [this](const QString&) { shutdown(4, "ipc protocol error", false); });
        pb::WorkerToCore m;
        auto* h = m.mutable_hello();
        h->set_schema_version(ipc::kSchemaVersion);
        h->set_min_schema_version(ipc::kMinSchemaVersion);
        h->set_session_id(session_.value.toBytes());
        h->set_token(token_);
        h->set_protocol(kProtocolRemoteWMStream);
        h->set_worker_version(kWorkerVersion);
        h->set_pid(platform::processId());
        h->set_accepts_fd_credentials(true);
        h->set_publishes_fd_rings(true);
        stamp(m);
#if defined(_WIN32) || defined(__linux__)
        if (auto restricted = platform::restrictProtocolWorker(); !restricted) {
            log::error(kLog, "worker.sandbox_failed", {{"reason", restricted.error().message}});
            std::fill(token_.begin(), token_.end(), '\0');
            std::fill(h->mutable_token()->begin(), h->mutable_token()->end(), '\0');
            return 1;
        }
#endif
        (void)client_.sendSensitive(m);
        std::fill(h->mutable_token()->begin(), h->mutable_token()->end(), '\0');
        std::fill(token_.begin(), token_.end(), '\0');
        metrics_.setInterval(1000);
        QObject::connect(&metrics_, &QTimer::timeout, qApp, [this] { sendMetrics(); });
        QTimer::singleShot(10000, qApp, [this] {
            if (!helloAccepted_)
                shutdown(5, "no hello reply", false);
        });
        return QCoreApplication::exec();
    }

    // ---- from the engine thread (queued to the Qt thread) ----
    void postSurface(std::shared_ptr<vault::UniqueFd> fd, std::uint32_t w, std::uint32_t h, std::uint32_t stride,
                     std::uint64_t bytes, std::uint64_t gen, std::uint64_t oldGen) {
        toMain([=, this] {
            pb::WorkerToCore m;
            auto* s = m.mutable_frame_surface_created();
            s->set_surface_id(surfaceId_.value.toBytes());
            s->set_ring_fd_attached(true);
            s->set_width(w);
            s->set_height(h);
            s->set_stride(stride);
            s->set_pixel_format(pb::PIXEL_FORMAT_BGRX8888);
            s->set_buffer_count(3);
            s->set_shm_size_bytes(bytes);
            s->set_generation(gen);
            const int f = fd->get();
            send(m, std::span<const int>(&f, 1));
            if (oldGen) {
                pb::WorkerToCore r;
                auto* rr = r.mutable_remote_desktop_resized();
                rr->set_surface_id(surfaceId_.value.toBytes());
                rr->set_width(w);
                rr->set_height(h);
                send(r);
                pb::WorkerToCore d;
                d.mutable_frame_surface_destroyed()->set_surface_id(surfaceId_.value.toBytes());
                d.mutable_frame_surface_destroyed()->set_generation(oldGen);
                send(d);
            }
            announcedGen_ = gen;
        });
    }
    void postFrame(std::uint64_t gen, std::uint64_t seq, std::vector<frame::Rect> rects, bool full,
                   std::uint64_t captureNs) {
        {
            std::lock_guard lk(frameMu_);
            if (framePending_) {  // coalesce, latest wins, damage unknown => full
                pend_ = {gen, seq, {}, true, captureNs};
                return;
            }
            framePending_ = true;
            pend_ = {gen, seq, std::move(rects), full, captureNs};
        }
        toMain([this] { flushFrame(); });
    }
    void postCursor(std::uint16_t w, std::uint16_t h, std::uint16_t hx, std::uint16_t hy, std::string bgra) {
        toMain([=, this, bgra = std::move(bgra)]() mutable {
            pb::WorkerToCore m;
            auto* c = m.mutable_cursor_changed();
            c->set_surface_id(surfaceId_.value.toBytes());
            auto* s = c->mutable_shape();
            s->set_width(w);
            s->set_height(h);
            s->set_hotspot_x(hx);
            s->set_hotspot_y(hy);
            s->set_bgra(std::move(bgra));
            m.SerializeToString(&lastCursor_);
            send(m);
        });
    }
    void postCursorHidden(bool hidden) {
        toMain([=, this] {
            if (hidden) {
                pb::WorkerToCore m;
                auto* c = m.mutable_cursor_changed();
                c->set_surface_id(surfaceId_.value.toBytes());
                c->set_hidden(true);
                send(m);
            } else if (!lastCursor_.empty()) {  // visible again: the last shape
                pb::WorkerToCore m;
                if (m.ParseFromString(lastCursor_))
                    send(m);
            }
        });
    }
    // ADR 0014: the endpoint's console (lock screen, logon screen, secure desktop) as the sender reports it.
    void postConsoleState(std::uint8_t flags) {
        toMain([=, this] {
            lastConsole_ = flags;
            sendConsole();
        });
    }
    void postState(pb::WorkerConnectionState s, std::string detail) {
        toMain([=, this] { sendState(s, detail); });
    }

private:
    struct Pending {
        std::uint64_t gen = 0, seq = 0;
        std::vector<frame::Rect> rects;
        bool full = false;
        std::uint64_t captureNs = 0;
    };

    void stamp(pb::WorkerToCore& m) {
        m.set_schema_version(ipc::kSchemaVersion);
        m.set_session_id(session_.value.toBytes());
        m.set_sequence(++seq_);
        m.set_monotonic_time_ns(frame::monotonicNowNs());
    }
    void send(pb::WorkerToCore& m, std::span<const int> fds = {}) {
        stamp(m);
        (void)(fds.empty() ? client_.send(m) : client_.sendWithFds(m, fds));
    }
    void sendState(pb::WorkerConnectionState s, const std::string& detail = {}) {
        pb::WorkerToCore m;
        m.mutable_connection_state_changed()->set_state(s);
        m.mutable_connection_state_changed()->set_detail(detail);
        send(m);
        // Core resets the console state when a session (re)connects; the first Status usually arrives during the
        // handshake, before CONNECTED, so the last known state is repeated after it.
        if (s == pb::WORKER_CONNECTION_STATE_CONNECTED)
            sendConsole();
    }
    void sendConsole() {
        if (lastConsole_ < 0)
            return;
        const auto flags = static_cast<std::uint8_t>(lastConsole_);
        pb::WorkerToCore m;
        auto* l = m.mutable_remote_session_locked();
        l->set_locked((flags & (st::kStatusLocked | st::kStatusNoUser)) != 0);
        l->set_console_state(st::consoleStateName(flags));
        send(m);
    }
    int lastConsole_ = -1;  // ADR 0014: console bits of the sender's last Status (-1: none yet)

    void onPayload(const QByteArray& payload) {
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
            m.mutable_worker_ready()->set_protocol(kProtocolRemoteWMStream);
            m.mutable_worker_ready()->set_worker_version(kWorkerVersion);
            m.mutable_worker_ready()->set_engine_version("remotewm-stream 1 (libs/stream)");
            send(m);
            sendState(pb::WORKER_CONNECTION_STATE_IDLE);
            metrics_.start();
            return;
        }
        switch (c.command_case()) {
            case pb::CoreToWorker::kConnect:
                onConnect(c.connect());
                break;
            case pb::CoreToWorker::kProvideCredential:
                onCredential(*c.mutable_provide_credential(), fds);
                break;
            case pb::CoreToWorker::kDisconnect:
                stopEngine();
                sendState(pb::WORKER_CONNECTION_STATE_DISCONNECTED);
                break;
            case pb::CoreToWorker::kRequestFullRefresh:
                if (engine_)
                    engine_->requestKeyframe();
                break;
            case pb::CoreToWorker::kReleaseAllInput:
                if (engine_) {
                    st::InputEvent e;
                    e.kind = st::InputKind::ReleaseAll;
                    engine_->post(e);
                }
                break;
            case pb::CoreToWorker::kInput:
                onInput(c.input());
                break;
            case pb::CoreToWorker::kShutdown:
                shutdown(0, "shutdown requested", true);
                break;
            case pb::CoreToWorker::kRequestResolution: {  // the sender owns the desktop size in this prototype
                pb::WorkerToCore m;
                auto* r = m.mutable_display_request_result();
                r->set_applied(false);
                r->mutable_error()->set_code(pb::ERROR_CODE_UNSUPPORTED);
                r->mutable_error()->set_message("resize is not implemented by the stream prototype");
                send(m);
                break;
            }
            default:
                break;
        }
    }

    void onConnect(const pb::Connect& c) {
        stopEngine();
        spec_ = {};
        spec_.kind = opt(c, "stream.transport", "udp");
        spec_.host = c.host();
        spec_.port = static_cast<std::uint16_t>(c.port() ? std::min<std::uint32_t>(c.port(), 65535) : 47700);
        spec_.quic.certFile = opt(c, "stream.cert");
        spec_.quic.keyFile = opt(c, "stream.key");
        spec_.quic.peerFingerprintSha256 = c.security().pinned_fingerprint_sha256();
        spec_.quic.cc = opt(c, "stream.cc", "cubic");
        spec_.quic.videoStreams = optTrue(c, "stream.video_streams", false);
        spec_.quic.inputDatagrams = optTrue(c, "stream.input_datagrams", false);
        rc_ = {};
        rc_.hardwareDecode = optTrue(c, "stream.hw_decode", true);
        rc_.decodeThreads = static_cast<std::uint32_t>(std::stoul(opt(c, "stream.decode_threads", "4")));
        if (auto codec = st::parseCodecName(opt(c, "stream.codec")))
            rc_.request.codec = *codec;
        rc_.request.bitrateKbps = static_cast<std::uint32_t>(std::stoul(opt(c, "stream.bitrate_kbps", "0")));
        rc_.request.maxFps = static_cast<std::uint16_t>(std::stoul(opt(c, "stream.max_fps", "0")));
        rc_.request.serial = 1;
        rc_.inputReliable = st::reliableControl(spec_);
        rc_.configReliable = spec_.kind == "quic";
        timingLog_ = opt(c, "stream.timing_log");
        sharedClock_ = optTrue(c, "stream.shared_clock", false);
        sendState(pb::WORKER_CONNECTION_STATE_CONNECTING);
        if (spec_.kind == "udp") {
            if (const std::string f = opt(c, "stream.psk_file"); !f.empty()) {
                auto k = st::readKeyFile(f);
                if (!k) {
                    failConnect(k.error().message);
                    return;
                }
                spec_.psk = std::move(*k);
            } else {  // the session secret comes from core over the one-shot credential descriptor
                credRequest_ = ++credSeq_;
                pb::WorkerToCore m;
                m.mutable_authentication_requested()->set_request_id(credRequest_);
                m.mutable_authentication_requested()->set_kind(pb::CREDENTIAL_KIND_PASSWORD);
                m.mutable_authentication_requested()->set_prompt("RemoteWM stream session secret");
                sendState(pb::WORKER_CONNECTION_STATE_AUTHENTICATING);
                send(m);
                return;
            }
        }
        startEngine();
    }

    void onCredential(pb::ProvideCredential& c, ipc::ReceivedFds& fds) {
        auto secret = vault::receiveCredential(c, fds, vault::InlineSecretPolicy::Forbid);
        if (c.request_id() != credRequest_ || !secret) {
            failConnect("no session secret");
            return;
        }
        credRequest_ = 0;
        std::vector<std::uint8_t> key;
        const auto* p = reinterpret_cast<const unsigned char*>(secret->data());
        if (secret->size() == 32)
            key.assign(p, p + 32);
        else if (secret->size() == 64) {
            key.resize(32);
            auto nib = [](unsigned char ch) { return ch <= '9' ? ch - '0' : (ch | 0x20) - 'a' + 10; };
            for (int i = 0; i < 32; ++i)
                key[i] = static_cast<std::uint8_t>(nib(p[2 * i]) << 4 | nib(p[2 * i + 1]));
        } else {
            failConnect("session secret must be 32 bytes or 64 hex digits");
            return;
        }
        spec_.psk = std::move(key);
        startEngine();
    }

    void failConnect(const std::string& why) {
        pb::WorkerToCore m;
        auto* s = m.mutable_connection_state_changed();
        s->set_state(pb::WORKER_CONNECTION_STATE_FAILED);
        s->mutable_error()->set_code(pb::ERROR_CODE_UNAUTHENTICATED);
        s->mutable_error()->set_message(why);
        send(m);
    }

    void startEngine() {
        engine_ = std::make_unique<Engine>(*this, spec_, rc_, timingLog_, sharedClock_);
        std::fill(spec_.psk.begin(), spec_.psk.end(), 0);
        engine_->start();
    }
    void stopEngine() {
        if (!engine_)
            return;
        engine_.reset();
        if (announcedGen_) {
            pb::WorkerToCore d;
            d.mutable_frame_surface_destroyed()->set_surface_id(surfaceId_.value.toBytes());
            d.mutable_frame_surface_destroyed()->set_generation(announcedGen_);
            send(d);
            announcedGen_ = 0;
        }
    }

    void onInput(const pb::InputEnvelope& in) {
        if (!engine_)
            return;
        const std::uint64_t now = frame::monotonicNowNs();
        if (in.has_release_all()) {
            st::InputEvent e;
            e.kind = st::InputKind::ReleaseAll;
            e.tNs = now;
            engine_->post(e);
            return;
        }
        if (in.has_keyboard()) {
            const auto& k = in.keyboard();
            if (k.repeat())
                return;  // the sender's X server generates autorepeat from the held key
            st::InputEvent e;
            e.kind = st::InputKind::Key;
            e.pressed = k.pressed();
            e.a = static_cast<std::int32_t>(k.keysym());
            e.b = static_cast<std::int32_t>(k.platform_scancode());
            // The physical key as a set-1 scancode (Windows senders inject scancodes; keysym 0 is common for
            // synthetic / offscreen controllers, which only know the HID usage).
            if (const auto sc = input::usageToRdpScancode(k.physical_usage()))
                e.c = sc->code | (sc->extended ? 0x100u : 0u) | (sc->extended1 ? 0x200u : 0u);
            if (e.a == 0)
                e.a = static_cast<std::int32_t>(input::usageToKeysym(k.physical_usage()));
            e.tNs = now;
            engine_->post(e);
        } else if (in.has_pointer()) {
            const auto& p = in.pointer();
            if (p.relative())
                return;
            st::InputEvent e;
            e.kind = st::InputKind::PointerAbs;
            e.a = p.x();
            e.b = p.y();
            e.c = p.buttons();
            e.tNs = now;
            engine_->post(e);
            if (p.wheel_delta_x() || p.wheel_delta_y()) {
                st::InputEvent w;
                w.kind = st::InputKind::Wheel;
                w.a = p.wheel_delta_x();
                w.b = p.wheel_delta_y();
                w.tNs = now;
                engine_->post(w);
            }
        }
    }

    void flushFrame() {
        Pending p;
        {
            std::lock_guard lk(frameMu_);
            framePending_ = false;
            p = std::move(pend_);
        }
        if (p.gen != announcedGen_)
            return;
        pb::WorkerToCore m;
        auto* f = m.mutable_frame_ready();
        f->set_surface_id(surfaceId_.value.toBytes());
        f->set_frame_sequence(p.seq);
        f->set_generation(p.gen);
        f->set_full(p.full);
        for (const auto& r : p.rects) {
            auto* pr = f->add_dirty_rects();
            pr->set_x(static_cast<std::int32_t>(r.x));
            pr->set_y(static_cast<std::int32_t>(r.y));
            pr->set_width(r.width);
            pr->set_height(r.height);
        }
        f->set_capture_time_ns(p.captureNs);
        send(m);
    }

    void sendMetrics() {
        if (!engine_)
            return;
        pb::WorkerToCore m;
        auto* x = m.mutable_metrics_updated();
        const std::uint64_t pubd = engine_->published.load();
        x->set_frames_decoded(engine_->decoded.load());
        x->set_frames_published(pubd);
        x->set_frames_dropped(engine_->dropped.load());
        x->set_bytes_received(engine_->bytesIn.load());
        x->set_bytes_sent(engine_->bytesOut.load());
        x->set_round_trip_ms(static_cast<std::uint32_t>(engine_->rttNs.load() / 1'000'000));
        x->set_decode_time_us_avg(static_cast<std::uint32_t>(engine_->decodeUsAvg.load()));
        x->set_input_latency_us_avg(static_cast<std::uint32_t>(engine_->inputLatUs.load()));
        x->set_current_fps_x10(static_cast<std::uint32_t>((pubd - lastPublished_) * 10));
        const auto codec = engine_->videoCodec.load();
        if (codec != st::Codec::None) {
            x->set_video_codec(st::codecName(codec));
            x->set_damage_to_capture_us(engine_->captureUs.load());
            x->set_capture_to_encode_us(engine_->encodeUs.load());
            x->set_receive_span_us(engine_->receiveUs.load());
        }
        lastPublished_ = pubd;
        send(m);
    }

    void shutdown(int code, const char* reason, bool notify) {
        if (exiting_)
            return;
        exiting_ = true;
        metrics_.stop();
        engine_.reset();
        if (notify && client_.isConnected()) {
            pb::WorkerToCore m;
            m.mutable_worker_exiting()->set_exit_code(code);
            m.mutable_worker_exiting()->set_reason(reason);
            send(m);
            if (auto* c = client_.connection())
                c->flush(500);
        }
        QCoreApplication::exit(code);
    }

    SessionId session_;
    SurfaceId surfaceId_ = SurfaceId::generate();
    ipc::Client client_;
    std::string token_;
    QTimer metrics_;
    bool helloAccepted_ = false, exiting_ = false;
    std::uint64_t seq_ = 0, announcedGen_ = 0, lastPublished_ = 0, credRequest_ = 0, credSeq_ = 0;
    st::TransportSpec spec_;
    st::ReceiverConfig rc_;
    std::string timingLog_;
    bool sharedClock_ = false;
    std::string lastCursor_;  // serialized last CursorChanged{shape}
    std::unique_ptr<Engine> engine_;
    std::mutex frameMu_;
    bool framePending_ = false;
    Pending pend_;
};

// ---------------------------------------------------------------------------------------------- engine impl ------
void Engine::run() {
    auto tr = st::makeClientTransport(spec_);
    std::fill(spec_.psk.begin(), spec_.psk.end(), 0);
    if (!tr) {
        worker_.postState(pb::WORKER_CONNECTION_STATE_FAILED, tr.error().message);
        return;
    }
    st::Transport& t = **tr;
    st::ReceiverSession session(t, rc_, *this);
    std::uint64_t lastFromSender = st::nowNs();
    t.setHandler([&](std::span<const std::uint8_t> m) {
        lastFromSender = st::nowNs();
        session.onMessage(m);
    });
    if (!timingPath_.empty())
        timing_.open(timingPath_, std::ios::out | std::ios::trunc);
    session.setTimingCallback([this](const st::FrameTiming& ft) {
        const auto elapsedUs = [](std::uint64_t begin, std::uint64_t end) -> std::uint32_t {
            if (!begin || begin > end)
                return 0;
            return static_cast<std::uint32_t>(std::min<std::uint64_t>((end - begin) / 1000, UINT32_MAX));
        };
        captureUs = elapsedUs(ft.damageNs, ft.captureNs);
        encodeUs = elapsedUs(ft.captureNs, ft.encodeDoneNs);
        receiveUs = elapsedUs(ft.firstRecvNs, ft.completeNs);
        videoCodec = ft.codec;
        writeTiming(ft);
    });
    worker_.postState(pb::WORKER_CONNECTION_STATE_NEGOTIATING_SECURITY, t.describe());
    bool up = false;
    const std::uint64_t deadline = st::nowNs() + 10'000'000'000ull;
    std::uint64_t lastStats = 0;
    while (!stop_) {
        const std::uint64_t now = st::nowNs();
        std::uint64_t next = std::min({t.nextTimeoutNs(), up ? session.nextTimeoutNs() : UINT64_MAX, now + 5'000'000});
        const std::uint64_t wait = next > now ? next - now : 0;  // ns resolution (QUIC pacing / NACK timers)
#ifdef _WIN32
        // WSAPoll: millisecond timeouts (rounded up; timeBeginPeriod(1) in main keeps them close to 1 ms).
        net::PollFd p[2] = {net::pollFd(t.fd(), POLLIN), net::pollFd(wake_.readFd, POLLIN)};
        net::poll(p, 2, static_cast<int>((wait + 999'999) / 1'000'000));
#else
        pollfd p[2] = {{t.fd(), POLLIN, 0}, {wake_.readFd, POLLIN, 0}};
        const timespec ts{static_cast<time_t>(wait / 1'000'000'000ull), static_cast<long>(wait % 1'000'000'000ull)};
        ::ppoll(p, 2, &ts, nullptr);
#endif
        if (p[0].revents & POLLIN)
            t.onReadable();
        if (t.nextTimeoutNs() <= st::nowNs())
            t.onTimeout();
        if (t.failed()) {
            worker_.postState(pb::WORKER_CONNECTION_STATE_FAILED, t.failure());
            return;
        }
        if (!up && t.established()) {
            up = true;
            worker_.postState(pb::WORKER_CONNECTION_STATE_CONNECTED, t.describe());
        }
        // The sender sends a Status at least every 20 ms: 5 s of silence means it is gone (host restarted, network
        // lost). Reported as a retryable disconnect so core reconnects (and re-arms a session on the companion).
        if (up && st::nowNs() - lastFromSender > 5'000'000'000ull) {
            worker_.postState(pb::WORKER_CONNECTION_STATE_DISCONNECTED, "the sender stopped answering (5 s)");
            return;
        }
        if (!up && st::nowNs() > deadline) {
            worker_.postState(pb::WORKER_CONNECTION_STATE_FAILED, "no answer from the sender (handshake timeout)");
            return;
        }
        if (p[1].revents & POLLIN)
            posix::drainWake(wake_);
        std::deque<st::InputEvent> in;
        {
            std::lock_guard lk(m_);
            in.swap(input_);
        }
        if (up) {
            for (auto& e : in)
                session.sendInput(e);
            if (keyReq_.exchange(false))
                session.requestKeyframe();
            session.tick(st::nowNs());
        }
        t.flush();
        if (st::nowNs() - lastStats > 250'000'000) {
            lastStats = st::nowNs();
            const auto s = session.stats();
            const auto tstats = t.stats();
            decoded = s.framesDecoded;
            dropped = s.framesDropped;
            bytesIn = tstats.bytesReceived;
            bytesOut = tstats.bytesSent;
            rttNs = s.rttNs ? s.rttNs : tstats.smoothedRttNs;
            decodeUsAvg = s.framesDecoded ? s.decodeNsTotal / s.framesDecoded / 1000 : 0;
            inputLatUs = s.lastInputAckLatencyNs / 1000;
        }
    }
}

std::optional<st::DecodeTarget> Engine::beginFrame(std::uint32_t w, std::uint32_t h, bool preserve) {
    if (!writer_ || writer_->width() != w || writer_->height() != h) {
        auto created = frame::FrameRingWriter::createMemfd(w, h, 3, frame::PixelFormat::Bgrx8888);
        if (!created)
            return std::nullopt;
        auto dup = created->dupFd();
        if (!dup)
            return std::nullopt;
        const std::uint64_t oldGen = writer_ ? generation_ : 0;
        writer_.emplace(std::move(*created));
        ++generation_;
        worker_.postSurface(std::make_shared<vault::UniqueFd>(*dup), w, h, writer_->stride(),
                            writer_->geometry().totalSize, generation_, oldGen);
    }
    auto span = writer_->beginFrame(preserve ? frame::BeginMode::PreserveLatest : frame::BeginMode::Discard);
    if (span.empty())
        return std::nullopt;
    st::DecodeTarget target{reinterpret_cast<std::uint8_t*>(span.data()), writer_->stride(), w, h};
#ifdef _WIN32
    sharedVideo_.prepare(target, *writer_, preserve);
#endif
    return target;
}

void Engine::publish(const st::DecodeResult& r, st::FrameTiming& t) {
    std::vector<frame::Rect> raw;
    raw.reserve(r.damage.size());
    for (const auto& d : r.damage)
        raw.push_back(frame::Rect{d.x, d.y, d.w, d.h});
    // Tile codecs report one rectangle per 64x64 tile: coalesce to <= kMaxDirtyRects (FrameReady carries at most
    // that many; core ignores a FrameReady with more), or "full" when that covers most of the frame anyway.
    const auto dmg = frame::normalizeDamage(raw, r.full, writer_->width(), writer_->height());
    std::vector<frame::Rect> rects = dmg.full ? std::vector<frame::Rect>{} : dmg.rects;
    const bool full = dmg.full;
    frame::PublishInfo info;
#ifdef _WIN32
    info.texture = sharedVideo_.texture();
#endif
    // The shell shows now - timestamp as frame age: the sender's capture time is only comparable on a shared clock
    // (lab); otherwise the moment the frame's first datagram arrived here, as the VNC/RDP workers do.
    const std::uint64_t stampNs = sharedClock_ ? t.captureNs : (t.firstRecvNs ? t.firstRecvNs : st::nowNs());
    info.timestampNs = stampNs;
    if (!writer_->publish(rects, full, info))
        return;
    t.publishNs = st::nowNs();
    published.fetch_add(1);
    worker_.postFrame(generation_, writer_->publishedFrame(), std::move(rects), full, stampNs);
}

void Engine::cursorPosition(std::int32_t, std::int32_t, bool visible) {
    const int v = visible ? 1 : 0;
    if (v == cursorVisible_)
        return;
    const bool wasKnown = cursorVisible_ >= 0;
    cursorVisible_ = v;
    if (!visible || wasKnown)
        worker_.postCursorHidden(!visible);
}

void Engine::consoleState(std::uint8_t flags) {
    worker_.postConsoleState(flags);
}

void Engine::cursorShape(std::uint16_t w, std::uint16_t h, std::uint16_t hx, std::uint16_t hy,
                         std::span<const std::uint8_t> bgra) {
    worker_.postCursor(w, h, hx, hy, std::string(reinterpret_cast<const char*>(bgra.data()), bgra.size()));
}

void Engine::writeTiming(const st::FrameTiming& t) {
    if (!timing_.is_open())
        return;
    timing_ << "{\"id\":" << t.frameId << ",\"codec\":\"" << st::codecName(t.codec)
            << "\",\"key\":" << (t.keyframe ? 1 : 0) << ",\"bytes\":" << t.bytes << ",\"frags\":" << t.fragments
            << ",\"recovered\":" << t.recovered << ",\"nack_rounds\":" << t.nackRounds << ",\"damage\":" << t.damageNs
            << ",\"capture\":" << t.captureNs << ",\"encoded\":" << t.encodeDoneNs
            << ",\"send_first\":" << t.firstSendNs << ",\"send_last\":" << t.lastSendNs
            << ",\"recv_first\":" << t.firstRecvNs << ",\"complete\":" << t.completeNs
            << ",\"decode_start\":" << t.decodeStartNs << ",\"decoded\":" << t.decodeDoneNs
            << ",\"readback_ns\":" << t.readbackNs << ",\"convert_ns\":" << t.convertNs
            << ",\"published\":" << t.publishNs << ",\"input_seq\":" << t.inputSeq
            << ",\"input_inject\":" << t.inputInjectNs << "}\n";
    timing_.flush();
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    ::timeBeginPeriod(1);  // 1 ms scheduler / wait granularity for the frame loop (ADR 0013 latency budget)
#endif
    QCoreApplication app(argc, argv);
    log::setProcessName("remotewm-stream-worker");
    QString ipcPath;
    std::optional<SessionId> session;
    bool tokenStdin = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--session-id" && i + 1 < argc)
            session = SessionId::parse(argv[++i]);
        else if (a == "--ipc" && i + 1 < argc)
            ipcPath = QString::fromLocal8Bit(argv[++i]);
        else if (a == "--token-stdin")
            tokenStdin = true;
        else if (a == "--version") {
            std::printf("remotewm-stream-worker %s\n", kWorkerVersion);
            return 0;
        } else {
            std::fputs("usage: remotewm-stream-worker --session-id <uuid> --ipc <socket-path> --token-stdin\n", stderr);
            return 2;
        }
    }
    if (!session || ipcPath.isEmpty() || !tokenStdin) {
        std::fputs("usage: remotewm-stream-worker --session-id <uuid> --ipc <socket-path> --token-stdin\n", stderr);
        return 2;
    }
    std::string hex, token;
    std::getline(std::cin, hex);
    auto nib = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    bool bad = hex.empty() || hex.size() % 2 || hex.size() > 512;
    for (std::size_t i = 0; !bad && i < hex.size(); i += 2) {
        const int hi = nib(hex[i]), lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0)
            bad = true;
        else
            token.push_back(static_cast<char>(hi * 16 + lo));
    }
    std::fill(hex.begin(), hex.end(), '\0');
    if (bad) {
        std::fputs("remotewm-stream-worker: invalid token on stdin\n", stderr);
        return 2;
    }
    Worker w(*session, ipcPath, std::move(token));
    return w.run();
}
