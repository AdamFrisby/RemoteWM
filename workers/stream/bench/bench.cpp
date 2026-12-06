// remotewm-stream-bench: plays remotewm-core for ANY worker (remotewm-stream-worker, remotewm-vnc-worker,
// remotewm-rdp-worker) and measures input-to-pixels latency against remotewm-stream-probe running on the remote X
// display. Same harness, same probe, same ring hand-off for every protocol, so the numbers are directly comparable.
//
//   remotewm-stream-bench --worker <path> --host H --port P [--opt k=v]... [--secret-file F] [--username U] [--pin FP]
//                    [--allow-unencrypted] [--scenarios key,pointer,full,anim,typing] [--samples N] [--label L]
//                    [--out results.jsonl] [--watch NAME=PID]... [--anim-seconds S] [--worker-env K=V]...
//
// Measurement points (all CLOCK_MONOTONIC, shared by every container on the host):
//   t_send   the harness hands the InputEnvelope to the worker's control socket (as core would)
//   t_paint  the probe's own paint timestamp, read back from the pixels (input path = t_paint - t_send)
//   t_seen   the harness acquires the first ring frame that shows the effect, on that frame's FrameReady
//            (display path = t_seen - t_paint). The shell's present adds <= 1 vsync on top for every protocol.
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QProcess>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "common.pb.h"
#include "frame_transport.pb.h"
#include "remotewm/base/ids.h"
#include "remotewm/frame/frame_ring.h"
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/connection.h"
#include "remotewm/ipc/server.h"
#include "remotewm/vault/credential_delivery.h"
#include "remotewm/vault/secure_buffer.h"
#include "worker_control.pb.h"

using namespace remotewm;
namespace pb = remotewm::v1;

namespace {

std::uint64_t now() {
    return frame::monotonicNowNs();
}

struct Probe {  // decoded from the pixels
    std::uint32_t keys = 0, paintUs = 0, motions = 0, anim = 0, page = 0;
    bool sentinelBlue = false, sentinelRed = false;
};

struct Stats {
    std::vector<double> v;
    void add(double x) { v.push_back(x); }
    double pct(double p) const {
        if (v.empty())
            return NAN;
        auto s = v;
        std::sort(s.begin(), s.end());
        const double idx = p / 100.0 * static_cast<double>(s.size() - 1);
        const auto lo = static_cast<std::size_t>(std::floor(idx)), hi = static_cast<std::size_t>(std::ceil(idx));
        return s[lo] + (s[hi] - s[lo]) * (idx - static_cast<double>(lo));
    }
    double mean() const {
        return v.empty() ? NAN : std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
    }
    std::string json() const {
        std::ostringstream o;
        o.precision(3);
        o << std::fixed << "{\"n\":" << v.size() << ",\"p50\":" << pct(50) << ",\"p95\":" << pct(95)
          << ",\"p99\":" << pct(99) << ",\"mean\":" << mean() << ",\"min\":" << pct(0) << ",\"max\":" << pct(100)
          << "}";
        std::string s = o.str();
        for (std::string bad : {"nan", "-nan"})
            for (auto p = s.find(bad); p != std::string::npos; p = s.find(bad))
                s.replace(p, bad.size(), "null");
        return s;
    }
};

struct Key {
    std::uint32_t keysym, usage, xkb;
};
constexpr Key kKeyA{0x61, 0x04, 38}, kKeyF{0x66, 0x09, 41}, kKeyM{0x6d, 0x10, 58};

std::uint64_t readU64(const std::string& path) {
    std::ifstream f(path);
    std::uint64_t v = 0;
    f >> v;
    return v;
}
std::uint64_t cpuTicks(int pid) {  // utime + stime of a process (and its threads)
    std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
    std::string s((std::istreambuf_iterator<char>(f)), {});
    const auto rp = s.rfind(')');
    if (rp == std::string::npos)
        return 0;
    std::istringstream is(s.substr(rp + 2));
    std::string tok;
    std::uint64_t ut = 0, stt = 0;
    for (int i = 3; i <= 15 && is >> tok; ++i) {
        if (i == 14)
            ut = std::stoull(tok);
        if (i == 15)
            stt = std::stoull(tok);
    }
    return ut + stt;
}

class Bench : public QObject {
public:
    struct Opts {
        QString worker;
        std::string host, label = "run", out, secretFile, username, pin;
        std::uint32_t port = 0;
        std::map<std::string, std::string> options;
        std::vector<std::string> scenarios{"key", "pointer", "full", "anim", "typing"};
        int samples = 60;
        double animSeconds = 5;
        bool allowUnencrypted = false;
        std::vector<std::pair<std::string, int>> watch;
        QStringList env;
    } o;

