#pragma once
// Per-launch tokens and schema version negotiation (design 24.1, 24.2).
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"

namespace remotewm::v1 {
class WorkerHello;
class Hello;
}  // namespace remotewm::v1

namespace remotewm::ipc {

inline constexpr std::uint32_t kSchemaVersion = 1;     // == remotewm.v1.SCHEMA_VERSION_CURRENT
inline constexpr std::uint32_t kMinSchemaVersion = 1;
inline constexpr std::size_t kTokenBytes = 32;

// Cryptographically random bytes (remotewm::posix::randomBytes; falls back to /dev/urandom).
Result<std::string> generateToken(std::size_t bytes = kTokenBytes);

// Constant-time w.r.t. content (length is not secret). Empty never equals anything.
bool constantTimeEqual(std::string_view a, std::string_view b) noexcept;

// Highest version supported by both sides; Unsupported if ranges do not overlap.
// A peer advertising min 0 is treated as min == max (single-version peer).
Result<std::uint32_t> negotiateVersion(std::uint32_t peerMin, std::uint32_t peerMax,
                                       std::uint32_t ourMin = kMinSchemaVersion,
                                       std::uint32_t ourMax = kSchemaVersion);

// Core side: validates a worker's first message. Returns the negotiated version.
// Errors: Unauthenticated (token / session mismatch), Unsupported (version).
Result<std::uint32_t> verifyWorkerHello(const v1::WorkerHello& hello, std::string_view expectedToken,
                                        const SessionId& expectedSession);

// Core side: validates a client Hello. If expectedToken is non-empty it must match.
Result<std::uint32_t> verifyClientHello(const v1::Hello& hello, std::string_view expectedToken = {});

}  // namespace remotewm::ipc
