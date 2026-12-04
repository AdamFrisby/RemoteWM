#include "rws/seamless/agent_client.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>

namespace rws::seamless {

namespace {
std::uint64_t nowMs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch()).count());
}
bool loopbackV4(const std::string& host, in_addr& out) {
    if (inet_pton(AF_INET, host.c_str(), &out) != 1) return false;
    return (ntohl(out.s_addr) >> 24) == 127;
}
}  // namespace

const char* toString(AgentConnectionState s) noexcept {
    switch (s) {
        case AgentConnectionState::Stopped: return "stopped";
        case AgentConnectionState::Connecting: return "connecting";
        case AgentConnectionState::AwaitingHello: return "awaiting_hello";
        case AgentConnectionState::Connected: return "connected";
        case AgentConnectionState::Backoff: return "backoff";
    }
    return "?";
}

AgentEndpoint AgentEndpoint::tcp(std::uint16_t port, std::string host) {
    AgentEndpoint e;
    e.kind = Kind::Tcp;
    e.port = port;
    e.host = std::move(host);
    return e;
}
AgentEndpoint AgentEndpoint::unixSocket(std::string path) {
    AgentEndpoint e;
    e.kind = Kind::Unix;
    e.path = std::move(path);
    return e;
}

AgentClient::AgentClient(AgentEndpoint endpoint, SessionId session, EndpointId endpointId, AgentClientOptions options)
    : endpoint_(std::move(endpoint)), session_(session), endpointId_(endpointId), options_(options),
      caps_(SeamlessCapabilities::unsupported("Seamless agent not connected.")),
      tracker_(session, endpointId, options.tracker) {}

AgentClient::~AgentClient() { stop(); }

void AgentClient::setCallback(std::function<void(const AgentClientEvent&)> callback) { callback_ = std::move(callback); }

Status AgentClient::start() {
    std::lock_guard lock(mutex_);
    if (started_) return fail(ErrorCode::AlreadyExists, "agent client already started");
    if (endpoint_.kind == AgentEndpoint::Kind::Tcp) {
        in_addr a{};
        if (endpoint_.port == 0 || !loopbackV4(endpoint_.host, a))
            return fail(ErrorCode::InvalidArgument,
                        "seamless agent TCP endpoint must be a loopback address (the agent is unauthenticated)");
    } else if (endpoint_.path.empty() || endpoint_.path.size() >= sizeof(sockaddr_un{}.sun_path)) {
        return fail(ErrorCode::InvalidArgument, "invalid unix socket path");
    }
    wakeFd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeFd_ < 0) return fail(ErrorCode::IoError, "eventfd failed");
    stopping_ = false;
    started_ = true;
    thread_ = std::thread([this] { run(); });
    return {};
}

void AgentClient::stop() {
    {
        std::lock_guard lock(mutex_);
        if (!started_) return;
        stopping_ = true;
    }
    wake();
    if (thread_.joinable()) thread_.join();
    std::lock_guard lock(mutex_);
    ::close(wakeFd_);
    wakeFd_ = -1;
    started_ = false;
}

void AgentClient::wake() {
    const std::uint64_t one = 1;
    if (wakeFd_ >= 0) (void)!::write(wakeFd_, &one, sizeof one);
}

void AgentClient::emit(AgentClientEvent ev) {
    if (callback_) callback_(ev);
    {
        std::lock_guard lock(mutex_);
        if (events_.size() >= options_.maxQueuedEvents) {
            events_.pop_front();
            ++dropped_;
        }
        events_.push_back(std::move(ev));
    }
    cv_.notify_all();
}

void AgentClient::emitWindowEvents(std::vector<WindowEvent> evs) {
    for (auto& e : evs) emit(AgentClientEvent{std::move(e)});
}

void AgentClient::setState(AgentConnectionState s, Error e) {
    {
        std::lock_guard lock(mutex_);
        if (state_ == s) return;
        state_ = s;
    }
    emit(AgentClientEvent{ConnectionChanged{s, std::move(e)}});
}

