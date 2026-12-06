// remotewm-core performance / soak sanity (design §33, §37.10 PERF-006 / PERF-007).
// Runs the real remotewm-core binary with eight remotewm-mock-worker sessions (one focused at 60 fps,
// three visible, two thumbnails, two hidden), a shell-like client that subscribes to frame
// notifications and sends input at 125 Hz, and reports core CPU / RSS and input-routing latency.
// The soak variant additionally SIGKILLs a worker every few seconds and asserts that nothing
// leaks: shm rings, file descriptors, processes, memory.
// These are sanity bounds for a mock workload, not the qualified-hardware benchmark.
#include <gtest/gtest.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "core_api.pb.h"
#include "remotewm/base/ids.h"
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/client.h"

using namespace remotewm;
namespace fs = std::filesystem;

namespace {

constexpr int kSessions = 8;

std::uint64_t nowNs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

int envInt(const char* name, int def) {
    const QByteArray v = qgetenv(name);
    bool ok = false;
    const int n = v.toInt(&ok);
    return ok && n > 0 ? n : def;
}

bool waitFor(const std::function<bool()>& pred, int timeoutMs) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        if (pred())
            return true;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    return pred();
}

// ASan/UBSan builds run remotewm-core several times slower and keep freed memory in quarantine, so the
// throughput, latency and memory budgets only mean something in an unsanitised build. The functional
// checks (nothing lost, nothing leaked: fds, rings, processes) run everywhere.
#ifdef REMOTEWM_SANITIZED_BUILD
constexpr bool kCheckBudgets = false;
#else
constexpr bool kCheckBudgets = true;
#endif

// ---- /proc sampling ----
double kbToMb(long kb) {
    return static_cast<double>(kb) / 1024.0;
}

struct ProcSample {
    double cpuSeconds = 0;  // utime + stime
    long rssKb = 0, peakKb = 0;
    int fds = 0, threads = 0;
};
ProcSample sample(qint64 pid) {
    ProcSample s;
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    std::getline(stat, line);
    const auto close = line.rfind(')');
    if (close != std::string::npos) {
        std::istringstream rest(line.substr(close + 2));
        std::string field;
        std::vector<std::string> f;
        while (rest >> field)
            f.push_back(field);
        if (f.size() > 12)
            s.cpuSeconds = (std::stod(f[11]) + std::stod(f[12])) / static_cast<double>(sysconf(_SC_CLK_TCK));
    }
    std::ifstream status("/proc/" + std::to_string(pid) + "/status");
    while (std::getline(status, line)) {
        if (line.rfind("VmRSS:", 0) == 0)
            s.rssKb = std::stol(line.substr(6));
        else if (line.rfind("VmHWM:", 0) == 0)
            s.peakKb = std::stol(line.substr(6));
        else if (line.rfind("Threads:", 0) == 0)
            s.threads = static_cast<int>(std::stol(line.substr(8)));
    }
    std::error_code ec;
    for (auto it = fs::directory_iterator("/proc/" + std::to_string(pid) + "/fd", ec);
         !ec && it != fs::directory_iterator(); it.increment(ec))
        ++s.fds;
    return s;
}
std::vector<qint64> childrenOf(qint64 pid) {
    std::vector<qint64> out;
    std::error_code ec;
    for (auto it = fs::directory_iterator("/proc", ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.find_first_not_of("0123456789") != std::string::npos)
            continue;
        std::ifstream stat(it->path() / "stat");
        std::string line;
        std::getline(stat, line);
        const auto close = line.rfind(')');
        if (close == std::string::npos)
            continue;
        std::istringstream rest(line.substr(close + 2));
        std::string state;
        qint64 ppid = 0;
        rest >> state >> ppid;
        if (ppid == pid && state != "Z")
            out.push_back(std::stoll(name));
    }
    return out;
}
bool alive(qint64 pid) {
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    if (!std::getline(stat, line))
        return false;
    const auto close = line.rfind(')');
    return close != std::string::npos && close + 2 < line.size() && line[close + 2] != 'Z';
}
// Transport mode of the mock workers: sealed-memfd rings by default, named shm rings when
// REMOTEWM_MOCK_WORKER_FLAGS contains --legacy-rings (both are measured the same way otherwise).
bool legacyRings() {
    return qgetenv("REMOTEWM_MOCK_WORKER_FLAGS").contains("--legacy-rings");
}

