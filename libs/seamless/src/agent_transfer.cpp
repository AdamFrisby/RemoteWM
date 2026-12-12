#include "agent_transfer.h"

#ifndef _WIN32
#include <sys/un.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>

#include "remotewm/base/net.h"
#include "remotewm/base/posix.h"

namespace remotewm::seamless::detail {

namespace {

std::uint64_t nowMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// The receivers' wake hook can outlive the link (applications keep Receiver pointers): the wake descriptor
// (posix::WakeFd: eventfd on Linux, a pipe elsewhere) lives in a shared holder that is closed by the last owner.
struct WakeHolder {
    posix::WakeFd w;
    WakeHolder() { (void)posix::openWake(w); }
    ~WakeHolder() { posix::closeWake(w); }
    WakeHolder(const WakeHolder&) = delete;
    WakeHolder& operator=(const WakeHolder&) = delete;
    void poke() const { posix::signalWake(w); }
};

std::string frame(const transfer::Message& m) {
    return encodeTransferMessage(transfer::encode(m));
}

constexpr std::size_t kHighWater = 256 * 1024;  // bytes queued for the socket before we stop producing
constexpr std::uint64_t kIdleCloseMs = 3000;    // an idle transfer connection is closed after this

}  // namespace

TransferLink::TransferLink(AgentEndpoint endpoint, AgentClientOptions options,
                           std::function<void(AgentClientEvent)> emit, bool inBand)
    : endpoint_(std::move(endpoint)), options_(std::move(options)), emit_(std::move(emit)) {
    if (inBand) {
        connected_ = true;
        return;
    }
    auto holder = std::make_shared<WakeHolder>();
    wakeFd_ = holder->w.readFd;
    wake_ = [holder] { holder->poke(); };
    thread_ = std::thread([this] { run(); });
}

TransferLink::~TransferLink() {
    stop();
}

void TransferLink::stop() {
    {
        std::lock_guard lock(mutex_);
        if (stopping_ && !thread_.joinable())
            return;
        stopping_ = true;
    }
    cv_.notify_all();
    wake();
    if (thread_.joinable())
        thread_.join();
}

void TransferLink::wake() {
    if (wake_)
        wake_();
}

bool TransferLink::connected() const {
    std::lock_guard lock(mutex_);
    return connected_;
}

bool TransferLink::hasWorkLocked() const {
    return !out_.empty() || !in_.empty() || !control_.empty();
}

Result<transfer::TransferId> TransferLink::offer(transfer::Manifest manifest,
                                                 std::shared_ptr<transfer::FileSource> source, bool speculative) {
    const transfer::TransferId id = transfer::TransferId::random();
    {
        std::lock_guard lock(mutex_);
        if (stopping_)
            return fail(ErrorCode::Unavailable, "agent client stopped");
        transfer::SenderOptions so;
        so.limits = options_.transferLimits;
        Outgoing o;
        o.sender = std::make_unique<transfer::Sender>(id, manifest, std::move(source), so);
        o.speculative = speculative;
        out_.emplace(id, std::move(o));
        pending_.push_back(
            AgentClientEvent{TransferStarted{id, TransferDirection::ToAgent, std::move(manifest), nullptr}});
    }
    cv_.notify_all();
    wake();
    flushEvents();
    return id;
}

Status TransferLink::pull(const transfer::TransferId& id, std::shared_ptr<transfer::StagingRoot> root,
                          transfer::ReceiverOptions options) {
    {
        std::lock_guard lock(mutex_);
        if (stopping_)
            return fail(ErrorCode::Unavailable, "agent client stopped");
        if (in_.contains(id) || out_.contains(id))
            return fail(ErrorCode::AlreadyExists, "transfer already in progress");
        options.wake = wake_;
        Incoming in;
        in.root = std::move(root);
        in.options = std::move(options);
        in_.emplace(id, std::move(in));
    }
    cv_.notify_all();
    wake();
    return {};
}

Status TransferLink::cancel(const transfer::TransferId& id, const std::string& why) {
    {
        std::lock_guard lock(mutex_);
        if (auto it = out_.find(id); it != out_.end()) {
            control_ += frame(it->second.sender->cancel(why));
            pending_.push_back(AgentClientEvent{TransferFinished{id, TransferDirection::ToAgent, false, why, {}}});
            out_.erase(it);
        } else if (auto jt = in_.find(id); jt != in_.end()) {
            if (jt->second.receiver)
                control_ += frame(jt->second.receiver->cancel(why));  // deletes the local staging
            else
                control_ += frame(transfer::Cancel{id, why});
            pending_.push_back(AgentClientEvent{TransferFinished{id, TransferDirection::FromAgent, false, why, {}}});
            in_.erase(jt);
        } else {
            return fail(ErrorCode::NotFound, "unknown transfer");
        }
    }
    cv_.notify_all();
    wake();
    flushEvents();
    return {};
}

std::shared_ptr<transfer::Receiver> TransferLink::receiver(const transfer::TransferId& id) const {
    std::lock_guard lock(mutex_);
    auto it = in_.find(id);
    return it == in_.end() ? nullptr : it->second.receiver;
}

void TransferLink::flushEvents() {
    std::vector<AgentClientEvent> evs;
    {
        std::lock_guard lock(mutex_);
        evs.swap(pending_);
    }
    for (auto& e : evs)
        emit_(std::move(e));
}

int TransferLink::connectOnce(Error& why) {
    const bool tcp = endpoint_.kind == AgentEndpoint::Kind::Tcp;
    const int fd = posix::socket(tcp ? AF_INET : AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        why = {ErrorCode::IoError, "socket failed"};
        return -1;
    }
    int rc;
    if (tcp) {
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(endpoint_.port);
        if (::inet_pton(AF_INET, endpoint_.host.c_str(), &sa.sin_addr) != 1 ||
            (ntohl(sa.sin_addr.s_addr) >> 24) != 127) {
            net::closeSocket(fd);
            why = {ErrorCode::InvalidArgument, "transfer endpoint must be loopback"};
            return -1;
        }
#ifdef _WIN32
        const DWORD tv = options_.connectTimeoutMs;  // milliseconds
#else
        timeval tv{static_cast<time_t>(options_.connectTimeoutMs / 1000),
                   static_cast<suseconds_t>((options_.connectTimeoutMs % 1000) * 1000)};
#endif
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof tv);
        rc = ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
    } else {
#ifdef _WIN32
        rc = -1;  // unix socket endpoints are refused on Windows (AgentClient::start)
#else
        sockaddr_un sa{};
        sa.sun_family = AF_UNIX;
        std::memcpy(sa.sun_path, endpoint_.path.c_str(), std::min(endpoint_.path.size(), sizeof sa.sun_path - 1));
        rc = ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
#endif
    }
    if (rc != 0) {
        why = {ErrorCode::Unavailable, std::string("transfer connection failed: ") + net::errorText(net::lastError())};
        net::closeSocket(fd);
        return -1;
    }
    net::setNonBlocking(fd, true);
    return fd;
}

