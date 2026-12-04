#include "rws/rdp/logic.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>

namespace rws::rdp {

const char* toString(ConnectionState s) noexcept {
    switch (s) {
        case ConnectionState::Idle: return "idle";
        case ConnectionState::Connecting: return "connecting";
        case ConnectionState::Connected: return "connected";
        case ConnectionState::Disconnecting: return "disconnecting";
        case ConnectionState::Disconnected: return "disconnected";
    }
    return "unknown";
}

const char* toString(RdpErrorKind k) noexcept {
    switch (k) {
        case RdpErrorKind::None: return "none";
        case RdpErrorKind::Authentication: return "authentication";
        case RdpErrorKind::Network: return "network";
        case RdpErrorKind::Identity: return "identity";
        case RdpErrorKind::Licence: return "licence";
        case RdpErrorKind::Security: return "security";
        case RdpErrorKind::Timeout: return "timeout";
        case RdpErrorKind::ServerDisconnect: return "server_disconnect";
        case RdpErrorKind::Cancelled: return "cancelled";
        case RdpErrorKind::AccessDenied: return "access_denied";
        case RdpErrorKind::Other: return "other";
    }
    return "other";
}

static bool hasControlOrSpace(std::string_view s) {
    return std::any_of(s.begin(), s.end(), [](unsigned char c) { return c <= 0x20 || c == 0x7f; });
}
static bool hasControl(std::string_view s) {
    return std::any_of(s.begin(), s.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

Result<SettingsPlan> buildSettingsPlan(const RdpConnectParams& p) {
    if (p.host.empty() || p.host.size() > 253 || hasControlOrSpace(p.host) || p.host.front() == '/')
        return fail(ErrorCode::InvalidArgument, "invalid host");
    if (p.port == 0) return fail(ErrorCode::InvalidArgument, "invalid port");
    if (p.username.size() > 256 || p.domain.size() > 256 || hasControl(p.username) || hasControl(p.domain))
        return fail(ErrorCode::InvalidArgument, "invalid username/domain");
    if (!p.gatewayHost.empty())
        return fail(ErrorCode::Unsupported, "RDP Gateway is not supported by this build");
    if (p.multiMonitor)
        return fail(ErrorCode::Unsupported, "RDP multi-monitor is not supported by this build");
    if (p.colorDepth != 32) return fail(ErrorCode::Unsupported, "only 32-bit colour depth is supported");
    if (!validDesktopSize(p.width, p.height)) return fail(ErrorCode::InvalidArgument, "desktop size out of range");
    if (p.scalePercent < 100 || p.scalePercent > 500)
        return fail(ErrorCode::InvalidArgument, "scale must be 100..500 percent");
    if (!p.pinnedCertSha256.empty() && normalizeFingerprint(p.pinnedCertSha256).size() != 64)
        return fail(ErrorCode::InvalidArgument, "pinned fingerprint must be SHA-256 hex");
    if (p.connectTimeoutMs < 500 || p.connectTimeoutMs > 120000)
        return fail(ErrorCode::InvalidArgument, "connect timeout out of range");

    SettingsPlan s;
    s.host = p.host;
    s.port = p.port;
    s.username = p.username;
    s.domain = p.domain;
    s.width = p.width & ~1u;  // RDP display control requires even width; keep it even from the start
    s.height = p.height;
    s.desktopScaleFactor = p.scalePercent;
    s.deviceScaleFactor = p.scalePercent >= 180 ? 180 : (p.scalePercent >= 140 ? 140 : 100);
    switch (p.security) {
        case SecurityPolicy::NlaRequired: s.nla = true; s.tls = false; break;
        case SecurityPolicy::NlaOrTls: s.nla = true; s.tls = true; break;
        case SecurityPolicy::TlsOnly: s.nla = false; s.tls = true; break;
    }
    s.rdpSecurity = false;
    s.negotiate = true;
    s.colorDepth = 32;
    s.gfx = p.gfx;
    s.gfxH264 = p.gfx && p.gfxH264;
    s.remoteFx = p.remoteFx;
    s.nsCodec = p.nsCodec;
    s.displayControl = p.dynamicResolution;
    s.clipboard = p.clipboardText;
    s.audioPlayback = false;  // §25.8 not implemented; reported as capability false
    s.keyboardLayout = p.keyboardLayout;
    s.connectTimeoutMs = p.connectTimeoutMs;
    return s;
}

std::string normalizeFingerprint(std::string_view fp) {
    std::string out;
    out.reserve(fp.size());
    for (unsigned char c : fp) {
        if (std::isxdigit(c)) out.push_back(static_cast<char>(std::tolower(c)));
        else if (c == ':' || c == ' ' || c == '-') continue;
        else return {};  // not a fingerprint
    }
    return out;
}

PinStatus checkPin(std::string_view pinned, std::string_view presented) {
    if (pinned.empty()) return PinStatus::NoPin;
    const std::string a = normalizeFingerprint(pinned), b = normalizeFingerprint(presented);
    if (a.empty() || b.empty() || a.size() != b.size()) return PinStatus::Mismatch;
    unsigned diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned>(a[i] ^ b[i]);
    return diff == 0 ? PinStatus::Match : PinStatus::Mismatch;
}

void PressedKeyTracker::onKey(KeyId key, bool down) {
    if (down) down_.insert(key);
    else down_.erase(key);
}
std::vector<KeyId> PressedKeyTracker::drain() {
    std::vector<KeyId> v(down_.begin(), down_.end());
    down_.clear();
    return v;
}

Result<std::vector<std::uint8_t>> utf8ToClipboardUtf16(std::string_view in, std::size_t capBytes) {
    std::vector<std::uint8_t> out;
    auto put = [&out](std::uint32_t u) {
        out.push_back(static_cast<std::uint8_t>(u & 0xff));
        out.push_back(static_cast<std::uint8_t>((u >> 8) & 0xff));
    };
    if (in.size() > capBytes) return fail(ErrorCode::ResourceExhausted, "clipboard text exceeds cap");
    out.reserve(in.size() * 2 + 2);
    std::size_t i = 0;
    bool prevCr = false;
    while (i < in.size()) {
        const auto c0 = static_cast<unsigned char>(in[i]);
        std::uint32_t cp = 0;
        std::size_t n = 0;
        if (c0 < 0x80) { cp = c0; n = 1; }
        else if ((c0 & 0xE0) == 0xC0) { cp = c0 & 0x1F; n = 2; }
        else if ((c0 & 0xF0) == 0xE0) { cp = c0 & 0x0F; n = 3; }
        else if ((c0 & 0xF8) == 0xF0) { cp = c0 & 0x07; n = 4; }
        else return fail(ErrorCode::InvalidArgument, "invalid UTF-8");
        if (i + n > in.size()) return fail(ErrorCode::InvalidArgument, "truncated UTF-8");
        for (std::size_t k = 1; k < n; ++k) {
            const auto c = static_cast<unsigned char>(in[i + k]);
            if ((c & 0xC0) != 0x80) return fail(ErrorCode::InvalidArgument, "invalid UTF-8");
            cp = (cp << 6) | (c & 0x3F);
        }
        static constexpr std::uint32_t kMin[5] = {0, 0, 0x80, 0x800, 0x10000};
        if (cp < kMin[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return fail(ErrorCode::InvalidArgument, "invalid UTF-8");
        i += n;
        if (cp == 0) break;  // embedded NUL terminates CF_UNICODETEXT
        if (cp == '\n' && !prevCr) put('\r');
        prevCr = (cp == '\r');
        if (cp >= 0x10000) {
            cp -= 0x10000;
            put(0xD800 + (cp >> 10));
            put(0xDC00 + (cp & 0x3FF));
        } else {
            put(cp);
        }
        if (out.size() + 2 > capBytes) return fail(ErrorCode::ResourceExhausted, "clipboard text exceeds cap");
    }
    put(0);
    return out;
}

Result<std::string> clipboardUtf16ToUtf8(std::span<const std::uint8_t> in, std::size_t capBytes) {
    if (in.size() > capBytes) return fail(ErrorCode::ResourceExhausted, "clipboard text exceeds cap");
    std::string out;
    out.reserve(in.size());
    auto put = [&out](std::uint32_t cp) {
        if (cp < 0x80) out.push_back(static_cast<char>(cp));
        else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    };
    const std::size_t units = in.size() / 2;  // an odd trailing byte is ignored
    auto unit = [&in](std::size_t k) {
        return static_cast<std::uint32_t>(in[2 * k]) | (static_cast<std::uint32_t>(in[2 * k + 1]) << 8);
    };
    for (std::size_t k = 0; k < units; ++k) {
        std::uint32_t u = unit(k);
        if (u == 0) break;
        if (u == '\r' && k + 1 < units && unit(k + 1) == '\n') continue;  // CRLF -> LF
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (k + 1 < units) {
                const std::uint32_t lo = unit(k + 1);
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    put(0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00));
                    ++k;
                    continue;
                }
            }
            u = 0xFFFD;
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            u = 0xFFFD;
        }
        put(u);
    }
    return out;
}

bool validDesktopSize(std::uint64_t w, std::uint64_t h) {
    return w >= kMinDesktopDim && h >= kMinDesktopDim && w <= kMaxDesktopDim && h <= kMaxDesktopDim;
}

std::optional<Rect> clampRect(const Rect& r, std::uint32_t boundW, std::uint32_t boundH) {
    if (boundW == 0 || boundH == 0 || boundW > 65536 || boundH > 65536) return std::nullopt;
    const std::int64_t x0 = std::max<std::int64_t>(r.x, 0);
    const std::int64_t y0 = std::max<std::int64_t>(r.y, 0);
    const std::int64_t x1 = std::min<std::int64_t>(static_cast<std::int64_t>(r.x) + r.w, boundW);
    const std::int64_t y1 = std::min<std::int64_t>(static_cast<std::int64_t>(r.y) + r.h, boundH);
    if (r.w <= 0 || r.h <= 0 || x1 <= x0 || y1 <= y0) return std::nullopt;
    return Rect{static_cast<std::int32_t>(x0), static_cast<std::int32_t>(y0),
                static_cast<std::int32_t>(x1 - x0), static_cast<std::int32_t>(y1 - y0)};
}

bool copyRect32(const std::uint8_t* src, std::uint32_t srcW, std::uint32_t srcH, std::uint32_t srcStride,
                const FrameBuffer& dst, const Rect& rect) {
    if (!src || !dst.data) return false;
    if (srcW != dst.width || srcH != dst.height) return false;
    if (static_cast<std::uint64_t>(srcW) * 4 > srcStride || static_cast<std::uint64_t>(dst.width) * 4 > dst.stride)
        return false;
    const auto c = clampRect(rect, srcW, srcH);
    if (!c || *c != rect) return false;  // caller must pass an already-clamped rect
    const std::size_t rowBytes = static_cast<std::size_t>(rect.w) * 4;
    for (std::int32_t row = 0; row < rect.h; ++row) {
        const std::size_t y = static_cast<std::size_t>(rect.y + row);
        std::memcpy(dst.data + y * dst.stride + static_cast<std::size_t>(rect.x) * 4,
                    src + y * srcStride + static_cast<std::size_t>(rect.x) * 4, rowBytes);
    }
    return true;
}

bool ResizeDebouncer::outstanding(Clock::time_point now) {
    if (outstanding_ && now - lastSent_ >= cfg_.outstandingTimeout) outstanding_ = false;  // §25.4 recovery
    return outstanding_;
}

Status ResizeDebouncer::admit(std::uint32_t w, std::uint32_t h, std::uint32_t curW, std::uint32_t curH,
                              Clock::time_point now, bool force) {
    if (!validDesktopSize(w, h)) return fail(ErrorCode::InvalidArgument, "resize out of range");
    if (outstanding(now)) return fail(ErrorCode::Unavailable, "a resize is already outstanding");
    if (w == curW && h == curH) return fail(ErrorCode::AlreadyExists, "size unchanged");
    if (force) return {};
    if (everSent_ && now - lastSent_ < cfg_.minInterval)
        return fail(ErrorCode::Unavailable, "resize rate limited");
    const double cur = static_cast<double>(curW) * curH, req = static_cast<double>(w) * h;
    if (cur > 0) {
        const double change = (req > cur ? req - cur : cur - req) / cur;
        if (change < cfg_.minAreaChange) return fail(ErrorCode::AlreadyExists, "size change below threshold");
    }
    return {};
}

const char* securityProtocolName(std::uint32_t p) noexcept {
    if (p & 0x8u) return "nla-ext";
    if (p & 0x2u) return "nla";
    if (p & 0x1u) return "tls";
    if (p == 0) return "rdp";
    return "other";
}

}  // namespace rws::rdp
