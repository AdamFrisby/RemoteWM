#include "remotewm/rfb/client.h"

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>

#include "remotewm/base/log.h"
#include "remotewm/rfb/des.h"

namespace remotewm::rfb {

Client::Client(ClientConfig config, IFrameSink& sink, ISessionEvents& events)
    : cfg_(std::move(config)), sink_(sink), events_(events) {
    wakeFd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
}

Client::~Client() {
    stop();
    if (wakeFd_ >= 0)
        ::close(wakeFd_);
}

Status Client::start() {
    if (thread_.joinable())
        return fail(ErrorCode::AlreadyExists, "client already started");
    if (wakeFd_ < 0)
        return fail(ErrorCode::IoError, "eventfd unavailable");
    stop_ = false;
    threadRunning_ = true;
    {
        std::lock_guard lock(mu_);
        state_ = SessionState::Handshaking;
        failure_ = {};
    }
    thread_ = std::thread([this] {
        run();
        threadRunning_ = false;
    });
    return {};
}

void Client::stop() {
    stop_ = true;
    wake();
    if (thread_.joinable())
        thread_.join();
}

void Client::wake() {
    if (wakeFd_ >= 0) {
        const std::uint64_t one = 1;
        [[maybe_unused]] const auto n = ::write(wakeFd_, &one, sizeof(one));
    }
}

void Client::post(std::function<void(Session&)> fn) {
    {
        std::lock_guard lock(mu_);
        queue_.push_back(std::move(fn));
    }
    commandsPending_.store(true, std::memory_order_release);
    wake();
}

void Client::sendKey(std::uint32_t keysym, bool down) {
    post([=](Session& s) { (void)s.sendKey(keysym, down); });
}
void Client::sendPointer(std::uint16_t x, std::uint16_t y, std::uint8_t mask) {
    post([=](Session& s) { (void)s.sendPointer(x, y, mask); });
}
void Client::clientCutText(std::string utf8) {
    post([t = std::move(utf8)](Session& s) { (void)s.clientCutText(t); });
}
void Client::releaseAll() {
    post([](Session& s) { (void)s.releaseAll(); });
}
void Client::requestDesktopSize(std::uint16_t w, std::uint16_t h) {
    post([this, w, h](Session& s) {
        auto st = s.requestDesktopSize(w, h, Session::Clock::now());
        if (st)
            return;            // on the wire: the session settles it
        DesktopSizeOutcome o;  // nothing was sent: answer right away
        o.status = std::move(st);
        o.requestedWidth = w;
        o.requestedHeight = h;
        o.width = s.capabilities().width;
        o.height = s.capabilities().height;
        events_.desktopSizeRequestSettled(o);
    });
}
void Client::setVisibilityTier(VisibilityTier tier) {
    post([=](Session& s) { s.setVisibilityTier(tier, Session::Clock::now()); });
}
void Client::setTargetFps(std::uint32_t fps) {
    post([=](Session& s) { s.setTargetFps(fps, Session::Clock::now()); });
}
void Client::requestFullRefresh() {
    post([](Session& s) { s.requestFullRefresh(Session::Clock::now()); });
}

SessionState Client::state() const {
    std::lock_guard lock(mu_);
    return state_;
}
Failure Client::failure() const {
    std::lock_guard lock(mu_);
    return failure_;
}
Capabilities Client::capabilities() const {
    std::lock_guard lock(mu_);
    return caps_;
}
Stats Client::stats() const {
    std::lock_guard lock(mu_);
    return stats_;
}

bool Client::waitForState(SessionState wanted, std::chrono::milliseconds timeout) const {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        const SessionState s = state();
        if (s == wanted)
            return true;
        if (s == SessionState::Failed || s == SessionState::Closed)
            return false;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

void Client::publish(const Session& s) {
    std::lock_guard lock(mu_);
    state_ = s.state();
    failure_ = s.failure();
    caps_ = s.capabilities();
    stats_ = s.stats();
}

void Client::failEarly(FailureKind kind, const Error& e) {
    Failure f{kind, e};
    {
        std::lock_guard lock(mu_);
        state_ = SessionState::Failed;
        failure_ = f;
    }
    events_.stateChanged(SessionState::Failed, &f);
}

void Client::run() {
    using Clock = Session::Clock;
    std::unique_ptr<ITransport> transport;
    if (cfg_.transportFactory) {
        auto t = cfg_.transportFactory();
        if (!t)
            return failEarly(FailureKind::ConnectFailed, t.error());
        transport = std::move(*t);
    } else {
        auto t = TcpTransport::connect(cfg_.host, cfg_.port, cfg_.connectTimeout);
        if (!t)
            return failEarly(FailureKind::ConnectFailed, t.error());
        transport = std::move(*t);
    }

    Session session(cfg_.session, sink_, events_);
    session.start(Clock::now(), transport->isLoopbackPeer(), transport->isEncrypted());
    publish(session);
    TlsTransport* tls = nullptr;  // non-owning; set while a TLS upgrade awaits completion
    std::vector<std::uint8_t> buf(64 * 1024);
    std::uint64_t bytesOut = 0;

    auto dead = [&] { return session.state() == SessionState::Failed; };

    while (!stop_ && !dead()) {
        {  // commands
            std::vector<std::function<void(Session&)>> cmds;
            {
                std::lock_guard lock(mu_);
                cmds.swap(queue_);
                commandsPending_.store(false, std::memory_order_relaxed);
            }
            for (auto& c : cmds)
                c(session);
        }
        (void)session.tick(Clock::now());

        // flush output
        auto& out = session.output();
        std::size_t off = 0;
        bool ioError = false;
        while (off < out.size()) {
            auto w = transport->write(std::span<const std::uint8_t>(out).subspan(off));
            if (!w) {
                session.transportClosed(w.error().message);
                ioError = true;
                break;
            }
            if (*w == 0)
                break;
            off += *w;
            bytesOut += *w;
        }
        if (ioError)
            break;
        if (off > 0)
            secureZero(out.data(), off);  // written bytes may include a VeNCrypt Plain password
        out.erase(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(off));
        if (auto st = transport->flush(); !st) {
            session.transportClosed(st.error().message);
            break;
        }

        // TLS upgrade requested by VeNCrypt (only once our plaintext output is fully flushed)
        if (out.empty() && !transport->wantsWrite()) {
            if (auto req = session.takeTlsRequest()) {
                auto wrapped = TlsTransport::wrap(std::move(transport), req->mode,
                                                  cfg_.tlsServerName.empty() ? cfg_.host : cfg_.tlsServerName);
                if (!wrapped) {
                    session.tlsFailed(wrapped.error().message);
                    break;
                }
                tls = wrapped->get();
                transport = std::move(*wrapped);
            }
        }

        // wait
        int timeoutMs = 1000;
        if (auto dl = session.nextDeadline()) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(*dl - Clock::now()).count();
            timeoutMs = static_cast<int>(std::clamp<long long>(ms + 1, 0, 1000));
        }
        pollfd pfds[2];
        pfds[0] = {transport->pollFd(), POLLIN, 0};
        if (!out.empty() || transport->wantsWrite())
            pfds[0].events |= POLLOUT;
        pfds[1] = {wakeFd_, POLLIN, 0};
        ::poll(pfds, 2, timeoutMs);
        if (pfds[1].revents & POLLIN) {
            std::uint64_t v;
            [[maybe_unused]] const auto n = ::read(wakeFd_, &v, sizeof(v));
        }

        // read (bounded per iteration so commands stay responsive)
        for (int i = 0; i < 64 && !dead(); ++i) {
            auto n = transport->read(buf);
            if (!n) {
                if (tls && !tls->handshakeComplete())
                    session.tlsFailed(n.error().message);
                else
                    session.transportClosed(n.error().message);
                break;
            }
            if (tls && tls->handshakeComplete()) {
                TlsTransport* t = tls;
                tls = nullptr;
                (void)session.tlsEstablished(t->peerInfo(), Clock::now());
                if (dead())
                    break;
            }
            if (*n == 0)
                break;
            (void)session.feed(std::span<const std::uint8_t>(buf.data(), *n), Clock::now());
            // Latency: a key or pointer event posted meanwhile goes out before the rest of a large update is
            // read and decoded (docs/performance/latency.md); the socket stays readable, so poll returns at once.
            if (commandsPending_.load(std::memory_order_acquire))
                break;
        }
        publish(session);
        {
            std::lock_guard lock(mu_);
            stats_.bytesOut = bytesOut;
        }
    }
    publish(session);
    {
        std::lock_guard lock(mu_);
        stats_.bytesOut = bytesOut;
        if (state_ != SessionState::Failed)
            state_ = SessionState::Closed;
    }
    if (session.state() != SessionState::Failed)
        events_.stateChanged(SessionState::Closed, nullptr);
}

}  // namespace remotewm::rfb
