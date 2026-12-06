// start_stream (ADR 0013): request validation, keying from the TLS exporter, and the Linux process-per-session
// sender service. See stream_service.h.
#include "stream_service.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string_view>

#include "companion.pb.h"
#include "remotewm/base/log.h"

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

#include "remotewm/base/posix.h"
#endif

namespace remotewm::companion {
namespace pb = remotewm::companion::v1;

Status StreamConfig::validate() const {
    if (!enabled)
        return {};
    if (maxSessions < 1 || maxSessions > 16)
        return fail(ErrorCode::InvalidArgument, "stream.max_sessions must be 1..16");
    if (maxFps < 1 || maxFps > 240)
        return fail(ErrorCode::InvalidArgument, "stream.max_fps must be 1..240");
    if (!validStreamCodecName(codec))
        return fail(ErrorCode::InvalidArgument, "stream.codec: unknown codec " + codec);
    if (display.size() > 64)
        return fail(ErrorCode::InvalidArgument, "stream.display too long");
    if (!hostPath.empty() && hostPath[0] != '/')
        return fail(ErrorCode::InvalidArgument, "stream.host_path must be absolute");
    return {};
}

bool validStreamCodecName(const std::string& n) noexcept {
    return n == "tiles-zstd" || n == "tiles-lz4" || n == "h264" || n == "hevc" || n == "av1";
}

void serveStartStream(const pb::StartStreamRequest& req, tls::Connection& conn, const std::string& owner,
                      IStreamService* service, pb::Response& resp, std::string& auditDetail) {
    auto reply = [&](pb::StatusCode code, const std::string& msg) {
        resp.set_status(code);
        resp.set_message(msg);
    };
    if (req.session_id().size() != 16 || std::ranges::all_of(req.session_id(), [](char c) { return c == 0; })) {
        reply(pb::STATUS_INVALID_ARGUMENT, "session_id must be 16 random bytes");
        return;
    }
    if (!req.codec().empty() && !validStreamCodecName(req.codec())) {
        reply(pb::STATUS_INVALID_ARGUMENT, "unknown codec");
        return;
    }
    if (req.max_fps() > 240) {
        reply(pb::STATUS_INVALID_ARGUMENT, "max_fps must be at most 240");
        return;
    }
    std::string why;
    if (!service || !service->available(&why)) {
        reply(pb::STATUS_UNSUPPORTED,
              service ? why.substr(0, 200) : "this endpoint offers no RemoteWM stream (config: stream)");
        return;
    }
    StreamSessionArgs args;
    args.owner = owner;
    std::memcpy(args.sessionId.data(), req.session_id().data(), 16);
    args.codec = req.codec();
    args.maxFps = req.max_fps();
    auto key = conn.exportKeyingMaterial(tls::kStreamExporterLabel, req.session_id());
    if (!key) {
        reply(pb::STATUS_INTERNAL, "cannot derive the session secret");
        return;
    }
    args.secret = *key;
    std::fill(key->begin(), key->end(), 0);
    auto started = service->start(args);
    std::fill(args.secret.begin(), args.secret.end(), 0);  // start() wipes it too; belt and braces
    if (!started) {
        const auto code = started.error().code == ErrorCode::ResourceExhausted ? pb::STATUS_RATE_LIMITED
                          : started.error().code == ErrorCode::Unsupported     ? pb::STATUS_UNSUPPORTED
                                                                               : pb::STATUS_UNAVAILABLE;
        reply(code, started.error().message.substr(0, 200));
        return;
    }
    reply(pb::STATUS_OK, "");
    auto* out = resp.mutable_start_stream();
    out->set_udp_port(started->udpPort);
    out->set_transport("udp");
    out->set_width(started->width);
    out->set_height(started->height);
    out->set_codec(started->codec);
    out->set_capture(started->capture);
    auditDetail =
        "codec=" + started->codec + " udp_port=" + std::to_string(started->udpPort) + " capture=" + started->capture;
}

#ifndef _WIN32
namespace {

constexpr const char* kLog = "companion.stream";

std::string selfDir() {
    std::error_code ec;
    auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::string() : p.parent_path().string();
}

class ProcessStreamService final : public IStreamService {
public:
    ProcessStreamService(StreamConfig c, std::function<bool(const std::string&)> authorised,
                         std::function<bool(const std::string&)> unlockAllowed)
        : cfg_(std::move(c)), authorised_(std::move(authorised)), unlockAllowed_(std::move(unlockAllowed)) {
        if (cfg_.display.empty())
            if (const char* d = std::getenv("DISPLAY"))
                cfg_.display = d;
        if (cfg_.hostPath.empty())
            cfg_.hostPath = selfDir() + "/remotewm-stream-host";
        monitor_ = std::thread([this] { monitorLoop(); });
    }
    ~ProcessStreamService() override {
        stopAll();
        {
            std::lock_guard lk(m_);
            quit_ = true;
        }
        cv_.notify_all();
        if (monitor_.joinable())
            monitor_.join();
    }