// Ring descriptors remotewm-core holds: one sealed memfd ("remotewm-frame-ring") per live fd surface.
std::size_t memfdRingsOf(qint64 pid) {
    std::size_t n = 0;
    std::error_code ec;
    for (auto it = fs::directory_iterator("/proc/" + std::to_string(pid) + "/fd", ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code lec;
        const std::string target = fs::read_symlink(it->path(), lec).string();
        if (!lec && target.find("memfd:remotewm-frame-ring") != std::string::npos)
            ++n;
    }
    return n;
}

// Named frame rings in /dev/shm that belong to the given sessions ("remotewm-<session hex>-<generation>").
std::vector<std::string> ringsOf(const std::set<std::string>& sessionHex) {
    std::vector<std::string> out;
    std::error_code ec;
    for (auto it = fs::directory_iterator("/dev/shm", ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("remotewm-", 0) != 0)
            continue;
        const std::string id = name.substr(4, name.find('-', 4) - 4);
        if (sessionHex.count(id))
            out.push_back(name);
    }
    return out;
}

// ---- API client ----
class Api {
public:
    explicit Api(const QString& path) : client_(path) {
        client_.setAutoReconnect(false);
        QObject::connect(&client_, &ipc::Client::messageReceived, &client_, [this](const QByteArray& payload) {
            v1::CoreToClient m;
            if (!m.ParseFromArray(payload.constData(), static_cast<int>(payload.size())))
                return;
            if (m.has_response())
                responses_[m.response().request_id()] = m.response();
            else if (m.event().has_frame_ready())
                ++frameEvents;
            else
                ++otherEvents;
        });
    }
    bool hello() {
        if (!client_.connectBlocking(5000))
            return false;
        v1::ClientToCore req;
        req.mutable_hello()->set_schema_version(ipc::kSchemaVersion);
        req.mutable_hello()->set_min_schema_version(ipc::kMinSchemaVersion);
        req.mutable_hello()->set_client_kind(v1::CLIENT_KIND_SHELL);
        return request(req).has_hello();
    }
    v1::Response request(v1::ClientToCore req, int timeoutMs = 10000) {
        const std::uint64_t id = ++nextId_;
        req.set_request_id(id);
        (void)client_.send(req);
        waitFor([&] { return responses_.count(id) > 0; }, timeoutMs);
        auto it = responses_.find(id);
        if (it == responses_.end()) {
            v1::Response none;
            none.mutable_error()->set_code(v1::ERROR_CODE_TIMEOUT);
            return none;
        }
        v1::Response r = it->second;
        responses_.erase(it);
        return r;
    }
    void fire(const v1::ClientToCore& req) { (void)client_.send(req); }
    v1::Response invoke(const std::string& cmd, const std::map<std::string, std::string>& args = {}) {
        v1::ClientToCore req;
        req.mutable_invoke_command()->set_command_id(cmd);
        for (const auto& [k, v] : args)
            (*req.mutable_invoke_command()->mutable_args())[k] = v;
        return request(req);
    }
    std::vector<v1::Session> sessions() {
        v1::ClientToCore req;
        req.mutable_list_sessions();
        auto r = request(req).list_sessions();
        return {r.sessions().begin(), r.sessions().end()};
    }
    v1::GetDiagnosticsResponse diagnostics() {
        v1::ClientToCore req;
        req.mutable_get_diagnostics();
        return request(req).get_diagnostics();
    }
    std::uint64_t frameEvents = 0, otherEvents = 0;

private:
    ipc::Client client_;
    std::map<std::uint64_t, v1::Response> responses_;
    std::uint64_t nextId_ = 0;
};

bool connectedState(v1::SessionState s) {
    return s == v1::SESSION_STATE_CONNECTED_FOCUSED || s == v1::SESSION_STATE_CONNECTED_BACKGROUND ||
           s == v1::SESSION_STATE_OUTPUT_SUPPRESSED;
}

class PerfBase : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(tmp_.isValid());
        const QString bin = QCoreApplication::applicationDirPath();
        ASSERT_TRUE(QFile::exists(bin + "/remotewm-core") && QFile::exists(bin + "/remotewm-mock-worker"));
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("REMOTEWM_RUNTIME_DIR", tmp_.path() + "/run");
        env.remove("REMOTEWM_CORE_SOCKET");
        if (!env.contains("LC_ALL"))
            env.insert("LC_ALL", "C.UTF-8");  // quiet Qt locale notices from core and workers
        core_.setProcessEnvironment(env);
        core_.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        core_.start(bin + "/remotewm-core", {"--data-dir", tmp_.path() + "/data", "--vault-sealer", "insecure-dev-file",
                                             "--socket", tmp_.path() + "/core.sock", "--log-level", "error"});
        ASSERT_TRUE(core_.waitForStarted(5000));
        ASSERT_TRUE(waitFor([&] { return QFile::exists(tmp_.path() + "/core.sock"); }, 10000));
        api_ = std::make_unique<Api>(tmp_.path() + "/core.sock");
        ASSERT_TRUE(api_->hello());
    }
    void TearDown() override {
        api_.reset();
        if (core_.state() != QProcess::NotRunning) {
            core_.terminate();
            if (!core_.waitForFinished(8000))
                core_.kill();
            core_.waitForFinished(2000);
        }
    }

    // Eight endpoints in one workspace: 1 focused, 3 visible, 2 thumbnails, 2 hidden.
    void buildWorkload() {
        v1::ClientToCore sub;
        sub.mutable_subscribe()->set_include_snapshot(true);
        sub.mutable_subscribe()->set_frame_notifications(true);  // like the shell
        sub.mutable_subscribe()->set_accepts_fd_rings(
            !legacyRings());  // ring descriptors are relayed (and dropped here)
        ASSERT_EQ(api_->request(sub).error().code(), v1::ERROR_CODE_OK);
        v1::ClientToCore ws;
        ws.mutable_upsert_workspace()->mutable_workspace()->set_name("perf");
        for (int i = 0; i < kSessions; ++i) {
            v1::ClientToCore req;
            auto* e = req.mutable_upsert_endpoint()->mutable_endpoint();
            e->set_display_name("perf-" + std::to_string(i));
            e->set_alias("perf-" + std::to_string(i));
            e->set_trust_zone(v1::TRUST_ZONE_WORK);
            auto* p = e->add_profiles();
            p->set_name("default");
            p->set_protocol(v1::PROTOCOL_FAKE);
            p->set_is_default(true);
            (*p->mutable_protocol_options())["mock.width"] = "1280";
            (*p->mutable_protocol_options())["mock.height"] = "720";
            (*p->mutable_protocol_options())["mock.audio"] = "1";
            auto r = api_->request(req);
            ASSERT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
            endpoints_.push_back(r.upsert_endpoint().endpoint().id());
            auto* t = ws.mutable_upsert_workspace()->mutable_workspace()->add_tiles();
            t->set_endpoint_id(endpoints_.back());
            t->mutable_rect()->set_width(1);
            t->mutable_rect()->set_height(1);
        }
        ASSERT_EQ(api_->request(ws).error().code(), v1::ERROR_CODE_OK);
        // Workspace activation connects everything (persistence policy), as in daily use.
        ASSERT_EQ(api_->invoke("workspace.activate", {{"name", "perf"}}).error().code(), v1::ERROR_CODE_OK);
        ASSERT_TRUE(waitAllConnected(30000)) << "sessions did not connect";
        for (const auto& s : api_->sessions()) {
            for (int i = 0; i < kSessions; ++i)
                if (s.endpoint_id() == endpoints_[static_cast<std::size_t>(i)])
                    sessionOf_[i] = s.id();
            sessionHex_.insert(hexId(s.id()));
        }
        for (int i = 0; i < kSessions; ++i) {
            v1::ClientToCore g;
            g.mutable_report_tile_geometry()->set_tile_id(endpoints_[static_cast<std::size_t>(i)]);
            g.mutable_report_tile_geometry()->set_visibility(i < 4   ? v1::VISIBILITY_TIER_VISIBLE
                                                             : i < 6 ? v1::VISIBILITY_TIER_THUMBNAIL
                                                                     : v1::VISIBILITY_TIER_HIDDEN_PERSISTENT);
            ASSERT_EQ(api_->request(g).error().code(), v1::ERROR_CODE_OK);
        }
        focus();
    }
    void focus() {
        v1::ClientToCore f;
        f.mutable_report_focus()->mutable_focus()->set_session_id(sessionOf_[0]);
        (void)api_->request(f);
    }
    bool waitAllConnected(int timeoutMs) {
        return waitFor(
            [&] {
                const auto ss = api_->sessions();
                int n = 0;
                for (const auto& s : ss)
                    n += connectedState(s.state()) && s.surfaces_size() == 1;
                return n == kSessions;
            },
            timeoutMs);
    }
    static std::string hexId(const std::string& bytes) {
        std::string out = Uuid::fromBytes(bytes)->toString();
        out.erase(std::remove(out.begin(), out.end(), '-'), out.end());
        return out;
    }
    // One input tick: a pointer move, plus a key press/release pair every 8th tick.
    void sendInput(std::uint64_t tick) {
        v1::ClientToCore in;
        auto* p = in.mutable_input()->mutable_pointer();
        p->set_session_id(sessionOf_[0]);
        p->set_x(static_cast<int>(tick % 1280));
        p->set_y(static_cast<int>((tick * 7) % 720));
        p->set_monotonic_time_ns(nowNs());
        api_->fire(in);
        ++inputSent_;
        if (tick % 8 != 0)
            return;
        for (bool pressed : {true, false}) {
            v1::ClientToCore key;
            auto* k = key.mutable_input()->mutable_keyboard();
            k->set_session_id(sessionOf_[0]);
            k->set_keysym(0x61);
            k->set_pressed(pressed);
            k->set_monotonic_time_ns(nowNs());
            api_->fire(key);
            ++inputSent_;
        }
    }

    QTemporaryDir tmp_{"/tmp/remotewm-perf-XXXXXX"};
    QProcess core_;
    std::unique_ptr<Api> api_;
    std::vector<std::string> endpoints_;
    std::map<int, std::string> sessionOf_;
    std::set<std::string> sessionHex_;
    std::uint64_t inputSent_ = 0;
};