void AgentClient::dropWindows() {
    std::vector<WindowEvent> evs;
    bool capsChanged = false;
    {
        std::lock_guard lock(mutex_);
        evs = tracker_.reset();
        outbox_.clear();
        capsChanged = caps_.mode != SeamlessMode::Unsupported;
        caps_ = SeamlessCapabilities::unsupported("Seamless agent not connected.");
    }
    emitWindowEvents(std::move(evs));
    if (capsChanged) emit(AgentClientEvent{CapabilitiesChanged{capabilities(), 0, 0}});
}

std::vector<AgentClientEvent> AgentClient::drainEvents() {
    std::lock_guard lock(mutex_);
    std::vector<AgentClientEvent> out(std::make_move_iterator(events_.begin()), std::make_move_iterator(events_.end()));
    events_.clear();
    return out;
}

bool AgentClient::waitForEvents(std::uint32_t timeoutMs) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return !events_.empty(); });
}

std::uint64_t AgentClient::droppedEvents() const { std::lock_guard lock(mutex_); return dropped_; }
AgentConnectionState AgentClient::state() const { std::lock_guard lock(mutex_); return state_; }
SeamlessCapabilities AgentClient::capabilities() const { std::lock_guard lock(mutex_); return caps_; }

std::vector<TrackedWindow> AgentClient::windows() const {
    std::lock_guard lock(mutex_);
    std::vector<TrackedWindow> out;
    for (const auto& [_, t] : tracker_.windows()) out.push_back(t);
    return out;
}

Result<std::uint64_t> AgentClient::enqueue(Request::Kind kind, SeamlessAction action, RemoteWindowId id, const Rect& rect) {
    std::uint64_t req = 0;
    {
        std::lock_guard lock(mutex_);
        if (state_ != AgentConnectionState::Connected) return fail(ErrorCode::Unavailable, "seamless agent not connected");
        if (auto st = caps_.require(action); !st) return std::unexpected(st.error());
        if (id == 0 || (kind == Request::Kind::MoveResize && rect.empty()))
            return fail(ErrorCode::InvalidArgument, "invalid seamless request");
        if (outbox_.size() >= options_.maxPendingRequests) return fail(ErrorCode::ResourceExhausted, "too many pending requests");
        Request r;
        r.kind = kind;
        r.req = req = nextReq_++;
        r.window = id;
        r.rect = rect;
        outbox_.push_back(encode(r));
    }
    wake();
    return req;
}

Result<std::uint64_t> AgentClient::focus(RemoteWindowId id) { return enqueue(Request::Kind::Focus, SeamlessAction::Focus, id, {}); }
Result<std::uint64_t> AgentClient::raise(RemoteWindowId id) { return enqueue(Request::Kind::Raise, SeamlessAction::Raise, id, {}); }
Result<std::uint64_t> AgentClient::close(RemoteWindowId id) { return enqueue(Request::Kind::Close, SeamlessAction::Close, id, {}); }
Result<std::uint64_t> AgentClient::minimise(RemoteWindowId id) { return enqueue(Request::Kind::Minimise, SeamlessAction::Minimise, id, {}); }
Result<std::uint64_t> AgentClient::moveResize(RemoteWindowId id, const Rect& r) {
    return enqueue(Request::Kind::MoveResize, SeamlessAction::MoveResize, id, r);
}
Result<std::uint64_t> AgentClient::send(const Request& r) {
    switch (r.kind) {
        case Request::Kind::Focus: return focus(r.window);
        case Request::Kind::Raise: return raise(r.window);
        case Request::Kind::Close: return close(r.window);
        case Request::Kind::Minimise: return minimise(r.window);
        case Request::Kind::MoveResize: return moveResize(r.window, r.rect);
        case Request::Kind::Snapshot: break;
    }
    return fail(ErrorCode::InvalidArgument, "not a window request");
}