    bool available(std::string* why) const override {
        if (!cfg_.enabled) {
            if (why)
                *why = "the RemoteWM stream is disabled on this endpoint (config: stream.enabled)";
            return false;
        }
        if (cfg_.display.empty()) {
            if (why)
                *why = "no X display to stream (config: stream.display, or DISPLAY)";
            return false;
        }
        if (::access(cfg_.hostPath.c_str(), X_OK) != 0) {
            if (why)
                *why = "remotewm-stream-host is not installed next to the companion";
            return false;
        }
        return true;
    }

    Result<StreamSessionInfo> start(StreamSessionArgs& a) override {
        struct Wipe {
            tls::Bytes32& s;
            ~Wipe() { std::fill(s.begin(), s.end(), 0); }
        } wipe{a.secret};
        if (cfg_.udpPort != 0)
            stopAll();  // a fixed port serves one session at a time: a new request (a re-arm) replaces it
        {
            std::lock_guard lk(m_);
            reapLocked();
            if (static_cast<int>(sessions_.size()) >= cfg_.maxSessions)
                return fail(ErrorCode::ResourceExhausted, "too many stream sessions on this endpoint");
        }
        const std::string codec = a.codec.empty() ? cfg_.codec : a.codec;
        const std::uint32_t fps = a.maxFps ? std::min(a.maxFps, cfg_.maxFps) : cfg_.maxFps;
        // ADR 0014: the console policy follows the controller's `unlock` scope; the greeter is the helper's business.
        const bool unlock = unlockAllowed_ && unlockAllowed_(a.owner);
        const std::string helper = unlock ? greeterSocket() : std::string();
        if (!helper.empty()) {
            std::string why;
            auto viaHelper = startViaGreeterHelper(helper, a, codec, fps, why);
            if (viaHelper)
                return viaHelper;
            if (why.rfind("NOT_GREETER", 0) != 0)
                log::warn(kLog, "stream.greeter_helper_failed", {{"reason", why.substr(0, 200)}});
        }
        const std::string policy = !unlock ? "withhold" : helper.empty() ? "show" : "handoff";
        auto local = startLocal(a, codec, fps, policy, unlock);
        if (!local && local.error().code == ErrorCode::Cancelled && !helper.empty()) {
            // The sender found the greeter in front (the console switched between the two checks): once more.
            std::string why;
            if (auto again = startViaGreeterHelper(helper, a, codec, fps, why))
                return again;
            return fail(ErrorCode::Unavailable, "the console is switching between the greeter and a session; retry");
        }
        return local;
    }