    explicit Bench(Opts opts) : o(std::move(opts)) {
        gpuTimer_.setInterval(100);
        QObject::connect(&gpuTimer_, &QTimer::timeout, this, [this] {
            std::ifstream f("/sys/class/drm/card1/device/gpu_busy_percent");
            double v;
            if (f >> v)
                run_.gpu.push_back(v);
        });
    }

    int start() {
        session_ = SessionId::generate();
        auto tok = ipc::generateToken();
        if (!tok)
            return fail("token");
        token_ = *tok;
        sock_ = QString::fromStdString("/mnt/data/RemoteWM/stream/run/bench-" + std::to_string(getpid()) + ".sock");
        ::mkdir("/mnt/data/RemoteWM/stream/run", 0700);
        if (auto s = server_.listen(sock_); !s)
            return fail("listen: " + s.error().message);
        QObject::connect(&server_, &ipc::Server::newConnection, this, [this](ipc::Connection* c) { onConnection(c); });
        proc_.setProgram(o.worker);
        proc_.setArguments(
            {"--session-id", QString::fromStdString(session_.value.toString()), "--ipc", sock_, "--token-stdin"});
        proc_.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        if (!o.env.isEmpty()) {
            auto e = QProcessEnvironment::systemEnvironment();
            for (const auto& kv : o.env)
                e.insert(kv.section('=', 0, 0), kv.section('=', 1));
            proc_.setProcessEnvironment(e);
        }
        QObject::connect(&proc_, &QProcess::finished, this, [this](int code) {
            if (!finished_) {
                std::fprintf(stderr, "bench: worker exited (%d) before the run finished\n", code);
                QCoreApplication::exit(4);
            }
        });
        proc_.start();
        if (!proc_.waitForStarted(5000))
            return fail("worker did not start");
        std::string hex;
        static const char* d = "0123456789abcdef";
        for (unsigned char ch : token_) {
            hex.push_back(d[ch >> 4]);
            hex.push_back(d[ch & 15]);
        }
        hex.push_back('\n');
        proc_.write(hex.data(), static_cast<qint64>(hex.size()));
        proc_.closeWriteChannel();
        QTimer::singleShot(60000, this, [this] {
            if (!connected_) {
                std::fprintf(stderr, "bench: no connection within 60 s\n");
                QCoreApplication::exit(5);
            }
        });
        return 0;
    }

private:
    int fail(const std::string& m) {
        std::fprintf(stderr, "bench: %s\n", m.c_str());
        return 1;
    }

    void sendCore(pb::CoreToWorker& m) {
        m.set_sequence(++seq_);
        (void)conn_->send(m);
    }

    void onConnection(ipc::Connection* c) {
        conn_ = c;
        QObject::connect(
            c, &ipc::Connection::messageReceived, this, [this](const QByteArray& p) { onMessage(p); },
            Qt::DirectConnection);
    }