bool AgentClient::sleepInterruptible(std::uint32_t ms) {  // false when stopping
    pollfd p{wakeFd_, POLLIN, 0};
    const std::uint64_t until = nowMs() + ms;
    for (;;) {
        { std::lock_guard lock(mutex_); if (stopping_) return false; }
        const std::uint64_t now = nowMs();
        if (now >= until) return true;
        if (poll(&p, 1, static_cast<int>(until - now)) > 0) {
            std::uint64_t v;
            (void)!::read(wakeFd_, &v, sizeof v);
        }
    }
}

int AgentClient::connectOnce(Error& why) {
    const bool tcp = endpoint_.kind == AgentEndpoint::Kind::Tcp;
    const int fd = ::socket(tcp ? AF_INET : AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) { why = {ErrorCode::IoError, "socket failed"}; return -1; }
    int rc;
    if (tcp) {
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(endpoint_.port);
        loopbackV4(endpoint_.host, sa.sin_addr);
        rc = ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
    } else {
        sockaddr_un sa{};
        sa.sun_family = AF_UNIX;
        std::memcpy(sa.sun_path, endpoint_.path.c_str(), endpoint_.path.size());
        rc = ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
    }
    if (rc != 0 && errno != EINPROGRESS && errno != EAGAIN) {
        why = {ErrorCode::Unavailable, std::string("connect failed: ") + std::strerror(errno)};
        ::close(fd);
        return -1;
    }
    if (rc != 0) {
        pollfd p[2] = {{fd, POLLOUT, 0}, {wakeFd_, POLLIN, 0}};
        const std::uint64_t until = nowMs() + options_.connectTimeoutMs;
        for (;;) {
            { std::lock_guard lock(mutex_); if (stopping_) { ::close(fd); why = {ErrorCode::Cancelled, "stopped"}; return -1; } }
            const std::uint64_t now = nowMs();
            if (now >= until) { ::close(fd); why = {ErrorCode::Timeout, "connect timed out"}; return -1; }
            if (poll(p, 2, static_cast<int>(until - now)) < 0 && errno != EINTR) break;
            if (p[1].revents) { std::uint64_t v; (void)!::read(wakeFd_, &v, sizeof v); }
            if (p[0].revents) break;
        }
        int err = 0;
        socklen_t len = sizeof err;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
            why = {ErrorCode::Unavailable, std::string("connect failed: ") + std::strerror(err ? err : errno)};
            ::close(fd);
            return -1;
        }
    }
    return fd;
}