using PerfWorkload = PerfBase;
using PerfSoak = PerfBase;

TEST_F(PerfWorkload, EightSessionsCoreCpuRssAndInputLatency) {
    const int seconds = envInt("REMOTEWM_PERF_SECONDS", 10);
    buildWorkload();
    QThread::msleep(500);
    QCoreApplication::processEvents();
    const qint64 pid = core_.processId();
    const ProcSample before = sample(pid);
    const std::uint64_t framesBefore = api_->frameEvents;
    std::uint32_t workerLatencyMax = 0;
    std::uint64_t workerLatencySum = 0, workerLatencyN = 0;
    QElapsedTimer t;
    t.start();
    std::uint64_t tick = 0;
    qint64 nextPoll = 1000;
    while (t.elapsed() < qint64{seconds} * 1000) {
        if (t.elapsed() >= static_cast<qint64>(tick) * 8)
            sendInput(tick++);  // 125 Hz
        QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
        if (t.elapsed() >= nextPoll) {  // the mock reports its client->worker input latency once per second
            nextPoll += 1000;
            for (const auto& s : api_->sessions())
                if (s.id() == sessionOf_[0] && s.metrics().input_latency_us_avg() > 0) {
                    workerLatencySum += s.metrics().input_latency_us_avg();
                    ++workerLatencyN;
                    workerLatencyMax = std::max(workerLatencyMax, s.metrics().input_latency_us_avg());
                }
        }
        QThread::usleep(300);
    }
    const double wall = static_cast<double>(t.elapsed()) / 1000.0;
    const ProcSample after = sample(pid);
    const auto diag = api_->diagnostics();
    const v1::SessionMetrics* focused = nullptr;
    std::uint64_t framesRelayed = 0;
    for (const auto& m : diag.session_metrics()) {
        framesRelayed += m.frames_relayed();
        if (m.session_id() == sessionOf_[0])
            focused = &m;
    }
    ASSERT_NE(focused, nullptr);
    const double cpuPct = (after.cpuSeconds - before.cpuSeconds) / wall * 100.0;
    double workersCpu = 0;
    long workersRss = 0;
    for (auto child : childrenOf(pid)) {
        const auto ws = sample(child);
        workersCpu += ws.cpuSeconds;
        workersRss += ws.rssKb;
    }
    std::printf(
        "[perf] duration_s=%.1f sessions=%d (1 focused@60fps 1280x720, 3 visible@20, 2 thumbnail@2, 2 hidden)\n", wall,
        kSessions);
    std::printf(
        "[perf] core_cpu_percent_of_one_core=%.1f core_rss_mb=%.1f core_rss_peak_mb=%.1f core_fds=%d core_threads=%d\n",
        cpuPct, kbToMb(after.rssKb), kbToMb(after.peakKb), after.fds, after.threads);
    std::printf("[perf] frame_notifications_per_s=%.1f frames_relayed_total=%llu focused_relay_fps=%.1f\n",
                static_cast<double>(api_->frameEvents - framesBefore) / wall,
                static_cast<unsigned long long>(framesRelayed), focused->relay_fps_x10() / 10.0);
    std::printf("[perf] input_events_sent=%llu forwarded=%llu dropped=%llu rate_hz=%.0f\n",
                static_cast<unsigned long long>(inputSent_),
                static_cast<unsigned long long>(focused->input_forwarded()),
                static_cast<unsigned long long>(focused->input_dropped()), static_cast<double>(inputSent_) / wall);
    std::printf(
        "[perf] input_route_latency_us avg=%u max=%u (client timestamp -> core hands it to the worker socket)\n",
        focused->input_route_latency_us_avg(), focused->input_route_latency_us_max());
    std::printf(
        "[perf] input_end_to_end_latency_us avg=%llu worst_1s_avg=%u (client timestamp -> received by the worker)\n",
        static_cast<unsigned long long>(workerLatencyN ? workerLatencySum / workerLatencyN : 0), workerLatencyMax);
    std::printf(
        "[perf] workers_total_cpu_s=%.1f workers_total_rss_mb=%.1f (mock pattern painter, not a protocol decoder)\n",
        workersCpu, kbToMb(workersRss));

    // Sanity bounds (generous: shared CI machines). The numbers above are what gets recorded.
    EXPECT_TRUE(waitAllConnected(5000)) << "every session must still be connected";
    EXPECT_EQ(focused->input_dropped(), 0u);
    EXPECT_EQ(focused->input_forwarded(), inputSent_) << "no input event may be lost on the way to the focused worker";
    if (kCheckBudgets) {
        EXPECT_LT(focused->input_route_latency_us_avg(), 5000u) << "routing must stay far below a frame";
        EXPECT_GT(focused->relay_fps_x10(), 300u) << "the focused session must not be starved by background ones";
        EXPECT_LT(cpuPct, 60.0);
        EXPECT_LT(after.rssKb, 256 * 1024);
    }
    for (const auto& m : diag.session_metrics())
        if (m.visibility() == v1::VISIBILITY_TIER_HIDDEN_PERSISTENT) {
            EXPECT_EQ(m.relay_fps_x10(), 0u) << "hidden sessions are suppressed";
        }
}