    void onMessage(const QByteArray& payload) {
        ipc::ReceivedFds fds = conn_->takeReceivedFds();
        auto m = ipc::parseMessage<pb::WorkerToCore>(payload);
        if (!m)
            return;
        switch (m->event_case()) {
            case pb::WorkerToCore::kHello: {
                auto v = ipc::verifyWorkerHello(m->hello(), token_, session_);
                pb::CoreToWorker r;
                r.mutable_hello_reply()->set_accepted(static_cast<bool>(v));
                if (v)
                    r.mutable_hello_reply()->set_schema_version(*v);
                sendCore(r);
                break;
            }
            case pb::WorkerToCore::kWorkerReady: {
                pb::CoreToWorker r;
                auto* c = r.mutable_connect();
                c->set_host(o.host);
                c->set_port(o.port);
                c->set_username(o.username);
                c->set_connect_timeout_ms(15000);
                c->mutable_security()->set_level(o.allowUnencrypted ? pb::SECURITY_LEVEL_ALLOW_UNENCRYPTED
                                                                    : pb::SECURITY_LEVEL_TRUST_ON_FIRST_USE);
                c->mutable_security()->set_pinned_fingerprint_sha256(o.pin);
                for (auto& [k, v] : o.options)
                    (*c->mutable_protocol_options())[k] = v;
                c->set_initial_visibility(pb::VISIBILITY_TIER_FOCUSED);
                sendCore(r);
                break;
            }
            case pb::WorkerToCore::kAuthenticationRequested: {
                pb::CoreToWorker r;
                auto* pc = r.mutable_provide_credential();
                pc->set_request_id(m->authentication_requested().request_id());
                pc->set_kind(m->authentication_requested().kind());
                pc->set_username(o.username);
                std::ifstream f(o.secretFile);
                std::string s;
                std::getline(f, s);
                auto sb = vault::SecureBuffer::copyFromText(s);
                std::fill(s.begin(), s.end(), '\0');
                r.set_sequence(++seq_);
                if (!sb || !vault::sendCredentialOneShot(*conn_, r, std::move(*sb)))
                    std::fprintf(stderr, "bench: credential delivery failed\n");
                break;
            }
            case pb::WorkerToCore::kPeerIdentityObserved: {
                const auto& p = m->peer_identity_observed();
                if (p.request_id()) {
                    pb::CoreToWorker r;
                    r.mutable_certificate_decision()->set_request_id(p.request_id());
                    r.mutable_certificate_decision()->set_accept(true);
                    r.mutable_certificate_decision()->set_fingerprint_sha256(p.identity().fingerprint_sha256());
                    sendCore(r);
                }
                break;
            }
            case pb::WorkerToCore::kConnectionStateChanged: {
                const auto& s = m->connection_state_changed();
                std::fprintf(stderr, "bench: worker state %s %s %s\n",
                             pb::WorkerConnectionState_Name(s.state()).c_str(), s.detail().c_str(),
                             s.error().message().c_str());
                if (s.state() == pb::WORKER_CONNECTION_STATE_CONNECTED)
                    connected_ = true;
                if (s.state() == pb::WORKER_CONNECTION_STATE_FAILED)
                    QCoreApplication::exit(6);
                break;
            }
            case pb::WorkerToCore::kFrameSurfaceCreated: {
                const int fd = fds.take(0);
                if (fd < 0)
                    break;
                auto r = frame::FrameRingReader::openFd(fd);
                if (!r) {
                    std::fprintf(stderr, "bench: ring: %s\n", r.error().message.c_str());
                    break;
                }
                reader_.emplace(std::move(*r));
                if (!started_) {
                    started_ = true;
                    QTimer::singleShot(2000, this,
                                       [this] { nextScenario(); });  // settle: initial full frame, cursor, etc.
                }
                break;
            }
            case pb::WorkerToCore::kFrameReady:
                onFrame();
                break;
            case pb::WorkerToCore::kMetricsUpdated:
                metrics_ = m->metrics_updated();
                break;
            default:
                break;
        }
    }

    // ------------------------------------------------------------------ pixels ------
    std::optional<Probe> read() {
        if (!reader_)
            return std::nullopt;
        auto f = reader_->acquireLatest(frame::AcquireMode::AllowRepeat);
        if (!f)
            return std::nullopt;
        ++framesSeen_;
        Probe p;
        auto bit = [&](int row, int i) {
            const std::size_t off =
                static_cast<std::size_t>(row * 16 + 8) * f->stride + static_cast<std::size_t>(i * 16 + 8) * 4;
            if (off + 4 > f->pixels.size())
                return 0u;
            return static_cast<unsigned>(std::to_integer<unsigned>(f->pixels[off + 1]) > 128);
        };
        auto word = [&](int row) {
            std::uint32_t v = 0;
            for (int i = 0; i < 32; ++i)
                v |= bit(row, i) << i;
            return v;
        };
        p.keys = word(0);
        p.paintUs = word(1);
        p.motions = word(2);
        p.anim = word(3);
        p.page = word(4);
        const std::size_t so =
            static_cast<std::size_t>(f->height - 32) * f->stride + static_cast<std::size_t>(f->width - 32) * 4;
        if (so + 4 <= f->pixels.size()) {
            const unsigned b = std::to_integer<unsigned>(f->pixels[so]),
                           r = std::to_integer<unsigned>(f->pixels[so + 2]);
            p.sentinelBlue = b > 160 && r < 96;
            p.sentinelRed = r > 160 && b < 96;
        }
        last_ = p;
        if (!reader_->stillValid())
            return std::nullopt;  // torn: ignore this sample
        return p;
    }

