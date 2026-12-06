// One-shot credential delivery (design §15.3, §24.2; AUTH-004/005/006).
// The secret crosses the process boundary exactly once over an anonymous
// AF_UNIX socketpair whose worker end is handed over as an inherited handle
// (or SCM_RIGHTS). Never argv, environment or files.
//
// Wire: "RWM1" | u32 length (LE) | bytes, then EOF.
#pragma once
#include <chrono>
#include <cstddef>

#include "remotewm/base/result.h"
#include "remotewm/vault/secure_buffer.h"

namespace remotewm::vault {

class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd() { reset(); }
    UniqueFd(UniqueFd&& o) noexcept : fd_(o.release()) {}
    UniqueFd& operator=(UniqueFd&& o) noexcept {
        if (this != &o) reset(o.release());
        return *this;
    }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    int get() const noexcept { return fd_; }
    bool valid() const noexcept { return fd_ >= 0; }
    int release() noexcept { int f = fd_; fd_ = -1; return f; }
    void reset(int fd = -1) noexcept;

private:
    int fd_ = -1;
};

inline constexpr std::size_t kMaxOneShotSecretBytes = 256 * 1024;

struct OneShotChannel {
    UniqueFd brokerEnd;  // stays in remotewm-core
    UniqueFd workerEnd;  // inherited by / sent to exactly one worker
};
// Both ends are close-on-exec; call allowInherit(workerEnd) just before spawning
// the one worker that should receive it.
Result<OneShotChannel> createOneShotChannel();
Status allowInherit(const UniqueFd& fd);

// Broker side. Verifies the peer runs as the same uid (SO_PEERCRED), writes the
// secret once, half-closes and closes. Consumes the fd: a second delivery is impossible.
Status deliverSecret(UniqueFd brokerEnd, const SecureBuffer& secret,
                     std::chrono::milliseconds timeout = std::chrono::seconds(10));

// Worker side. Reads exactly one framed secret straight into secure memory,
// requires EOF after it, closes. Consumes the fd.
Result<SecureBuffer> receiveSecret(UniqueFd workerEnd, std::size_t maxBytes = kMaxOneShotSecretBytes,
                                   std::chrono::milliseconds timeout = std::chrono::seconds(10));

// Largest secret the SCM_RIGHTS credential path carries. Small enough to always fit the socket
// buffer of a fresh socketpair, so the broker's single write never blocks its event loop.
inline constexpr std::size_t kMaxCredentialOneShotBytes = 64 * 1024;

// Worker side of the fd-passed credential path (security review 2026-12-05 finding 3, AUTH-006/007):
// `fd` is the descriptor that arrived with ProvideCredential{credential_fd_passed}. ALWAYS consumes
// (closes) fd. Checks that it is an AF_UNIX stream socket whose peer runs as this user, then reads
// exactly one framed secret straight into secure memory (receiveSecret). No intermediate copies.
Result<SecureBuffer> receiveCredentialOneShot(int fd,
                                              std::chrono::milliseconds timeout = std::chrono::seconds(5));

}  // namespace remotewm::vault
