#include "remotewm/ipc/auth.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>

#include "core_api.pb.h"
#include "worker_control.pb.h"

namespace remotewm::ipc {

Result<std::string> generateToken(std::size_t bytes) {
    if (bytes == 0 || bytes > 4096) return fail(ErrorCode::InvalidArgument, "token size out of range");
    std::string out(bytes, '\0');
    std::size_t done = 0;
    bool useUrandom = false;
    while (done < bytes && !useUrandom) {
        const ssize_t n = ::getrandom(out.data() + done, bytes - done, 0);
        if (n > 0) {
            done += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            useUrandom = true;
        }
    }
    if (done < bytes) {
        const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd < 0) return fail(ErrorCode::IoError, "no entropy source available");
        while (done < bytes) {
            const ssize_t n = ::read(fd, out.data() + done, bytes - done);
            if (n > 0) {
                done += static_cast<std::size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                ::close(fd);
                return fail(ErrorCode::IoError, "short read from /dev/urandom");
            }
        }
        ::close(fd);
    }
    return out;
}

bool constantTimeEqual(std::string_view a, std::string_view b) noexcept {
    if (a.empty() || b.empty()) return false;
    // Fold the length difference in, then compare over the expected length without
    // early exit.
    volatile unsigned char diff = static_cast<unsigned char>(a.size() != b.size());
    for (std::size_t i = 0; i < b.size(); ++i) {
        const unsigned char x = static_cast<unsigned char>(a[i % a.size()]);
        const unsigned char y = static_cast<unsigned char>(b[i]);
        diff = static_cast<unsigned char>(diff | (x ^ y));
    }
    return diff == 0;
}

Result<std::uint32_t> negotiateVersion(std::uint32_t peerMin, std::uint32_t peerMax, std::uint32_t ourMin,
                                       std::uint32_t ourMax) {
    if (peerMax == 0) return fail(ErrorCode::Unsupported, "peer did not state a schema version");
    if (peerMin == 0) peerMin = peerMax;
    if (peerMin > peerMax || ourMin > ourMax) return fail(ErrorCode::InvalidArgument, "invalid version range");
    const std::uint32_t lo = std::max(peerMin, ourMin);
    const std::uint32_t hi = std::min(peerMax, ourMax);
    if (lo > hi) return fail(ErrorCode::Unsupported, "no common ipc schema version");
    return hi;
}

Result<std::uint32_t> verifyWorkerHello(const v1::WorkerHello& hello, std::string_view expectedToken,
                                        const SessionId& expectedSession) {
    // Evaluate both checks before branching so a wrong session id does not short-circuit
    // the token comparison.
    const bool tokenOk = constantTimeEqual(hello.token(), expectedToken);
    const bool sessionOk = hello.session_id() == expectedSession.value.toBytes();
    if (!tokenOk || !sessionOk) return fail(ErrorCode::Unauthenticated, "worker handshake rejected");
    return negotiateVersion(hello.min_schema_version(), hello.schema_version());
}

Result<std::uint32_t> verifyClientHello(const v1::Hello& hello, std::string_view expectedToken) {
    if (!expectedToken.empty() && !constantTimeEqual(hello.token(), expectedToken))
        return fail(ErrorCode::Unauthenticated, "client handshake rejected");
    return negotiateVersion(hello.min_schema_version(), hello.schema_version());
}

}  // namespace remotewm::ipc