    void onFrame() {
        const std::uint64_t t = now();
        auto p = read();
        if (!p || !waiting_)
            return;
        if (waiting_(*p, t))
            waiting_ = nullptr;
    }

    // ------------------------------------------------------------------ input -------
    void key(const Key& k, bool down) {
        pb::CoreToWorker m;
        auto* kb = m.mutable_input()->mutable_keyboard();
        kb->set_session_id(session_.value.toBytes());
        kb->set_sequence(++inputSeq_);
        kb->set_monotonic_time_ns(now());
        kb->set_keysym(k.keysym);
        kb->set_physical_usage(k.usage);
        kb->set_platform_scancode(k.xkb);
        kb->set_unicode_scalar(k.keysym);
        kb->set_pressed(down);
        kb->set_preference(pb::INPUT_ENCODING_PREFERENCE_PHYSICAL);
        sendCore(m);
    }
    void pointer(int x, int y) {
        pb::CoreToWorker m;
        auto* p = m.mutable_input()->mutable_pointer();
        p->set_session_id(session_.value.toBytes());
        p->set_sequence(++inputSeq_);
        p->set_monotonic_time_ns(now());
        p->set_x(x);
        p->set_y(y);
        sendCore(m);
    }

    // --------------------------------------------------------------- scenarios ------
    struct Run {
        std::string name;
        Stats total, inputPath, displayPath;
        int timeouts = 0;
        std::uint64_t t0 = 0, rx0 = 0, tx0 = 0, frames0 = 0;
        std::map<std::string, std::uint64_t> cpu0;
        std::vector<double> gpu;
        std::string extra;
    } run_;

    void beginRun(const std::string& name) {
        run_ = Run{};
        run_.name = name;
        run_.t0 = now();
        run_.rx0 = readU64("/sys/class/net/eth0/statistics/rx_bytes");
        run_.tx0 = readU64("/sys/class/net/eth0/statistics/tx_bytes");
        run_.frames0 = framesSeen_;
        run_.cpu0["worker"] = cpuTicks(static_cast<int>(proc_.processId()));
        for (auto& [n, pid] : o.watch)
            run_.cpu0[n] = cpuTicks(pid);
        gpuTimer_.start();
        std::fprintf(stderr, "bench: %s ...\n", name.c_str());
    }