// Runs one connection. Returns true when a valid hello was received (resets backoff).
bool AgentClient::session(int fd, Error& why) {
    LineFramer framer(options_.limits.maxMessageBytes);
    bool gotHello = false;
    const std::uint64_t helloDeadline = nowMs() + options_.helloTimeoutMs;
    std::string writing;
    std::size_t written = 0;
    for (;;) {
        {
            std::lock_guard lock(mutex_);
            if (stopping_) { why = {ErrorCode::Cancelled, "stopped"}; return gotHello; }
            if (writing.empty() && !outbox_.empty()) { writing = std::move(outbox_.front()); outbox_.pop_front(); written = 0; }
        }
        pollfd p[2] = {{fd, static_cast<short>(POLLIN | (writing.empty() ? 0 : POLLOUT)), 0}, {wakeFd_, POLLIN, 0}};
        int timeout = -1;
        if (!gotHello) {
            const std::uint64_t now = nowMs();
            if (now >= helloDeadline) { why = {ErrorCode::Timeout, "agent did not send hello"}; return false; }
            timeout = static_cast<int>(helloDeadline - now);
        }
        if (poll(p, 2, timeout) < 0 && errno != EINTR) { why = {ErrorCode::IoError, "poll failed"}; return gotHello; }
        if (p[1].revents) { std::uint64_t v; (void)!::read(wakeFd_, &v, sizeof v); }
        if (!writing.empty() && (p[0].revents & POLLOUT)) {
            const ssize_t n = ::send(fd, writing.data() + written, writing.size() - written, MSG_NOSIGNAL);
            if (n < 0 && errno != EAGAIN && errno != EINTR) { why = {ErrorCode::Unavailable, "agent connection lost"}; return gotHello; }
            if (n > 0) written += static_cast<std::size_t>(n);
            if (written >= writing.size()) writing.clear();
        }
        if (!(p[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        char buf[16384];
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) { why = {ErrorCode::Unavailable, "agent connection closed"}; return gotHello; }
        if (auto st = framer.feed(std::string_view(buf, static_cast<std::size_t>(n))); !st) { why = st.error(); return gotHello; }
        while (auto line = framer.next()) {
            auto msg = parseAgentMessage(*line, options_.limits);
            if (!msg) {
                // Unknown message types after hello are skipped (forward compatibility); anything else is fatal.
                if (gotHello && msg.error().code == ErrorCode::Unsupported) continue;
                why = msg.error();
                return gotHello;
            }
            if (auto* h = std::get_if<Hello>(&*msg)) {
                if (gotHello) { why = {ErrorCode::ProtocolError, "duplicate hello"}; return true; }
                gotHello = true;
                SeamlessCapabilities caps = SeamlessCapabilities::fromAgent(h->mode, h->caps, h->agent);
                { std::lock_guard lock(mutex_); caps_ = caps; }
                setState(AgentConnectionState::Connected);
                emit(AgentClientEvent{CapabilitiesChanged{std::move(caps), h->desktopWidth, h->desktopHeight}});
                continue;
            }
            if (!gotHello) { why = {ErrorCode::ProtocolError, "agent message before hello"}; return false; }
            std::vector<WindowEvent> evs;
            if (auto* s = std::get_if<DesktopSnapshot>(&*msg)) { std::lock_guard lock(mutex_); evs = tracker_.applySnapshot(*s); }
            else if (auto* a = std::get_if<WindowAdded>(&*msg)) { std::lock_guard lock(mutex_); evs = tracker_.upsert(a->window); }
            else if (auto* c = std::get_if<WindowChanged>(&*msg)) { std::lock_guard lock(mutex_); evs = tracker_.upsert(c->window); }
            else if (auto* r = std::get_if<WindowRemoved>(&*msg)) { std::lock_guard lock(mutex_); evs = tracker_.remove(r->id); }
            else if (auto* res = std::get_if<RequestResult>(&*msg)) { emit(AgentClientEvent{RequestCompleted{*res}}); continue; }
            emitWindowEvents(std::move(evs));
        }
        if (framer.failed()) { why = {ErrorCode::ResourceExhausted, "agent line exceeds maximum message size"}; return gotHello; }
    }
}

void AgentClient::run() {
    std::uint32_t backoff = options_.backoffInitialMs;
    for (;;) {
        { std::lock_guard lock(mutex_); if (stopping_) break; }
        setState(AgentConnectionState::Connecting);
        Error why;
        const int fd = connectOnce(why);
        bool hadHello = false;
        if (fd >= 0) {
            setState(AgentConnectionState::AwaitingHello);
            hadHello = session(fd, why);
            ::close(fd);
            dropWindows();
        }
        { std::lock_guard lock(mutex_); if (stopping_) break; }
        if (!options_.reconnect) { setState(AgentConnectionState::Stopped, why); return; }
        if (hadHello) backoff = options_.backoffInitialMs;
        setState(AgentConnectionState::Backoff, why);
        if (!sleepInterruptible(backoff)) break;
        backoff = std::min<std::uint32_t>(options_.backoffMaxMs, std::max<std::uint32_t>(1, backoff) * 2);
    }
    dropWindows();
    setState(AgentConnectionState::Stopped);
}

}  // namespace rws::seamless