void TransferLink::run() {
    std::uint32_t backoff = options_.backoffInitialMs;
    for (;;) {
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [&] { return stopping_ || hasWorkLocked(); });
            if (stopping_)
                return;
        }
        Error why;
        const int fd = connectOnce(why);
        bool acked = false;
        if (fd >= 0) {
            acked = session(fd);
            net::closeSocket(fd);
        }
        {
            std::lock_guard lock(mutex_);
            connected_ = false;
            for (auto& [id, o] : out_) {
                o.sender->reset();
                o.announced = false;
            }
            for (auto& [id, i] : in_) {
                if (i.receiver)
                    i.receiver->setConnected(false);  // blocked lazy reads fail now (EIO), never wrong bytes
                i.pullSent = false;
            }
        }
        flushEvents();
        if (acked)
            backoff = options_.backoffInitialMs;
        std::unique_lock lock(mutex_);
        if (cv_.wait_for(lock, std::chrono::milliseconds(backoff), [&] { return stopping_; }))
            return;
        backoff = std::min(backoff * 2, options_.backoffMaxMs);
    }
}

void TransferLink::produceLocked(std::string& outbuf, std::size_t outOff) {
    outbuf += control_;
    control_.clear();
    for (auto& [id, o] : out_)
        if (!o.announced && !o.sender->finished()) {
            outbuf += frame(o.sender->offer(o.speculative));
            o.announced = true;
        }
    for (auto& [id, i] : in_) {
        if (!i.receiver && !i.pullSent) {
            outbuf += frame(transfer::Pull{id});
            i.pullSent = true;
        }
        if (i.receiver)
            for (auto& m : i.receiver->poll())
                outbuf += frame(m);
    }
    // Senders round robin, demand reads first inside each sender, until the high-water mark.
    for (bool any = true; any && outbuf.size() - outOff < kHighWater;) {
        any = false;
        for (auto& [id, o] : out_)
            if (auto m = o.sender->next()) {
                outbuf += frame(*m);
                any = true;
            }
    }
}

bool TransferLink::pump(std::string& output) {
    bool active = false;
    {
        std::lock_guard lock(mutex_);
        if (stopping_ || !hasWorkLocked())
            return false;
        if (output.empty())
            produceLocked(output, 0);
        emitProgressLocked(false);
        reapLocked();
        active = hasWorkLocked();
    }
    flushEvents();
    return active;
}