    void endRun() {
        gpuTimer_.stop();
        const double secs = static_cast<double>(now() - run_.t0) / 1e9;
        const std::uint64_t rx = readU64("/sys/class/net/eth0/statistics/rx_bytes") - run_.rx0;
        const std::uint64_t tx = readU64("/sys/class/net/eth0/statistics/tx_bytes") - run_.tx0;
        const double hz = static_cast<double>(sysconf(_SC_CLK_TCK));
        std::ostringstream cpu;
        cpu.precision(1);
        cpu << std::fixed << "{";
        bool first = true;
        auto add = [&](const std::string& n, int pid) {
            const double pct = static_cast<double>(cpuTicks(pid) - run_.cpu0[n]) / hz / secs * 100.0;
            cpu << (first ? "" : ",") << "\"" << n << "\":" << pct;
            first = false;
        };
        add("worker", static_cast<int>(proc_.processId()));
        for (auto& [n, pid] : o.watch)
            add(n, pid);
        cpu << "}";
        double gpu = 0;
        for (double g : run_.gpu)
            gpu += g;
        if (!run_.gpu.empty())
            gpu /= static_cast<double>(run_.gpu.size());
        std::ostringstream line;
        line.precision(3);
        line << std::fixed << "{\"label\":\"" << o.label << "\",\"scenario\":\"" << run_.name
             << "\",\"latency_ms\":" << run_.total.json() << ",\"input_path_ms\":" << run_.inputPath.json()
             << ",\"display_path_ms\":" << run_.displayPath.json() << ",\"timeouts\":" << run_.timeouts
             << ",\"seconds\":" << secs << ",\"rx_mbps\":" << static_cast<double>(rx) * 8 / secs / 1e6
             << ",\"tx_mbps\":" << static_cast<double>(tx) * 8 / secs / 1e6
             << ",\"frames_seen\":" << (framesSeen_ - run_.frames0) << ",\"cpu_pct\":" << cpu.str()
             << ",\"gpu_busy_pct\":" << gpu << ",\"worker_rtt_ms\":" << metrics_.round_trip_ms()
             << ",\"worker_decode_us\":" << metrics_.decode_time_us_avg() << run_.extra << "}";
        std::fprintf(stdout, "%s\n", line.str().c_str());
        std::fflush(stdout);
        if (!o.out.empty()) {
            std::ofstream f(o.out, std::ios::app);
            f << line.str() << "\n";
        }
    }

    void sample(Run& r, std::uint64_t tSend, const Probe& p, std::uint64_t tSeen) {
        r.total.add(static_cast<double>(tSeen - tSend) / 1e6);
        const auto sendUs = static_cast<std::uint32_t>(tSend / 1000), seenUs = static_cast<std::uint32_t>(tSeen / 1000);
        const auto in = static_cast<std::int32_t>(p.paintUs - sendUs),
                   out = static_cast<std::int32_t>(seenUs - p.paintUs);
        if (in >= 0 && out >= 0 && in < 10'000'000) {
            r.inputPath.add(in / 1000.0);
            r.displayPath.add(out / 1000.0);
        }
    }

    int gapMs() { return 150 + static_cast<int>(rng_() % 100); }  // never phase-locked to a frame clock

    // Waits for `pred` on frames, with a timeout; then calls `next`.
    void await(std::function<bool(const Probe&, std::uint64_t)> pred, int timeoutMs, std::function<void(bool)> next) {
        const std::uint64_t token = ++awaitToken_;
        waiting_ = [=, this](const Probe& p, std::uint64_t t) {
            if (!pred(p, t))
                return false;
            QTimer::singleShot(0, this, [=, this] {
                if (token == awaitToken_) {
                    ++awaitToken_;
                    next(true);
                }
            });
            return true;
        };
        // The effect may already be visible (frame arrived before await): check the current latest frame now.
        if (auto p = read()) {
            if (waiting_ && waiting_(*p, now()))
                waiting_ = nullptr;
        }
        QTimer::singleShot(timeoutMs, this, [=, this] {
            if (token != awaitToken_)
                return;
            ++awaitToken_;
            waiting_ = nullptr;
            next(false);
        });
    }

    void nextScenario() {
        if (scenarioIdx_ >= o.scenarios.size()) {
            finished_ = true;
            pb::CoreToWorker m;
            m.mutable_shutdown()->set_grace_ms(500);
            sendCore(m);
            proc_.waitForFinished(2000);
            QCoreApplication::exit(0);
            return;
        }
        const std::string s = o.scenarios[scenarioIdx_++];
        if (!last_)
            read();
        if (s == "key")
            keyEcho(0);
        else if (s == "pointer")
            pointerRun(0);
        else if (s == "full")
            fullRun(0);
        else if (s == "anim")
            animRun();
        else if (s == "typing")
            typingRun();
        else
            nextScenario();
    }

