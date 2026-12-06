// Threaded RFB client: owns a transport + Session, runs a poll loop on its own thread and
// exposes a thread-safe command queue. All IFrameSink / ISessionEvents callbacks fire on the
// engine thread.
#pragma once
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "remotewm/rfb/session.h"
#include "remotewm/rfb/transport.h"

namespace remotewm::rfb {

struct ClientConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 5900;
    std::chrono::milliseconds connectTimeout{10000};
    std::string tlsServerName;  // SNI; defaults to host
    SessionConfig session;
    // Optional transport factory (tests, tunnels). Default: TcpTransport::connect(host, port).
    std::function<Result<std::unique_ptr<ITransport>>()> transportFactory;
};

class Client {
public:
    Client(ClientConfig config, IFrameSink& sink, ISessionEvents& events);
    ~Client();  // stops and joins
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    Status start();  // spawn the engine thread (connects asynchronously)
    void stop();     // request shutdown and join; idempotent
    bool running() const noexcept { return threadRunning_.load(); }

    // Thread-safe commands (queued to the engine thread).
    void sendKey(std::uint32_t keysym, bool down);
    void sendPointer(std::uint16_t x, std::uint16_t y, std::uint8_t buttonMask);
    void clientCutText(std::string utf8);
    void releaseAll();
    // Settled through ISessionEvents::desktopSizeRequestSettled (engine thread), unless the client is
    // stopped or its session has ended before the command was processed.
    void requestDesktopSize(std::uint16_t width, std::uint16_t height);
    void setVisibilityTier(VisibilityTier tier);
    void setTargetFps(std::uint32_t fps);  // 0 = tier default pacing (Session::setTargetFps)
    void requestFullRefresh();
    void post(std::function<void(Session&)> fn);  // arbitrary work on the engine thread

    // Thread-safe snapshots.
    SessionState state() const;
    Failure failure() const;
    Capabilities capabilities() const;
    Stats stats() const;
    bool waitForState(SessionState wanted,
                      std::chrono::milliseconds timeout) const;  // true if reached; false on timeout/failure

private:
    void run();
    void publish(const Session& s);
    void failEarly(FailureKind kind, const Error& e);
    void wake();

    ClientConfig cfg_;
    IFrameSink& sink_;
    ISessionEvents& events_;
    std::thread thread_;
    std::atomic<bool> stop_{false}, threadRunning_{false};
    int wakeFd_ = -1;       // remotewm::posix::WakeFd (eventfd on Linux, a socket pair on Windows)
    int wakeWriteFd_ = -1;  // == wakeFd_ for an eventfd

    mutable std::mutex mu_;
    std::vector<std::function<void(Session&)>> queue_;
    std::atomic<bool> commandsPending_{false};  // input waiting: stop reading/decoding and send it first
    SessionState state_ = SessionState::Idle;
    Failure failure_;
    Capabilities caps_;
    Stats stats_;
};

}  // namespace remotewm::rfb
