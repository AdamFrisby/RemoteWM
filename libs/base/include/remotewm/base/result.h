// Explicit error flow (design §21.1): no exceptions across module boundaries.
#pragma once
#include <expected>
#include <string>
#include <utility>

namespace remotewm {

enum class ErrorCode {
    Unknown,
    InvalidArgument,
    NotFound,
    AlreadyExists,
    PermissionDenied,
    Unauthenticated,
    IdentityMismatch,   // peer certificate / fingerprint changed: fail closed
    Unsupported,        // capability honestly absent; never fake success
    Unavailable,        // transient: endpoint offline, worker gone
    Timeout,
    ProtocolError,      // malformed/hostile remote or IPC input
    ResourceExhausted,  // size/dimension/limit exceeded
    IoError,
    Internal,
    Cancelled,
    Locked,             // vault or controller locked
};

const char* toString(ErrorCode) noexcept;

struct Error {
    ErrorCode code = ErrorCode::Unknown;
    std::string message;  // MUST NOT contain secrets, clipboard text or keystrokes
};

template <typename T>
using Result = std::expected<T, Error>;
using Status = std::expected<void, Error>;

inline std::unexpected<Error> fail(ErrorCode code, std::string message = {}) {
    return std::unexpected<Error>(Error{code, std::move(message)});
}

}  // namespace remotewm
