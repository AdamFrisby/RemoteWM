#include "remotewm/base/ids.h"

#include <algorithm>
#include <random>

#include "remotewm/base/result.h"

namespace remotewm {

const char* toString(ErrorCode c) noexcept {
    switch (c) {
        case ErrorCode::Unknown:
            return "Unknown";
        case ErrorCode::InvalidArgument:
            return "InvalidArgument";
        case ErrorCode::NotFound:
            return "NotFound";
        case ErrorCode::AlreadyExists:
            return "AlreadyExists";
        case ErrorCode::PermissionDenied:
            return "PermissionDenied";
        case ErrorCode::Unauthenticated:
            return "Unauthenticated";
        case ErrorCode::IdentityMismatch:
            return "IdentityMismatch";
        case ErrorCode::Unsupported:
            return "Unsupported";
        case ErrorCode::Unavailable:
            return "Unavailable";
        case ErrorCode::Timeout:
            return "Timeout";
        case ErrorCode::ProtocolError:
            return "ProtocolError";
        case ErrorCode::ResourceExhausted:
            return "ResourceExhausted";
        case ErrorCode::IoError:
            return "IoError";
        case ErrorCode::Internal:
            return "Internal";
        case ErrorCode::Cancelled:
            return "Cancelled";
        case ErrorCode::Locked:
            return "Locked";
    }
    return "Unknown";
}

Uuid Uuid::generate() {
    static thread_local std::random_device rd;
    Uuid u;
    for (std::size_t i = 0; i < 16; i += 4) {
        const std::uint32_t r = rd();
        for (std::size_t j = 0; j < 4; ++j)
            u.bytes[i + j] = static_cast<std::uint8_t>(r >> (8 * j));
    }
    u.bytes[6] = static_cast<std::uint8_t>((u.bytes[6] & 0x0F) | 0x40);
    u.bytes[8] = static_cast<std::uint8_t>((u.bytes[8] & 0x3F) | 0x80);
    return u;
}

static int hexVal(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

std::optional<Uuid> Uuid::parse(std::string_view text) {
    if (text.size() != 36)
        return std::nullopt;
    Uuid u;
    std::size_t byte = 0;
    for (std::size_t i = 0; i < 36;) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (text[i] != '-')
                return std::nullopt;
            ++i;
            continue;
        }
        const int hi = hexVal(text[i]), lo = hexVal(text[i + 1]);
        if (hi < 0 || lo < 0)
            return std::nullopt;
        u.bytes[byte++] = static_cast<std::uint8_t>((hi << 4) | lo);
        i += 2;
    }
    return u;
}

std::optional<Uuid> Uuid::fromBytes(std::string_view raw16) {
    if (raw16.size() != 16)
        return std::nullopt;
    Uuid u;
    std::copy(raw16.begin(), raw16.end(), u.bytes.begin());
    return u;
}

std::string Uuid::toString() const {
    static const char* hex = "0123456789abcdef";
    std::string s;
    s.reserve(36);
    for (std::size_t i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            s += '-';
        s += hex[bytes[i] >> 4];
        s += hex[bytes[i] & 0xF];
    }
    return s;
}

std::string Uuid::toBytes() const {
    return std::string(bytes.begin(), bytes.end());
}

bool Uuid::isNil() const noexcept {
    return std::all_of(bytes.begin(), bytes.end(), [](std::uint8_t b) { return b == 0; });
}

}  // namespace remotewm