    void keyEcho(int i) {
        if (i == 0)
            beginRun("key_echo");
        if (i >= o.samples) {
            endRun();
            QTimer::singleShot(300, this, [this] { nextScenario(); });
            return;
        }
        const std::uint32_t want = (last_ ? last_->keys : 0) + 1;
        const std::uint64_t t0 = now();
        key(kKeyA, true);
        QTimer::singleShot(25, this, [this] { key(kKeyA, false); });
        await(
            [=, this](const Probe& p, std::uint64_t t) {
                if (static_cast<std::int32_t>(p.keys - want) < 0)
                    return false;
                sample(run_, t0, p, t);
                return true;
            },
            2000,
            [=, this](bool ok) {
                if (!ok)
                    ++run_.timeouts;
                QTimer::singleShot(gapMs(), this, [=, this] { keyEcho(i + 1); });
            });
    }

    void pointerRun(int i) {
        if (i == 0)
            beginRun("pointer");
        if (i >= o.samples) {
            endRun();
            QTimer::singleShot(300, this, [this] { nextScenario(); });
            return;
        }
        const std::uint32_t want = (last_ ? last_->motions : 0) + 1;
        const std::uint64_t t0 = now();
        pointer(600 + (i % 2) * 200 + static_cast<int>(rng_() % 40), 400 + static_cast<int>(rng_() % 40));
        await(
            [=, this](const Probe& p, std::uint64_t t) {
                if (static_cast<std::int32_t>(p.motions - want) < 0)
                    return false;
                sample(run_, t0, p, t);
                return true;
            },
            2000,
            [=, this](bool ok) {
                if (!ok)
                    ++run_.timeouts;
                QTimer::singleShot(gapMs(), this, [=, this] { pointerRun(i + 1); });
            });
    }

    void fullRun(int i) {
        if (i == 0)
            beginRun("fullscreen");
        const int n = std::max(10, o.samples / 2);
        if (i >= n) {
            endRun();
            QTimer::singleShot(300, this, [this] { nextScenario(); });
            return;
        }
        const std::uint32_t wantPage = (last_ ? last_->page : 0) + 1;
        const std::uint64_t t0 = now();
        key(kKeyF, true);
        QTimer::singleShot(25, this, [this] { key(kKeyF, false); });
        await(
            [=, this](const Probe& p, std::uint64_t t) {
                if (static_cast<std::int32_t>(p.page - wantPage) < 0)
                    return false;
                if (!((wantPage & 1) ? p.sentinelBlue : p.sentinelRed))
                    return false;  // the far corner must have changed too
                sample(run_, t0, p, t);
                return true;
            },
            3000,
            [=, this](bool ok) {
                if (!ok)
                    ++run_.timeouts;
                QTimer::singleShot(gapMs() + 200, this, [=, this] { fullRun(i + 1); });
            });
    }

    // Sustained 60 fps full-screen scroll: per displayed frame latency (paint -> seen), delivered fps, skipped frames.
    void animRun() {
        beginRun("anim60");
        key(kKeyM, true);
        QTimer::singleShot(25, this, [this] { key(kKeyM, false); });
        auto seenCounters = std::make_shared<std::vector<std::uint32_t>>();
        auto lat = std::make_shared<Stats>();
        const std::uint64_t warm = now() + 500'000'000ull;
        waiting_ = [=, this](const Probe& p, std::uint64_t t) {
            if (t < warm)
                return false;
            if (seenCounters->empty() || seenCounters->back() != p.anim) {
                seenCounters->push_back(p.anim);
                const auto seenUs = static_cast<std::uint32_t>(t / 1000);
                const auto d = static_cast<std::int32_t>(seenUs - p.paintUs);
                if (d >= 0 && d < 5'000'000)
                    lat->add(d / 1000.0);
            }
            return false;
        };
        QTimer::singleShot(static_cast<int>(500 + o.animSeconds * 1000), this, [=, this] {
            waiting_ = nullptr;
            key(kKeyM, true);
            QTimer::singleShot(25, this, [this] { key(kKeyM, false); });
            run_.displayPath = *lat;
            run_.total = *lat;
            std::uint32_t skipped = 0;
            for (std::size_t k = 1; k < seenCounters->size(); ++k)
                skipped += (*seenCounters)[k] - (*seenCounters)[k - 1] - 1;
            const double fps = static_cast<double>(seenCounters->size()) / o.animSeconds;
            const std::uint32_t painted = seenCounters->empty() ? 0 : seenCounters->back() - seenCounters->front() + 1;
            std::ostringstream x;
            x.precision(2);
            x << std::fixed << ",\"delivered_fps\":" << fps << ",\"painted_frames\":" << painted
              << ",\"skipped_frames\":" << skipped;
            run_.extra = x.str();
            endRun();
            QTimer::singleShot(500, this, [this] { nextScenario(); });
        });
    }