TEST_F(PerfSoak, PeriodicWorkerKillsLeakNoShmFdsProcessesOrMemory) {
    const int seconds = envInt("REMOTEWM_SOAK_SECONDS", 120);
    const int killEveryMs = envInt("REMOTEWM_SOAK_KILL_INTERVAL_MS", 4000);
    buildWorkload();
    const qint64 pid = core_.processId();
    std::set<qint64> everSeenWorkers;
    auto noteWorkers = [&] {
        for (const auto& s : api_->sessions())
            if (s.worker_pid())
                everSeenWorkers.insert(s.worker_pid());
    };
    // Warm-up, then the baseline every later sample is compared with.
    QElapsedTimer t;
    t.start();
    std::uint64_t tick = 0;
    auto run = [&](qint64 untilMs, const std::function<void()>& periodic, int periodMs) {
        qint64 next = t.elapsed() + periodMs;
        while (t.elapsed() < untilMs) {
            if (t.elapsed() >= static_cast<qint64>(tick) * 8)
                sendInput(tick++);
            QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
            if (periodic && t.elapsed() >= next) {
                next += periodMs;
                periodic();
            }
            QThread::usleep(300);
        }
    };
    run(4000, nullptr, 0);
    noteWorkers();
    const ProcSample baseline = sample(pid);
    // One ring per session: a named object in legacy mode, otherwise one sealed memfd held by core.
    auto ringCount = [&] { return legacyRings() ? ringsOf(sessionHex_).size() : memfdRingsOf(pid); };
    ASSERT_EQ(ringCount(), static_cast<std::size_t>(kSessions));
    if (!legacyRings()) {
        ASSERT_TRUE(ringsOf(sessionHex_).empty()) << "memfd rings have no name anywhere";
    }
    ASSERT_EQ(childrenOf(pid).size(), static_cast<std::size_t>(kSessions));

    int kills = 0, victim = 0;
    std::vector<ProcSample> samples;
    qint64 nextSample = t.elapsed() + 10000;
    run(
        4000 + qint64{seconds} * 1000,
        [&] {
            const auto ss = api_->sessions();
            for (const auto& s : ss)
                if (s.worker_pid())
                    everSeenWorkers.insert(s.worker_pid());
            // Round-robin over the sessions; skip one that is still recovering.
            for (int attempt = 0; attempt < kSessions; ++attempt) {
                const std::string& want = sessionOf_[victim++ % kSessions];
                for (const auto& s : ss)
                    if (s.id() == want && connectedState(s.state()) && s.worker_pid() != 0) {
                        if (::kill(static_cast<pid_t>(s.worker_pid()), SIGKILL) == 0)
                            ++kills;
                        attempt = kSessions;
                        break;
                    }
            }
            if (t.elapsed() >= nextSample) {
                nextSample += 10000;
                samples.push_back(sample(pid));
                std::printf("[soak] t=%llds kills=%d core_rss_mb=%.1f core_fds=%d rings=%zu workers=%zu\n",
                            static_cast<long long>(t.elapsed() / 1000), kills, kbToMb(samples.back().rssKb),
                            samples.back().fds, ringCount(), childrenOf(pid).size());
                std::fflush(stdout);
            }
        },
        killEveryMs);

    // Let the last victim recover, then compare with the baseline.
    // A session killed again and again backs off up to 60 s (§14.4): allow for the longest delay.
    ASSERT_TRUE(waitAllConnected(75000)) << "every killed session must recover (PERF-008)";
    focus();
    run(t.elapsed() + 3000, nullptr, 0);
    noteWorkers();
    const ProcSample end = sample(pid);
    const auto diag = api_->diagnostics();
    std::uint64_t restarts = 0, reconnects = 0;
    for (const auto& m : diag.session_metrics()) {
        restarts += m.worker_restarts();
        reconnects += m.reconnect_count();
    }
    const std::size_t rings = ringCount();
    const auto children = childrenOf(pid);
    std::printf("[soak] duration_s=%d kills=%d worker_restarts=%llu reconnects=%llu\n", seconds, kills,
                static_cast<unsigned long long>(restarts), static_cast<unsigned long long>(reconnects));
    std::printf(
        "[soak] core_rss_mb baseline=%.1f end=%.1f peak=%.1f | core_fds baseline=%d end=%d | threads baseline=%d "
        "end=%d\n",
        kbToMb(baseline.rssKb), kbToMb(end.rssKb), kbToMb(end.peakKb), baseline.fds, end.fds, baseline.threads,
        end.threads);
    std::printf("[soak] rings=%zu (%s) worker_processes=%zu workers_ever=%zu\n", rings,
                legacyRings() ? "named shm" : "sealed memfd in core", children.size(), everSeenWorkers.size());

    EXPECT_GT(kills, 0);
    EXPECT_EQ(static_cast<int>(reconnects), kills) << "every kill is one recovered session";
    EXPECT_EQ(rings, static_cast<std::size_t>(kSessions))
        << "one ring per session: rings of killed workers must be released (named: unlinked; memfd: descriptor closed)";
    EXPECT_EQ(children.size(), static_cast<std::size_t>(kSessions)) << "no stray worker processes";
    EXPECT_LE(end.fds, baseline.fds + 4) << "file descriptors leaked in remotewm-core";
    EXPECT_LE(end.threads, baseline.threads + 2);
    // Memory: bounded growth over the baseline (allocator noise allowed, a per-kill leak is not).
    if (kCheckBudgets) {
        EXPECT_LT(end.rssKb, baseline.rssKb + 16 * 1024 + baseline.rssKb / 4) << "remotewm-core RSS grew without bound";
    }
    if (kCheckBudgets && samples.size() >= 4) {
        const long firstHalf = samples[samples.size() / 2 - 1].rssKb, last = samples.back().rssKb;
        EXPECT_LT(last, firstHalf + 8 * 1024) << "RSS still climbing in the second half of the soak";
    }

    // Orderly shutdown: nothing of ours may remain.
    api_.reset();
    core_.terminate();
    ASSERT_TRUE(core_.waitForFinished(15000));
    ASSERT_TRUE(waitFor(
        [&] {
            for (auto w : everSeenWorkers)
                if (alive(w))
                    return false;
            return true;
        },
        10000))
        << "worker processes outlived remotewm-core";
    EXPECT_TRUE(waitFor([&] { return ringsOf(sessionHex_).empty(); }, 5000)) << "shm rings left behind after shutdown";
}

}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
