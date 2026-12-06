// Shared fixture for the remotewm-core integration tests: core lib in-process + real
// remotewm-mock-worker subprocesses, temp runtime/data dirs, a real API client over the local socket.
#pragma once
#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QLocalSocket>
#include <QTemporaryDir>
#include <QThread>
#include <csignal>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core.h"
#include "core_api.pb.h"
#include "remotewm/base/log.h"
#include "remotewm/frame/frame_ring.h"  // must precede Qt headers (member named `slots`)
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/client.h"
#include "remotewm/storage/testing.h"
#include "remotewm/vault/one_shot_channel.h"

using namespace remotewm;
namespace fs = std::filesystem;

namespace remotewm_core_test {

inline const std::string kPassword = "hunter2-RemoteWM-SECRET-9471";

inline std::mutex g_logMutex;
inline std::string g_logs;

inline std::string passwordHash() {
    return QCryptographicHash::hash(QByteArray::fromStdString(kPassword), QCryptographicHash::Sha256)
        .toHex()
        .toStdString();
}

// REMOTEWM_TEST_LEGACY_TRANSPORT=1 runs the whole suite in the pre-migration mode: mock workers use
// named shm rings + inline credentials (core started with allowInlineWorkerCredentials, i.e.
// `--allow-inline-worker-credentials`) and the test client does not accept ring descriptors.
inline bool legacyTransport() {
    return qEnvironmentVariableIntValue("REMOTEWM_TEST_LEGACY_TRANSPORT") == 1;
}

inline int openFdCount() {
    int n = 0;
    std::error_code ec;
    for (auto it = fs::directory_iterator("/proc/self/fd", ec); !ec && it != fs::directory_iterator(); it.increment(ec))
        ++n;
    return n;
}

inline void pump(int ms) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(2);
    }
}

inline bool waitFor(const std::function<bool()>& pred, int timeoutMs = 8000) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        if (pred())
            return true;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(2);
    }
    return pred();
}

class ApiClient {
public:
    explicit ApiClient(const QString& path) : client_(path) {
        client_.setAutoReconnect(false);
        QObject::connect(&client_, &ipc::Client::messageReceived, &client_, [this](const QByteArray& payload) {
            ipc::ReceivedFds fds = client_.takeReceivedFds();
            v1::CoreToClient m;
            if (!m.ParseFromArray(payload.constData(), static_cast<int>(payload.size())))
                return;
            if (m.has_response()) {
                responses_[m.response().request_id()] = m.response();
                return;
            }
            fdsSeen_ += fds.size();
            if (m.event().has_surface_changed()) {
                const auto& sc = m.event().surface_changed();
                if (sc.surface().shm().ring_fd_attached() && fds.size() == 1) {
                    rings_[sc.surface().surface_id()] =
                        Ring{sc.surface().shm().generation(), vault::UniqueFd(fds.take(0))};
                } else if (sc.removed()) {
                    rings_.erase(sc.surface().surface_id());
                }
            }
            events_.push_back(m.event());
        });
        QObject::connect(&client_, &ipc::Client::disconnected, &client_, [this] { disconnected_ = true; });
    }

    bool connectAndHello(v1::ClientKind kind = v1::CLIENT_KIND_SHELL) {
        if (!client_.connectBlocking(3000))
            return false;
        v1::ClientToCore req;
        req.mutable_hello()->set_schema_version(ipc::kSchemaVersion);
        req.mutable_hello()->set_min_schema_version(ipc::kMinSchemaVersion);
        req.mutable_hello()->set_client_kind(kind);
        auto r = request(req);
        return r.has_hello() && r.hello().schema_version() == ipc::kSchemaVersion;
    }