    void revokeOwner(const std::string& owner) override {
        std::lock_guard lk(m_);
        for (auto& s : sessions_)
            if (s.owner == owner)
                terminateLocked(s);
    }
    void stopAll() override {
        std::unique_lock lk(m_);
        for (auto& s : sessions_)
            terminateLocked(s);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!sessions_.empty() && std::chrono::steady_clock::now() < until) {
            reapLocked();
            lk.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            lk.lock();
        }
        for (auto& s : sessions_) {
            if (s.pid > 0) {
                ::kill(s.pid, SIGKILL);
                ::waitpid(s.pid, nullptr, 0);
            }
            if (s.helperFd >= 0)
                ::close(s.helperFd);
        }
        sessions_.clear();
    }
    int activeSessions() const override {
        std::lock_guard lk(m_);
        return static_cast<int>(sessions_.size());
    }

private:
    struct Session {
        pid_t pid = -1;     // a local remotewm-stream-host, or -1 for a greeter stream run by the helper
        int helperFd = -1;  // the helper connection that lives as long as its sender (ADR 0014)
        std::string owner;
        bool unlock = false;
        std::chrono::steady_clock::time_point termAt{};  // SIGTERM sent (epoch: not yet)
    };

    std::string greeterSocket() const {
        if (cfg_.greeterSocket == "off")
            return {};
        const std::string path = cfg_.greeterSocket.empty() ? "/run/remotewm-greeter.sock" : cfg_.greeterSocket;
        return ::access(path.c_str(), F_OK) == 0 ? path : std::string();
    }