bool TransferLink::receive(std::string_view payload) {
    auto m = transfer::decode(std::span(reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()),
                              options_.transferLimits);
    if (!m)
        return false;
    std::lock_guard lock(mutex_);
    if (!stopping_)
        dispatchLocked(*m);
    return true;
}

bool TransferLink::session(int fd) {
    std::string outbuf;
    {
        Request hello;
        hello.kind = Request::Kind::Hello;
        hello.req = 1;
        hello.hello.version = kProtocolVersionMax;
        hello.hello.client = options_.client;
        hello.hello.transfer = hello.hello.transferOnly = true;
        outbuf = encode(hello);  // first line, without waiting for the agent's hello (protocol.h v4)
    }
    std::size_t outOff = 0;
    StreamFramer framer(options_.limits.maxMessageBytes, transfer::maxMessageBytes(options_.transferLimits) + 16);
    bool acked = false, halfClosed = false;
    std::uint64_t idleSince = 0;
    const std::uint64_t ackDeadline = nowMs() + options_.helloTimeoutMs;
    for (;;) {
        {
            std::lock_guard lock(mutex_);
            if (stopping_)
                return acked;
            // Idle: keep the connection a little (the next transfer reuses it), then close it GRACEFULLY - write side
            // first, and only after the agent has read everything (a Cancel must not be lost to a reset).
            if (acked && !hasWorkLocked() && outOff >= outbuf.size()) {
                if (idleSince == 0)
                    idleSince = nowMs();
                if (!halfClosed && nowMs() >= idleSince + kIdleCloseMs) {
#ifdef _WIN32
                    ::shutdown(static_cast<SOCKET>(fd), SD_SEND);
#else
                    ::shutdown(fd, SHUT_WR);
#endif
                    halfClosed = true;
                }
                if (halfClosed && nowMs() >= idleSince + kIdleCloseMs + 2000)
                    return acked;
            } else {
                if (halfClosed)
                    return acked;  // new work while closing: start over on a fresh connection
                idleSince = 0;
            }
            if (acked && outbuf.size() - outOff < kHighWater)
                produceLocked(outbuf, outOff);
            emitProgressLocked(false);
            reapLocked();
        }
        flushEvents();
        if (!acked && nowMs() > ackDeadline)
            return false;
        net::PollFd p[2] = {net::pollFd(fd, static_cast<short>(POLLIN | (outOff < outbuf.size() ? POLLOUT : 0))),
                            net::pollFd(wakeFd_, POLLIN)};
        if (net::poll(p, 2, 100) < 0 && net::lastError() != EINTR)
            return acked;
        if (p[1].revents)
            posix::drainWake({wakeFd_, -1});
        if (p[0].revents & POLLOUT) {
            const long n = net::sendSome(fd, outbuf.data() + outOff, outbuf.size() - outOff);
            const int sendErr = n < 0 ? net::lastError() : 0;
            if (n < 0 && !net::wouldBlock(sendErr) && sendErr != EINTR)
                return acked;
            if (n > 0)
                outOff += static_cast<std::size_t>(n);
            if (outOff >= outbuf.size()) {
                outbuf.clear();
                outOff = 0;
            } else if (outOff > (1u << 20)) {
                outbuf.erase(0, outOff);
                outOff = 0;
            }
        }
        if (!(p[0].revents & (POLLIN | POLLHUP | POLLERR)))
            continue;
        char buf[65536];
        const long n = net::recvSome(fd, buf, sizeof buf);
        const int recvErr = n < 0 ? net::lastError() : 0;
        if (n < 0 && (net::wouldBlock(recvErr) || recvErr == EINTR))
            continue;
        if (n <= 0)
            return acked;
        if (!framer.feed(std::string_view(buf, static_cast<std::size_t>(n))))
            return acked;
        while (auto item = framer.next()) {
            if (auto* bin = std::get_if<BinaryMessage>(&*item)) {
                if (bin->type != static_cast<std::uint8_t>(BinaryType::Transfer))
                    continue;
                auto m = transfer::decode(
                    std::span(reinterpret_cast<const std::uint8_t*>(bin->payload.data()), bin->payload.size()),
                    options_.transferLimits);
                if (!m)
                    return acked;  // hostile or broken peer: drop the connection (transfers resume on a new one)
                std::lock_guard lock(mutex_);
                dispatchLocked(*m);
                continue;
            }
            auto msg = parseAgentMessage(std::get<std::string>(*item), options_.limits);
            if (!msg)
                continue;  // snapshots etc. that do not concern this connection
            if (auto* h = std::get_if<Hello>(&*msg); h && !h->error.empty())
                return acked;
            if (auto* ack = std::get_if<HelloAck>(&*msg)) {
                if (ack->version < 4 || !ack->transfer)
                    return acked;  // agent cannot carry transfers
                acked = true;
                framer.enableBinary();
                std::lock_guard lock(mutex_);
                connected_ = true;
                for (auto& [id, i] : in_)
                    if (i.receiver)
                        i.receiver->setConnected(true);
            }
        }
    }
}