    v1::Response request(v1::ClientToCore req, int timeoutMs = 5000) {
        const std::uint64_t id = ++nextId_;
        req.set_request_id(id);
        EXPECT_TRUE(client_.send(req).has_value());
        waitFor([&] { return responses_.count(id) > 0 || disconnected_; }, timeoutMs);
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

    void fire(const v1::ClientToCore& req) { EXPECT_TRUE(client_.send(req).has_value()); }

    v1::Response invoke(const std::string& cmd, const std::map<std::string, std::string>& args = {}) {
        v1::ClientToCore req;
        req.mutable_invoke_command()->set_command_id(cmd);
        for (const auto& [k, v] : args)
            (*req.mutable_invoke_command()->mutable_args())[k] = v;
        return request(req);
    }

    std::optional<v1::Session> session(const std::string& id) {
        v1::ClientToCore req;
        req.mutable_list_sessions();
        auto r = request(req);
        for (const auto& s : r.list_sessions().sessions())
            if (s.id() == id)
                return s;
        return std::nullopt;
    }

    bool waitState(const std::string& id, v1::SessionState state, int timeoutMs = 10000) {
        return waitFor(
            [&] {
                auto s = session(id);
                return s && s->state() == state;
            },
            timeoutMs);
    }

    std::int64_t counter(const std::string& name) {
        v1::ClientToCore req;
        req.mutable_get_diagnostics();
        auto r = request(req);
        auto it = r.get_diagnostics().counters().find(name);
        return it == r.get_diagnostics().counters().end() ? 0 : it->second;
    }

    // First event at index >= from matching pred; pumps until timeout.
    std::optional<v1::StateEvent> waitEvent(const std::function<bool(const v1::StateEvent&)>& pred,
                                            std::size_t from = 0, int timeoutMs = 8000) {
        std::optional<v1::StateEvent> found;
        waitFor(
            [&] {
                for (std::size_t i = from; i < events_.size(); ++i)
                    if (pred(events_[i])) {
                        found = events_[i];
                        return true;
                    }
                return false;
            },
            timeoutMs);
        return found;
    }

    std::deque<v1::StateEvent>& events() { return events_; }
    // Opens a surface the way a shell does: from the descriptor that came with its
    // surface_changed event when there is one, by name for legacy named rings.
    Result<frame::FrameRingReader> openRing(const v1::SurfaceInfo& surface) {
        auto it = rings_.find(surface.surface_id());
        if (it != rings_.end() && it->second.generation == surface.shm().generation()) {
            const int dup = ::fcntl(it->second.fd.get(), F_DUPFD_CLOEXEC, 0);
            if (dup < 0)
                return fail(ErrorCode::IoError, "dup failed");
            return frame::FrameRingReader::openFd(dup);
        }
        if (surface.shm().shm_name().empty())
            return fail(ErrorCode::NotFound, "no ring descriptor received for this surface generation");
        return frame::FrameRingReader::open(surface.shm().shm_name());
    }
    bool hasRingFd(const std::string& surfaceId) const { return rings_.count(surfaceId) > 0; }
    std::size_t ringFdCount() const { return rings_.size(); }
    std::size_t fdsSeen() const { return fdsSeen_; }
    void dropRings() { rings_.clear(); }
    ipc::Client& raw() { return client_; }
    bool disconnected() const { return disconnected_; }

private:
    ipc::Client client_;
    std::map<std::uint64_t, v1::Response> responses_;
    std::deque<v1::StateEvent> events_;
    struct Ring {
        std::uint64_t generation = 0;
        vault::UniqueFd fd;
    };
    std::map<std::string, Ring> rings_;
    std::size_t fdsSeen_ = 0;
    std::uint64_t nextId_ = 0;
    bool disconnected_ = false;
};

class CoreTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(tmp_.isValid());
        runtime_ = tmp_.path() + "/run";
        data_ = tmp_.path() + "/data";
        qputenv("REMOTEWM_RUNTIME_DIR", runtime_.toLocal8Bit());
        qunsetenv("REMOTEWM_CORE_SOCKET");
        if (legacyTransport())
            qputenv("REMOTEWM_MOCK_WORKER_FLAGS", "--legacy-rings --legacy-credentials");
        else
            qunsetenv("REMOTEWM_MOCK_WORKER_FLAGS");
        // The real workers publish sealed memfds by default; the legacy run needs their named rings
        // too (its client cannot take descriptors).
        if (legacyTransport())
            qputenv("REMOTEWM_FD_RINGS", "0");
        else
            qunsetenv("REMOTEWM_FD_RINGS");
        startCore();
    }
    void TearDown() override {
        client_.reset();
        core_.reset();
        pump(50);
    }
    void startCore() {
        core::Options opt;
        opt.dataDir = data_;
        opt.vaultSealer = "insecure-dev-file";
        opt.watchDesktopLock = false;  // tests drive the lock handlers directly (one test uses a real bus)
        // Inline credentials only exist behind core's explicit test switch (legacy-transport runs).
        opt.allowInlineWorkerCredentials = legacyTransport();
        if (tune_)
            tune_(opt);
        core_ = std::make_unique<core::Core>(opt);
        auto st = core_->start();
        ASSERT_TRUE(st.has_value()) << (st ? "" : st.error().message);
        client_ = std::make_unique<ApiClient>(core_->socketPath());
        ASSERT_TRUE(client_->connectAndHello());
    }
    void stopCore() {
        client_.reset();
        core_.reset();
        pump(100);
    }
    static v1::ClientToCore subscribeRequest(bool frames = true, bool fdRings = !legacyTransport(),
                                             bool windows = false) {
        v1::ClientToCore req;
        req.mutable_subscribe()->set_include_snapshot(true);
        req.mutable_subscribe()->set_frame_notifications(frames);
        req.mutable_subscribe()->set_audit(true);
        req.mutable_subscribe()->set_accepts_fd_rings(fdRings);
        req.mutable_subscribe()->set_window_surfaces(windows);
        return req;
    }
    void subscribe(bool frames = true) {
        auto r = client_->request(subscribeRequest(frames));
        ASSERT_EQ(r.error().code(), v1::ERROR_CODE_OK);
    }
    v1::Endpoint addEndpoint(const std::string& name, const std::map<std::string, std::string>& options,
                             const std::string& credentialId = {},
                             const std::function<void(v1::Endpoint&)>& edit = {}) {
        v1::ClientToCore req;
        auto* e = req.mutable_upsert_endpoint()->mutable_endpoint();
        e->set_display_name(name);
        e->set_alias(name);
        e->set_trust_zone(v1::TRUST_ZONE_WORK);
        e->add_addresses("127.0.0.1");
        auto* p = e->add_profiles();
        p->set_name("default");
        p->set_protocol(v1::PROTOCOL_FAKE);
        p->set_is_default(true);
        p->set_username("tester");
        p->set_credential_id(credentialId);
        for (const auto& [k, v] : options)
            (*p->mutable_protocol_options())[k] = v;
        if (edit)
            edit(*e);
        auto r = client_->request(req);
        EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        return r.upsert_endpoint().endpoint();
    }
    std::string addCredential() {
        v1::ClientToCore req;
        auto* sc = req.mutable_set_credential();
        sc->mutable_credential()->set_name("test-cred");
        sc->mutable_credential()->set_username("tester");
        sc->mutable_credential()->set_kind(v1::CREDENTIAL_KIND_PASSWORD);
        sc->mutable_secret()->set_secret(kPassword);
        sc->mutable_secret()->set_sensitive(true);
        auto r = client_->request(req);
        EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        return r.set_credential().credential().id();
    }
    // Connects and returns the session id (bytes).
    std::string connect(const v1::Endpoint& e) {
        auto r = client_->invoke("session.connect", {{"endpoint", Uuid::fromBytes(e.id())->toString()}});
        EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        auto it = r.invoke_command().result().find("session");
        EXPECT_NE(it, r.invoke_command().result().end());
        if (it == r.invoke_command().result().end())
            return {};
        return Uuid::parse(it->second)->toBytes();
    }
    void sendKey(const std::string& session, bool pressed) {
        v1::ClientToCore req;
        auto* k = req.mutable_input()->mutable_keyboard();
        k->set_session_id(session);
        k->set_keysym(0x61);
        k->set_pressed(pressed);
        client_->fire(req);
    }
    void focus(const std::string& session) {
        v1::ClientToCore req;
        req.mutable_report_focus()->mutable_focus()->set_session_id(session);
        EXPECT_EQ(client_->request(req).error().code(), v1::ERROR_CODE_OK);
    }

    QTemporaryDir tmp_{"/tmp/remotewm-core-test-XXXXXX"};
    v1::GetStatusResponse status() {
        v1::ClientToCore req;
        req.mutable_get_status();
        return client_->request(req).get_status();
    }
    // Lines the mock worker appended to its mock.record_file.
    static std::vector<std::string> recorded(const std::string& path) {
        std::vector<std::string> out;
        std::ifstream in(path);
        for (std::string line; std::getline(in, line);)
            out.push_back(line);
        return out;
    }
    static bool recordedLine(const std::string& path, const std::string& needle, std::size_t from = 0) {
        const auto lines = recorded(path);
        for (std::size_t i = from; i < lines.size(); ++i)
            if (lines[i].find(needle) != std::string::npos)
                return true;
        return false;
    }
    // Appends a command line to a mock worker's mock.control_file.
    static void control(const std::string& path, const std::string& line) {
        std::ofstream(path, std::ios::app) << line << "\n";
    }
    std::string path(const char* name) const { return (tmp_.path() + "/" + name).toStdString(); }
    v1::Workspace addWorkspace(const std::string& name, const std::vector<std::string>& endpointIds,
                               const std::function<void(v1::Workspace&)>& edit = {}) {
        v1::ClientToCore req;
        auto* w = req.mutable_upsert_workspace()->mutable_workspace();
        w->set_name(name);
        for (const auto& id : endpointIds) {
            auto* t = w->add_tiles();
            t->set_endpoint_id(id);
            t->mutable_rect()->set_width(1);
            t->mutable_rect()->set_height(1);
        }
        if (edit)
            edit(*w);
        auto r = client_->request(req);
        EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        return r.upsert_workspace().workspace();
    }
    std::optional<v1::Session> sessionOf(const v1::Endpoint& e) {
        v1::ClientToCore req;
        req.mutable_list_sessions();
        auto r = client_->request(req);
        for (const auto& s : r.list_sessions().sessions())
            if (s.endpoint_id() == e.id())
                return s;
        return std::nullopt;
    }
    bool waitEndpointState(const v1::Endpoint& e, v1::SessionState state, int timeoutMs = 10000) {
        return waitFor(
            [&] {
                auto s = sessionOf(e);
                return s && s->state() == state;
            },
            timeoutMs);
    }

    std::function<void(core::Options&)> tune_;
    QString runtime_, data_;
    std::unique_ptr<core::Core> core_;
    std::unique_ptr<ApiClient> client_;
};

}  // namespace remotewm_core_test