    // Reads "READY ..." (or "INACTIVE ...") from the sender's ready pipe within 8 s.
    static std::string readReady(int fd) {
        std::string line;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (line.find('\n') == std::string::npos && line.size() < 256) {
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now())
                    .count();
            if (left <= 0)
                break;
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, static_cast<int>(left)) <= 0)
                break;
            char buf[128];
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n <= 0)
                break;
            line.append(buf, static_cast<std::size_t>(n));
        }
        return line;
    }
    static bool parseReady(const std::string& line, StreamSessionInfo& info) {
        char cdc[33] = {}, cap[65] = {};
        unsigned port = 0, w = 0, h = 0;
        if (std::sscanf(line.c_str(), "READY %u %u %u %32s %64s", &port, &w, &h, cdc, cap) != 5 || port == 0 ||
            port > 65535)
            return false;
        info.udpPort = static_cast<std::uint16_t>(port);
        info.width = w;
        info.height = h;
        info.codec = cdc;
        info.capture = cap;
        return true;
    }

    Result<StreamSessionInfo> startLocal(StreamSessionArgs& a, const std::string& codec, std::uint32_t fps,
                                         const std::string& policy, bool unlock) {
        int psk[2] = {-1, -1}, ready[2] = {-1, -1};
        if (remotewm::posix::pipe(psk) != 0 || remotewm::posix::pipe(ready) != 0) {
            for (int fd : {psk[0], psk[1], ready[0], ready[1]})
                if (fd >= 0)
                    ::close(fd);
            return fail(ErrorCode::IoError, "pipe failed");
        }
        std::vector<std::string> args = {cfg_.hostPath,
                                         "--display",
                                         cfg_.display,
                                         "--listen",
                                         "0.0.0.0:" + std::to_string(cfg_.udpPort),
                                         "--transport",
                                         "udp",
                                         "--codec",
                                         codec,
                                         "--max-fps",
                                         std::to_string(fps),
                                         "--psk-fd",
                                         "3",
                                         "--ready-fd",
                                         "4",
                                         "--session",
                                         "--console-policy",
                                         policy};
        std::vector<char*> argv;
        for (auto& s : args)
            argv.push_back(s.data());
        argv.push_back(nullptr);
        const pid_t pid = ::fork();
        if (pid < 0) {
            for (int fd : {psk[0], psk[1], ready[0], ready[1]})
                ::close(fd);
            return fail(ErrorCode::IoError, "fork failed");
        }
        if (pid == 0) {     // child: async-signal-safe calls only
            sigset_t none;  // the companion blocks SIGTERM/SIGINT for sigwait(); the mask survives exec
            sigemptyset(&none);
            ::pthread_sigmask(SIG_SETMASK, &none, nullptr);
            // No PR_SET_PDEATHSIG: it fires when the forking *thread* (a connection thread) ends. The sender ends
            // by itself when its client is gone (session mode) and the companion terminates it on stop/revoke.
            if (::dup2(psk[0], 3) < 0 || ::dup2(ready[1], 4) < 0)
                ::_exit(127);
            ::close_range(5, ~0U, 0);
            ::execv(argv[0], argv.data());
            ::_exit(127);
        }
        ::close(psk[0]);
        ::close(ready[1]);
        const bool wrote = ::write(psk[1], a.secret.data(), a.secret.size()) == static_cast<ssize_t>(a.secret.size());
        ::close(psk[1]);
        const std::string line = wrote ? readReady(ready[0]) : std::string();
        ::close(ready[0]);
        StreamSessionInfo info;
        if (!parseReady(line, info)) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, nullptr, 0);
            if (line.rfind("INACTIVE", 0) == 0)
                return fail(ErrorCode::Cancelled, "seat0 does not show " + cfg_.display);
            log::warn(kLog, "stream.start_failed", {{"display", cfg_.display}});
            return fail(ErrorCode::Unavailable,
                        "the stream sender did not start (capture of " + cfg_.display + " failed?)");
        }
        {
            std::lock_guard lk(m_);
            Session s;
            s.pid = pid;
            s.owner = a.owner;
            s.unlock = unlock;
            sessions_.push_back(std::move(s));
        }
        log::info(kLog, "stream.started",
                  {{"pid", static_cast<std::int64_t>(pid)},
                   {"port", info.udpPort},
                   {"codec", info.codec},
                   {"console_policy", policy}});
        return info;
    }

    // ADR 0014: asks remotewm-greeter-helper (root) to start the sender on the greeter's display. The two pipe ends
    // travel as descriptors; the secret is written here only after the helper said OK. `why` starts with
    // "NOT_GREETER" when seat0 does not show a greeter (then the caller streams the user's display as usual).
    Result<StreamSessionInfo> startViaGreeterHelper(const std::string& path, StreamSessionArgs& a,
                                                    const std::string& codec, std::uint32_t fps, std::string& why) {
        const int sock = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (sock < 0 || path.size() >= sizeof addr.sun_path) {
            if (sock >= 0)
                ::close(sock);
            why = "greeter helper socket";
            return fail(ErrorCode::Unavailable, why);
        }
        std::memcpy(addr.sun_path, path.c_str(), path.size());
        if (::connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
            ::close(sock);
            why = "cannot connect to " + path;
            return fail(ErrorCode::Unavailable, why);
        }
        int psk[2] = {-1, -1}, ready[2] = {-1, -1};
        if (remotewm::posix::pipe(psk) != 0 || remotewm::posix::pipe(ready) != 0) {
            for (int fd : {psk[0], psk[1], ready[0], ready[1], sock})
                if (fd >= 0)
                    ::close(fd);
            why = "pipe failed";
            return fail(ErrorCode::IoError, why);
        }
        const std::string req = greeterStartRequest(codec, fps, cfg_.udpPort);
        iovec iov{const_cast<char*>(req.data()), req.size()};
        alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * 2)] = {};
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = ctrl;
        msg.msg_controllen = sizeof ctrl;
        cmsghdr* c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * 2);
        const int pass[2] = {psk[0], ready[1]};
        std::memcpy(CMSG_DATA(c), pass, sizeof pass);
        const bool sent = ::sendmsg(sock, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(req.size());
        ::close(psk[0]);
        ::close(ready[1]);
        std::string answer;
        while (sent && answer.find('\n') == std::string::npos && answer.size() < 256) {
            pollfd p{sock, POLLIN, 0};
            if (::poll(&p, 1, 5000) <= 0)
                break;
            char buf[128];
            const ssize_t n = ::recv(sock, buf, sizeof buf, 0);
            if (n <= 0)
                break;
            answer.append(buf, static_cast<std::size_t>(n));
        }
        if (answer.rfind("OK", 0) != 0) {
            for (int fd : {psk[1], ready[0], sock})
                ::close(fd);
            why =
                answer.empty() ? std::string("no answer from the greeter helper") : answer.substr(0, answer.find('\n'));
            return fail(ErrorCode::Unavailable, why);
        }
        const bool wrote = ::write(psk[1], a.secret.data(), a.secret.size()) == static_cast<ssize_t>(a.secret.size());
        ::close(psk[1]);
        const std::string line = wrote ? readReady(ready[0]) : std::string();
        ::close(ready[0]);
        StreamSessionInfo info;
        if (!parseReady(line, info)) {
            ::close(sock);  // the helper stops its sender
            why = line.rfind("INACTIVE", 0) == 0 ? "NOT_GREETER the greeter went away" : "greeter sender did not start";
            return fail(ErrorCode::Unavailable, why);
        }
        {
            std::lock_guard lk(m_);
            Session s;
            s.helperFd = sock;
            s.owner = a.owner;
            s.unlock = true;
            sessions_.push_back(std::move(s));
        }
        log::info(kLog, "stream.started", {{"greeter", true}, {"port", info.udpPort}, {"codec", info.codec}});
        return info;
    }

    void terminateLocked(Session& s) {
        if (s.termAt == std::chrono::steady_clock::time_point{}) {
            if (s.pid > 0)
                ::kill(s.pid, SIGTERM);
            if (s.helperFd >= 0)
                ::shutdown(s.helperFd, SHUT_RDWR);  // the helper stops the greeter's sender
            s.termAt = std::chrono::steady_clock::now();
        }
    }
    void reapLocked() {
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(sessions_, [&](Session& s) {
            if (s.helperFd >= 0) {
                pollfd p{s.helperFd, POLLIN, 0};
                char ch;
                if (::poll(&p, 1, 0) > 0 && ::recv(s.helperFd, &ch, 1, MSG_DONTWAIT) <= 0) {
                    ::close(s.helperFd);
                    log::info(kLog, "stream.ended", {{"greeter", true}});
                    return true;
                }
                return false;
            }
            int status = 0;
            if (::waitpid(s.pid, &status, WNOHANG) == s.pid) {
                log::info(kLog, "stream.ended",
                          {{"pid", static_cast<std::int64_t>(s.pid)},
                           {"status", WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status)}});
                return true;
            }
            if (s.termAt != std::chrono::steady_clock::time_point{} && now - s.termAt > std::chrono::seconds(2))
                ::kill(s.pid, SIGKILL);
            return false;
        });
    }
    void monitorLoop() {
        std::unique_lock lk(m_);
        while (!quit_) {
            cv_.wait_for(lk, std::chrono::milliseconds(500));
            reapLocked();
            if (++tick_ % 4 == 0 && authorised_)
                for (auto& s : sessions_)
                    if (!authorised_(s.owner) || (s.unlock && unlockAllowed_ && !unlockAllowed_(s.owner)))
                        terminateLocked(s);
        }
    }

    StreamConfig cfg_;
    std::function<bool(const std::string&)> authorised_, unlockAllowed_;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::vector<Session> sessions_;
    bool quit_ = false;
    std::uint64_t tick_ = 0;
    std::thread monitor_;
};

}  // namespace

std::unique_ptr<IStreamService> makeProcessStreamService(StreamConfig config,
                                                         std::function<bool(const std::string&)> authorised,
                                                         std::function<bool(const std::string&)> unlockAllowed) {
    return std::make_unique<ProcessStreamService>(std::move(config), std::move(authorised), std::move(unlockAllowed));
}

std::string greeterStartRequest(const std::string& codec, std::uint32_t maxFps, std::uint16_t udpPort) {
    return "START 1 " + (validStreamCodecName(codec) ? codec : std::string("tiles-zstd")) + " " +
           std::to_string(std::clamp<std::uint32_t>(maxFps, 1, 240)) + " " + std::to_string(udpPort) + "\n";
}
#endif

}  // namespace remotewm::companion