    // Typing burst: 40 keys at 15 ms intervals (~67 keys/s); each key's own latency.
    void typingRun() {
        beginRun("typing_burst");
        const int n = 40;
        const std::uint32_t base = last_ ? last_->keys : 0;
        auto sendT = std::make_shared<std::vector<std::uint64_t>>(n, 0);
        auto seen = std::make_shared<std::vector<bool>>(n, false);
        for (int k = 0; k < n; ++k)
            QTimer::singleShot(k * 15, this, [=, this] {
                (*sendT)[k] = now();
                key(kKeyA, true);
                key(kKeyA, false);
            });
        waiting_ = [=, this](const Probe& p, std::uint64_t t) {
            const auto got = static_cast<std::int32_t>(p.keys - base);
            for (int k = 0; k < n && k < got; ++k)
                if (!(*seen)[k] && (*sendT)[k]) {
                    (*seen)[k] = true;
                    sample(run_, (*sendT)[k], p, t);
                }
            return false;
        };
        QTimer::singleShot(n * 15 + 2500, this, [=, this] {
            waiting_ = nullptr;
            for (int k = 0; k < n; ++k)
                if (!(*seen)[k])
                    ++run_.timeouts;
            endRun();
            QTimer::singleShot(300, this, [this] { nextScenario(); });
        });
    }

    ipc::Server server_;
    ipc::Connection* conn_ = nullptr;
    QProcess proc_;
    QString sock_;
    SessionId session_;
    std::string token_;
    std::uint64_t seq_ = 0, inputSeq_ = 0, framesSeen_ = 0, awaitToken_ = 0;
    bool connected_ = false, started_ = false, finished_ = false;
    std::optional<frame::FrameRingReader> reader_;
    std::optional<Probe> last_;
    std::function<bool(const Probe&, std::uint64_t)> waiting_;
    std::size_t scenarioIdx_ = 0;
    std::mt19937 rng_{12345};
    QTimer gpuTimer_;
    pb::MetricsUpdated metrics_;
};

}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    Bench::Opts o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--worker")
            o.worker = QString::fromStdString(next());
        else if (a == "--host")
            o.host = next();
        else if (a == "--port")
            o.port = static_cast<std::uint32_t>(std::stoul(next()));
        else if (a == "--opt") {
            const std::string kv = next();
            const auto e = kv.find('=');
            o.options[kv.substr(0, e)] = kv.substr(e + 1);
        } else if (a == "--secret-file")
            o.secretFile = next();
        else if (a == "--username")
            o.username = next();
        else if (a == "--pin")
            o.pin = next();
        else if (a == "--allow-unencrypted")
            o.allowUnencrypted = true;
        else if (a == "--samples")
            o.samples = std::stoi(next());
        else if (a == "--anim-seconds")
            o.animSeconds = std::stod(next());
        else if (a == "--label")
            o.label = next();
        else if (a == "--out")
            o.out = next();
        else if (a == "--worker-env")
            o.env << QString::fromStdString(next());
        else if (a == "--watch") {
            const std::string kv = next();
            const auto e = kv.find('=');
            o.watch.emplace_back(kv.substr(0, e), std::stoi(kv.substr(e + 1)));
        } else if (a == "--scenarios") {
            o.scenarios.clear();
            std::stringstream ss(next());
            for (std::string s; std::getline(ss, s, ',');)
                o.scenarios.push_back(s);
        } else {
            std::fprintf(stderr, "usage: see workers/stream/bench/bench.cpp\n");
            return 2;
        }
    }
    if (o.worker.isEmpty() || o.host.empty() || !o.port) {
        std::fprintf(stderr, "bench: --worker, --host, --port are required\n");
        return 2;
    }
    Bench b(o);
    if (int rc = b.start(); rc)
        return rc;
    return QCoreApplication::exec();
}