void TransferLink::dispatchLocked(const transfer::Message& m) {
    const transfer::TransferId& id = transfer::transferIdOf(m);
    if (auto it = out_.find(id); it != out_.end()) {
        if (auto s = it->second.sender->handle(m); !s)
            control_ += frame(it->second.sender->cancelMessage());
        return;
    }
    if (auto it = in_.find(id); it != in_.end()) {
        Incoming& in = it->second;
        if (auto* offer = std::get_if<transfer::Offer>(&m); offer && !in.receiver) {
            auto r = transfer::Receiver::create(*offer, in.root, in.options);
            if (!r) {
                const char* why = r.error().code == ErrorCode::ResourceExhausted ? transfer::reason::kLimit
                                  : r.error().code == ErrorCode::ProtocolError   ? transfer::reason::kProtocol
                                                                                 : transfer::reason::kIo;
                control_ += frame(transfer::Cancel{id, why});
                pending_.push_back(
                    AgentClientEvent{TransferFinished{id, TransferDirection::FromAgent, false, why, {}}});
                in_.erase(it);
                return;
            }
            in.receiver = *r;
            pending_.push_back(
                AgentClientEvent{TransferStarted{id, TransferDirection::FromAgent, offer->manifest, in.receiver}});
            return;
        }
        if (in.receiver)
            (void)in.receiver->handle(m);  // failures surface as the receiver's state (reapLocked)
        else if (auto* c = std::get_if<transfer::Cancel>(&m)) {
            pending_.push_back(
                AgentClientEvent{TransferFinished{id, TransferDirection::FromAgent, false, c->reason, {}}});
            in_.erase(it);
        }
        return;
    }
    if (!std::holds_alternative<transfer::Cancel>(m))
        control_ += frame(transfer::Cancel{id, transfer::reason::kUnknownTransfer});
}

void TransferLink::emitProgressLocked(bool force) {
    const std::uint64_t now = nowMs();
    if (!force && now < lastProgressMs_ + 100)
        return;
    lastProgressMs_ = now;
    for (auto& [id, o] : out_) {
        transfer::Progress p;
        const auto& m = o.sender->manifest();
        p.bytesTotal = m.totalBytes();
        p.filesTotal = static_cast<std::uint32_t>(m.fileCount());
        const auto st = o.sender->stats();
        p.bytesReceived = std::min(st.bytesServed, p.bytesTotal);
        p.filesComplete = std::min(st.digests, p.filesTotal);
        p.demandReads = st.demandReads;
        if (!(p == o.last)) {
            o.last = p;
            pending_.push_back(AgentClientEvent{TransferProgressed{id, TransferDirection::ToAgent, p}});
        }
    }
    for (auto& [id, i] : in_) {
        if (!i.receiver)
            continue;
        const transfer::Progress p = i.receiver->progress();
        if (!(p == i.last)) {
            i.last = p;
            pending_.push_back(AgentClientEvent{TransferProgressed{id, TransferDirection::FromAgent, p}});
        }
    }
}

void TransferLink::reapLocked() {
    for (auto it = out_.begin(); it != out_.end();) {
        transfer::Sender& s = *it->second.sender;
        if (!s.finished()) {
            ++it;
            continue;
        }
        emitProgressLocked(true);
        const bool ok = s.state() == transfer::Sender::State::Complete;
        pending_.push_back(AgentClientEvent{
            TransferFinished{it->first, TransferDirection::ToAgent, ok, ok ? std::string() : s.error(), {}}});
        it = out_.erase(it);
    }
    for (auto it = in_.begin(); it != in_.end();) {
        auto& r = it->second.receiver;
        if (!r || r->state() == transfer::Receiver::State::Receiving) {
            ++it;
            continue;
        }
        const bool ok = r->state() == transfer::Receiver::State::Complete;
        if (!ok)
            r->discard();  // no lazy mount on the controller side: the staged remains go now
        pending_.push_back(
            AgentClientEvent{TransferProgressed{it->first, TransferDirection::FromAgent, r->progress()}});
        pending_.push_back(
            AgentClientEvent{TransferFinished{it->first, TransferDirection::FromAgent, ok,
                                              ok ? std::string() : r->error(), ok ? r->filesPath() : std::string()}});
        it = in_.erase(it);
    }
}

}  // namespace remotewm::seamless::detail
