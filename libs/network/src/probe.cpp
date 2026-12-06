#include "remotewm/network/probe.h"

#ifdef _WIN32
#include <winsock2.h>
// after winsock2.h
#include <mstcpip.h>
#endif

#include <cerrno>
#include <cstring>

#include "remotewm/base/net.h"
#include "remotewm/base/posix.h"

namespace remotewm::network {
namespace {
using SteadyClock = std::chrono::steady_clock;

ProbeOutcome classify(int err) noexcept {
    switch (err) {
        case 0:
            return ProbeOutcome::Connected;
        case ECONNREFUSED:
            return ProbeOutcome::Refused;
        case ETIMEDOUT:
            return ProbeOutcome::TimedOut;
        default:
            return ProbeOutcome::Unreachable;
    }
}

std::string numeric(const addrinfo* ai) {
    char host[NI_MAXHOST] = {};
    if (::getnameinfo(ai->ai_addr, static_cast<net::SockLen>(ai->ai_addrlen), host, sizeof host, nullptr, 0,
                      NI_NUMERICHOST) != 0)
        return {};
    return host;
}

// Returns errno-style result of a bounded non-blocking connect.
int connectWithTimeout(const addrinfo* ai, std::chrono::milliseconds budget) {
    int fd = posix::socket(ai->ai_family, SOCK_STREAM, ai->ai_protocol, posix::kNonblock);
    if (fd < 0)
        return net::lastError();
#ifdef _WIN32
    // Windows retransmits a SYN that was answered by RST (~2 s before connect fails), so a closed port would look
    // timed out instead of refused. The probe repeats on its own schedule: no SYN retransmissions here.
    TCP_INITIAL_RTO_PARAMETERS rto{TCP_INITIAL_RTO_UNSPECIFIED_RTT, TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS};
    DWORD returned = 0;
    (void)::WSAIoctl(static_cast<SOCKET>(fd), SIO_TCP_INITIAL_RTO, &rto, sizeof rto, nullptr, 0, &returned, nullptr,
                     nullptr);
#endif
    int result = 0;
    if (::connect(fd, ai->ai_addr, static_cast<net::SockLen>(ai->ai_addrlen)) != 0) {
        const int cerr = net::lastError();
        if (cerr != EINPROGRESS && cerr != EWOULDBLOCK) {
            result = cerr;
        } else {
            const auto deadline = SteadyClock::now() + budget;
            for (;;) {
                auto left =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - SteadyClock::now()).count();
                if (left <= 0) {
                    result = ETIMEDOUT;
                    break;
                }
                net::PollFd p = net::pollFd(fd, POLLOUT);
                int n = net::poll(&p, 1, static_cast<int>(left));
                const int perr = n < 0 ? net::lastError() : 0;
                if (n < 0 && perr == EINTR)
                    continue;
                if (n < 0) {
                    result = perr;
                    break;
                }
                if (n == 0) {
                    result = ETIMEDOUT;
                    break;
                }
                int soErr = 0;
                net::SockLen len = sizeof soErr;
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &len) != 0)
                    soErr = net::lastError();
                result = net::fromNativeError(soErr);
                break;
            }
        }
    }
    net::closeSocket(fd);
    return result;
}
}  // namespace

const char* toString(ProbeOutcome o) noexcept {
    switch (o) {
        case ProbeOutcome::Connected:
            return "connected";
        case ProbeOutcome::Refused:
            return "refused";
        case ProbeOutcome::TimedOut:
            return "timed_out";
        case ProbeOutcome::Unreachable:
            return "unreachable";
        case ProbeOutcome::ResolveFailed:
            return "resolve_failed";
    }
    return "unknown";
}

Result<ProbeResult> tcpProbe(const std::string& host, std::uint16_t port, const ProbeOptions& options) {
    if (host.empty() || host.size() > 253 || host.find('\0') != std::string::npos)
        return fail(ErrorCode::InvalidArgument, "invalid probe host");
    if (port == 0)
        return fail(ErrorCode::InvalidArgument, "invalid probe port");
    if (options.timeout.count() <= 0 || options.timeout > std::chrono::minutes(2))
        return fail(ErrorCode::InvalidArgument, "probe timeout out of range");

    const auto start = SteadyClock::now();
    auto elapsed = [&] { return std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - start); };
    ProbeResult out;

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV | (options.numericHostOnly ? AI_NUMERICHOST : 0);
    addrinfo* list = nullptr;
    net::startup();
    const std::string service = std::to_string(port);
    if (int rc = ::getaddrinfo(host.c_str(), service.c_str(), &hints, &list); rc != 0 || !list) {
        out.outcome = ProbeOutcome::ResolveFailed;
        out.elapsed = elapsed();
        return out;
    }
    out.outcome = ProbeOutcome::Unreachable;
    int tried = 0;
    for (auto* ai = list; ai && tried < 4; ai = ai->ai_next, ++tried) {
        auto left = options.timeout - elapsed();
        if (left.count() <= 0) {
            if (tried == 0 || out.outcome == ProbeOutcome::Unreachable)
                out.outcome = ProbeOutcome::TimedOut;
            break;
        }
        int err = connectWithTimeout(ai, left);
        ProbeOutcome o = classify(err);
        out.resolvedAddress = numeric(ai);
        out.sysErrno = err;
        out.outcome = o;
        if (o == ProbeOutcome::Connected)
            break;
    }
    ::freeaddrinfo(list);
    out.elapsed = elapsed();
    return out;
}

}  // namespace remotewm::network
