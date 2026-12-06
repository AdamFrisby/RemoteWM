#include "remotewm/rdp/logic.h"

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <limits>

#include "remotewm/base/platform.h"
#include "remotewm/rdp/rail.h"

namespace remotewm::rdp {

const char* toString(ConnectionState s) noexcept {
    switch (s) {
        case ConnectionState::Idle:
            return "idle";
        case ConnectionState::Connecting:
            return "connecting";
        case ConnectionState::Connected:
            return "connected";
        case ConnectionState::Disconnecting:
            return "disconnecting";
        case ConnectionState::Disconnected:
            return "disconnected";
    }
    return "unknown";
}

const char* toString(RdpErrorKind k) noexcept {
    switch (k) {
        case RdpErrorKind::None:
            return "none";
        case RdpErrorKind::Authentication:
            return "authentication";
        case RdpErrorKind::Network:
            return "network";
        case RdpErrorKind::Identity:
            return "identity";
        case RdpErrorKind::Licence:
            return "licence";
        case RdpErrorKind::Security:
            return "security";
        case RdpErrorKind::Timeout:
            return "timeout";
        case RdpErrorKind::ServerDisconnect:
            return "server_disconnect";
        case RdpErrorKind::Cancelled:
            return "cancelled";
        case RdpErrorKind::AccessDenied:
            return "access_denied";
        case RdpErrorKind::Capability:
            return "capability";
        case RdpErrorKind::Other:
            return "other";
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
    if (p.port == 0)
        return fail(ErrorCode::InvalidArgument, "invalid port");
    if (p.username.size() > 256 || p.domain.size() > 256 || hasControl(p.username) || hasControl(p.domain))
        return fail(ErrorCode::InvalidArgument, "invalid username/domain");
    const bool gateway = !p.gateway.host.empty();
    if (gateway) {
        if (p.gateway.host.size() > 253 || hasControlOrSpace(p.gateway.host) || p.gateway.host.front() == '/')
            return fail(ErrorCode::InvalidArgument, "invalid gateway host");
        if (p.gateway.port == 0)
            return fail(ErrorCode::InvalidArgument, "invalid gateway port");
        if (p.gateway.username.size() > 256 || p.gateway.domain.size() > 256 || hasControl(p.gateway.username) ||
            hasControl(p.gateway.domain))
            return fail(ErrorCode::InvalidArgument, "invalid gateway username/domain");
        if (!p.gateway.pinnedCertSha256.empty() && normalizeFingerprint(p.gateway.pinnedCertSha256).size() != 64)
            return fail(ErrorCode::InvalidArgument, "gateway pinned fingerprint must be SHA-256 hex");
    } else if (!p.gateway.username.empty() || !p.gateway.domain.empty() || !p.gateway.pinnedCertSha256.empty()) {
        return fail(ErrorCode::InvalidArgument, "gateway settings without a gateway host");
    }
    if (p.colorDepth != 32)
        return fail(ErrorCode::Unsupported, "only 32-bit colour depth is supported");
    std::uint32_t width = p.width, height = p.height, scale = p.scalePercent;
    std::vector<MonitorRequest> monitors;
    if (!p.monitors.empty()) {
        auto plan = planMonitorLayout(p.monitors);
        if (!plan)
            return std::unexpected(plan.error());
        width = plan->width;
        height = plan->height;
        for (const auto& m : plan->rdp)
            if (m.primary)
                scale = m.scalePercent;
        if (plan->rdp.size() > 1)
            monitors = plan->rdp;
    }
    if (!validDesktopSize(width, height))
        return fail(ErrorCode::InvalidArgument, "desktop size out of range");
    if (scale < 100 || scale > 500)
        return fail(ErrorCode::InvalidArgument, "scale must be 100..500 percent");
    if (p.drive.enabled)
        if (auto st = validateDriveRedirection(p.drive); !st)
            return std::unexpected(st.error());
    if (!p.pinnedCertSha256.empty() && normalizeFingerprint(p.pinnedCertSha256).size() != 64)
        return fail(ErrorCode::InvalidArgument, "pinned fingerprint must be SHA-256 hex");
    if (p.remoteApp && !p.railInitialProgram.empty()) {
        if (auto st = validateRailExec({p.railInitialProgram, p.railInitialWorkingDir, p.railInitialArguments}); !st)
            return std::unexpected(st.error());
    }
    if (p.connectTimeoutMs < 500 || p.connectTimeoutMs > 120000)
        return fail(ErrorCode::InvalidArgument, "connect timeout out of range");

    SettingsPlan s;
    s.host = p.host;
    s.port = p.port;
    s.username = p.username;
    s.domain = p.domain;
    s.width = width & ~1u;  // RDP display control requires even width; keep it even from the start
    s.height = height;
    s.desktopScaleFactor = scale;
    s.deviceScaleFactor = scale >= 180 ? 180 : (scale >= 140 ? 140 : 100);
    s.monitors = std::move(monitors);
    s.gatewayEnabled = gateway;
    if (gateway) {
        s.gatewayHost = p.gateway.host;
        s.gatewayPort = p.gateway.port;
        s.gatewayUsername = p.gateway.username;
        s.gatewayDomain = p.gateway.domain;
    }
    s.driveRedirection = p.drive.enabled;
    if (p.drive.enabled) {
        s.drivePath = p.drive.path;
        s.driveName = p.drive.name;
        s.driveReadOnly = p.drive.readOnly;
    }
    switch (p.security) {
        case SecurityPolicy::NlaRequired:
            s.nla = true;
            s.tls = false;
            break;
        case SecurityPolicy::NlaOrTls:
            s.nla = true;
            s.tls = true;
            break;
        case SecurityPolicy::TlsOnly:
            s.nla = false;
            s.tls = true;
            break;
    }
    s.rdpSecurity = false;
    s.negotiate = true;
    s.colorDepth = 32;
    s.remoteApp = p.remoteApp;
    // RemoteApp needs RDPGFX on Windows 11 (the server ends a RemoteApp session on the classic update path); its
    // window-mapped surfaces are composed into the desktop surface and published per window by the engine.
    s.gfx = p.gfx;
    s.gfxH264 = s.gfx && p.gfxH264;
    s.remoteFx = p.remoteFx;
    s.nsCodec = p.nsCodec;
    s.displayControl = p.dynamicResolution;
    s.clipboard = p.clipboardText;
    s.audioPlayback = p.audioPlayback;  // RdpEngine::start clears it when no IAudioSink was given
    s.keyboardLayout = p.keyboardLayout;
    s.connectTimeoutMs = p.connectTimeoutMs;
    return s;
}

std::optional<GfxH264Option> parseGfxH264Option(std::string_view o) {
    if (o.empty() || o == "auto")
        return GfxH264Option::Auto;
    if (o == "off")
        return GfxH264Option::Off;
    return std::nullopt;
}

GfxH264Decision decideGfxH264(GfxH264Option option, bool gfx, const H264Support& support) {
    if (!gfx)
        return {false, "RDPGFX is disabled"};
    if (option == GfxH264Option::Off)
        return {false, "disabled by profile option rdp.gfx_h264=off"};
    if (!support.available())
        return {false, support.detail.empty() ? std::string("no H.264 decoder in this FreeRDP build") : support.detail};
    return {true, support.detail.empty() ? std::string("H.264 decoder available") : support.detail};
}

std::string normalizeFingerprint(std::string_view fp) {
    std::string out;
    out.reserve(fp.size());
    for (unsigned char c : fp) {
        if (std::isxdigit(c))
            out.push_back(static_cast<char>(std::tolower(c)));
        else if (c == ':' || c == ' ' || c == '-')
            continue;
        else
            return {};  // not a fingerprint
    }
    return out;
}

PinStatus checkPin(std::string_view pinned, std::string_view presented) {
    if (pinned.empty())
        return PinStatus::NoPin;
    const std::string a = normalizeFingerprint(pinned), b = normalizeFingerprint(presented);
    if (a.empty() || b.empty() || a.size() != b.size())
        return PinStatus::Mismatch;
    unsigned diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned>(a[i] ^ b[i]);
    return diff == 0 ? PinStatus::Match : PinStatus::Mismatch;
}

void PressedKeyTracker::onKey(KeyId key, bool down) {
    if (down)
        down_.insert(key);
    else
        down_.erase(key);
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
    if (in.size() > capBytes)
        return fail(ErrorCode::ResourceExhausted, "clipboard text exceeds cap");
    out.reserve(in.size() * 2 + 2);
    std::size_t i = 0;
    bool prevCr = false;
    while (i < in.size()) {
        const auto c0 = static_cast<unsigned char>(in[i]);
        std::uint32_t cp = 0;
        std::size_t n = 0;
        if (c0 < 0x80) {
            cp = c0;
            n = 1;
        } else if ((c0 & 0xE0) == 0xC0) {
            cp = c0 & 0x1F;
            n = 2;
        } else if ((c0 & 0xF0) == 0xE0) {
            cp = c0 & 0x0F;
            n = 3;
        } else if ((c0 & 0xF8) == 0xF0) {
            cp = c0 & 0x07;
            n = 4;
        } else
            return fail(ErrorCode::InvalidArgument, "invalid UTF-8");
        if (i + n > in.size())
            return fail(ErrorCode::InvalidArgument, "truncated UTF-8");
        for (std::size_t k = 1; k < n; ++k) {
            const auto c = static_cast<unsigned char>(in[i + k]);
            if ((c & 0xC0) != 0x80)
                return fail(ErrorCode::InvalidArgument, "invalid UTF-8");
            cp = (cp << 6) | (c & 0x3F);
        }
        static constexpr std::uint32_t kMin[5] = {0, 0, 0x80, 0x800, 0x10000};
        if (cp < kMin[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return fail(ErrorCode::InvalidArgument, "invalid UTF-8");
        i += n;
        if (cp == 0)
            break;  // embedded NUL terminates CF_UNICODETEXT
        if (cp == '\n' && !prevCr)
            put('\r');
        prevCr = (cp == '\r');
        if (cp >= 0x10000) {
            cp -= 0x10000;
            put(0xD800 + (cp >> 10));
            put(0xDC00 + (cp & 0x3FF));
        } else {
            put(cp);
        }
        if (out.size() + 2 > capBytes)
            return fail(ErrorCode::ResourceExhausted, "clipboard text exceeds cap");
    }
    put(0);
    return out;
}

Result<std::string> clipboardUtf16ToUtf8(std::span<const std::uint8_t> in, std::size_t capBytes) {
    if (in.size() > capBytes)
        return fail(ErrorCode::ResourceExhausted, "clipboard text exceeds cap");
    std::string out;
    out.reserve(in.size());
    auto put = [&out](std::uint32_t cp) {
        if (cp < 0x80)
            out.push_back(static_cast<char>(cp));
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
        if (u == 0)
            break;
        if (u == '\r' && k + 1 < units && unit(k + 1) == '\n')
            continue;  // CRLF -> LF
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
    if (boundW == 0 || boundH == 0 || boundW > 65536 || boundH > 65536)
        return std::nullopt;
    const std::int64_t x0 = std::max<std::int64_t>(r.x, 0);
    const std::int64_t y0 = std::max<std::int64_t>(r.y, 0);
    const std::int64_t x1 = std::min<std::int64_t>(static_cast<std::int64_t>(r.x) + r.w, boundW);
    const std::int64_t y1 = std::min<std::int64_t>(static_cast<std::int64_t>(r.y) + r.h, boundH);
    if (r.w <= 0 || r.h <= 0 || x1 <= x0 || y1 <= y0)
        return std::nullopt;
    return Rect{static_cast<std::int32_t>(x0), static_cast<std::int32_t>(y0), static_cast<std::int32_t>(x1 - x0),
                static_cast<std::int32_t>(y1 - y0)};
}

bool copyRect32(const std::uint8_t* src, std::uint32_t srcW, std::uint32_t srcH, std::uint32_t srcStride,
                const FrameBuffer& dst, const Rect& rect) {
    if (!src || !dst.data)
        return false;
    if (srcW != dst.width || srcH != dst.height)
        return false;
    if (static_cast<std::uint64_t>(srcW) * 4 > srcStride || static_cast<std::uint64_t>(dst.width) * 4 > dst.stride)
        return false;
    const auto c = clampRect(rect, srcW, srcH);
    if (!c || *c != rect)
        return false;  // caller must pass an already-clamped rect
    const std::size_t rowBytes = static_cast<std::size_t>(rect.w) * 4;
    for (std::int32_t row = 0; row < rect.h; ++row) {
        const std::size_t y = static_cast<std::size_t>(rect.y + row);
        std::memcpy(dst.data + y * dst.stride + static_cast<std::size_t>(rect.x) * 4,
                    src + y * srcStride + static_cast<std::size_t>(rect.x) * 4, rowBytes);
    }
    return true;
}

bool ResizeDebouncer::outstanding(Clock::time_point now) {
    if (outstanding_ && now - lastSent_ >= cfg_.outstandingTimeout)
        outstanding_ = false;  // §25.4 recovery
    return outstanding_;
}

Status ResizeDebouncer::admit(std::uint32_t w, std::uint32_t h, std::uint32_t curW, std::uint32_t curH,
                              Clock::time_point now, bool force) {
    if (!validDesktopSize(w, h))
        return fail(ErrorCode::InvalidArgument, "resize out of range");
    if (outstanding(now))
        return fail(ErrorCode::Unavailable, "a resize is already outstanding");
    if (w == curW && h == curH)
        return fail(ErrorCode::AlreadyExists, "size unchanged");
    if (force)
        return {};
    if (everSent_ && now - lastSent_ < cfg_.minInterval)
        return fail(ErrorCode::Unavailable, "resize rate limited");
    const double cur = static_cast<double>(curW) * curH, req = static_cast<double>(w) * h;
    if (cur > 0) {
        const double change = (req > cur ? req - cur : cur - req) / cur;
        if (change < cfg_.minAreaChange)
            return fail(ErrorCode::AlreadyExists, "size change below threshold");
    }
    return {};
}

// ---------------- multi-monitor (§25.5) ----------------

Result<MonitorPlan> planMonitorLayout(std::span<const MonitorRequest> requested, std::uint32_t maxMonitors,
                                      std::uint64_t maxTotalArea) {
    if (requested.empty())
        return fail(ErrorCode::InvalidArgument, "no monitors");
    if (requested.size() > kMaxMonitors)
        return fail(ErrorCode::ResourceExhausted, "too many monitors");
    if (maxMonitors && requested.size() > maxMonitors)
        return fail(ErrorCode::ResourceExhausted, "more monitors than the server allows");
    std::vector<MonitorRequest> ms(requested.begin(), requested.end());
    std::size_t primary = ms.size();
    std::uint64_t area = 0;
    constexpr std::int64_t kCoordLimit = 32766;
    for (std::size_t i = 0; i < ms.size(); ++i) {
        auto& m = ms[i];
        m.rect.w &= ~1;  // Display Control requires even widths
        if (m.rect.w < static_cast<std::int32_t>(kMinDesktopDim) ||
            m.rect.h < static_cast<std::int32_t>(kMinDesktopDim) ||
            m.rect.w > static_cast<std::int32_t>(kMaxDesktopDim) ||
            m.rect.h > static_cast<std::int32_t>(kMaxDesktopDim))
            return fail(ErrorCode::InvalidArgument, "monitor size out of range");
        if (m.rect.x < -kCoordLimit || m.rect.x > kCoordLimit || m.rect.y < -kCoordLimit || m.rect.y > kCoordLimit)
            return fail(ErrorCode::InvalidArgument, "monitor position out of range");
        if (m.scalePercent < 100 || m.scalePercent > 500)
            return fail(ErrorCode::InvalidArgument, "monitor scale must be 100..500 percent");
        if (m.primary) {
            if (primary != ms.size())
                return fail(ErrorCode::InvalidArgument, "more than one primary monitor");
            primary = i;
        }
        area += static_cast<std::uint64_t>(m.rect.w) * static_cast<std::uint64_t>(m.rect.h);
    }
    if (primary == ms.size())
        primary = 0;
    ms[primary].primary = true;
    if (maxTotalArea && area > maxTotalArea)
        return fail(ErrorCode::ResourceExhausted, "layout exceeds the server monitor area limit");

    auto x2 = [](const Rect& r) { return static_cast<std::int64_t>(r.x) + r.w; };
    auto y2 = [](const Rect& r) { return static_cast<std::int64_t>(r.y) + r.h; };
    for (std::size_t i = 0; i < ms.size(); ++i)
        for (std::size_t j = i + 1; j < ms.size(); ++j) {
            const Rect &a = ms[i].rect, &b = ms[j].rect;
            if (a.x < x2(b) && b.x < x2(a) && a.y < y2(b) && b.y < y2(a))
                return fail(ErrorCode::InvalidArgument, "monitors overlap");
        }
    // No gaps: the "shares an edge segment" graph must be connected.
    auto adjacent = [&](const Rect& a, const Rect& b) {
        const bool xOverlap = a.x < x2(b) && b.x < x2(a), yOverlap = a.y < y2(b) && b.y < y2(a);
        return ((x2(a) == b.x || x2(b) == a.x) && yOverlap) || ((y2(a) == b.y || y2(b) == a.y) && xOverlap);
    };
    std::vector<bool> seen(ms.size(), false);
    std::vector<std::size_t> stack{0};
    seen[0] = true;
    std::size_t reached = 1;
    while (!stack.empty()) {
        const std::size_t i = stack.back();
        stack.pop_back();
        for (std::size_t j = 0; j < ms.size(); ++j)
            if (!seen[j] && adjacent(ms[i].rect, ms[j].rect)) {
                seen[j] = true;
                ++reached;
                stack.push_back(j);
            }
    }
    if (reached != ms.size())
        return fail(ErrorCode::InvalidArgument, "monitors must be adjacent (no gaps)");

    std::int64_t minX = ms[0].rect.x, minY = ms[0].rect.y, maxX = x2(ms[0].rect), maxY = y2(ms[0].rect);
    for (const auto& m : ms) {
        minX = std::min<std::int64_t>(minX, m.rect.x);
        minY = std::min<std::int64_t>(minY, m.rect.y);
        maxX = std::max(maxX, x2(m.rect));
        maxY = std::max(maxY, y2(m.rect));
    }
    if (!validDesktopSize(static_cast<std::uint64_t>(maxX - minX), static_cast<std::uint64_t>(maxY - minY)))
        return fail(ErrorCode::ResourceExhausted, "combined desktop size out of range");
    MonitorPlan plan;
    plan.width = static_cast<std::uint32_t>(maxX - minX);
    plan.height = static_cast<std::uint32_t>(maxY - minY);
    const std::int32_t px = ms[primary].rect.x, py = ms[primary].rect.y;
    for (const auto& m : ms) {
        MonitorRequest r = m, sf = m;
        r.rect.x = m.rect.x - px;
        r.rect.y = m.rect.y - py;
        sf.rect.x = static_cast<std::int32_t>(m.rect.x - minX);
        sf.rect.y = static_cast<std::int32_t>(m.rect.y - minY);
        plan.rdp.push_back(r);
        plan.surface.push_back(sf);
    }
    return plan;
}

MonitorLayout effectiveMonitorLayout(const MonitorPlan* requested, std::uint32_t desktopW, std::uint32_t desktopH,
                                     std::uint32_t scalePercent, std::uint32_t maxMonitors) {
    MonitorLayout l;
    l.desktopWidth = desktopW;
    l.desktopHeight = desktopH;
    l.maxMonitors = maxMonitors;
    if (requested && requested->width == desktopW && requested->height == desktopH) {
        l.monitors = requested->surface;
        l.matchesRequest = true;
    } else {
        // The server dictated something else: all we know is one desktop of that size.
        l.monitors.push_back(MonitorRequest{
            Rect{0, 0, static_cast<std::int32_t>(desktopW), static_cast<std::int32_t>(desktopH)}, true, scalePercent});
        l.matchesRequest = requested == nullptr;
    }
    return l;
}

// ---------------- drive redirection (§16.6) ----------------

Status validateDriveRedirection(const DriveRedirection& d) {
#ifdef _WIN32
    const std::filesystem::path native = platform::pathFromUtf8(d.path);
    if (d.path.empty() || !native.is_absolute() || d.path.size() > 4096 || hasControl(d.path))
        return fail(ErrorCode::InvalidArgument, "drive redirection needs an absolute directory path");
    if (native == native.root_path())
        return fail(ErrorCode::InvalidArgument, "refusing to redirect the filesystem root");
#else
    if (d.path.empty() || d.path.front() != '/' || d.path.size() > 4096 || hasControl(d.path))
        return fail(ErrorCode::InvalidArgument, "drive redirection needs an absolute directory path");
    if (d.path == "/")
        return fail(ErrorCode::InvalidArgument, "refusing to redirect the filesystem root");
#endif
    if (d.name.empty() || d.name.size() > 8 || !std::all_of(d.name.begin(), d.name.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '_' || c == '-';
        }))
        return fail(ErrorCode::InvalidArgument, "drive name must be 1..8 characters of [A-Za-z0-9_-]");
#ifdef _WIN32
    std::error_code ec;
    const auto status = std::filesystem::status(native, ec);
    if (ec || !std::filesystem::exists(status))
        return fail(ErrorCode::NotFound, "drive redirection directory does not exist");
    if (!std::filesystem::is_directory(status))
        return fail(ErrorCode::InvalidArgument, "drive redirection path is not a directory");
#else
    struct stat st{};
    if (::stat(d.path.c_str(), &st) != 0)
        return fail(ErrorCode::NotFound, "drive redirection directory does not exist");
    if (!S_ISDIR(st.st_mode))
        return fail(ErrorCode::InvalidArgument, "drive redirection path is not a directory");
#endif
    return {};
}

DriveIrpAction filterReadOnlyDriveIrp(std::uint32_t major, std::span<std::uint8_t> in) {
    // MS-RDPEFS major function codes
    constexpr std::uint32_t kCreate = 0x00, kClose = 0x02, kRead = 0x03, kWrite = 0x04, kQueryInfo = 0x05,
                            kSetInfo = 0x06, kQueryVolume = 0x0A, kSetVolume = 0x0B, kDirControl = 0x0C,
                            kDeviceControl = 0x0E, kLock = 0x11;
    switch (major) {
        case kWrite:
            return DriveIrpAction::DenyWrite;
        case kSetInfo:
            return DriveIrpAction::DenySetInformation;  // rename, delete, truncate, attributes
        case kSetVolume:
            return DriveIrpAction::DenyOther;
        case kClose:
        case kRead:
        case kQueryInfo:
        case kQueryVolume:
        case kDirControl:
        case kDeviceControl:
        case kLock:
            return DriveIrpAction::Forward;
        case kCreate:
            break;
        default:
            return DriveIrpAction::DenyOther;  // unknown function: fail closed
    }
    // DR_CREATE_REQ: DesiredAccess(4) AllocationSize(8) FileAttributes(4) SharedAccess(4)
    //                CreateDisposition(4) CreateOptions(4) PathLength(4) Path
    if (in.size() < 32)
        return DriveIrpAction::DenyCreate;
    auto rd = [&](std::size_t off) {
        return static_cast<std::uint32_t>(in[off]) | (static_cast<std::uint32_t>(in[off + 1]) << 8) |
               (static_cast<std::uint32_t>(in[off + 2]) << 16) | (static_cast<std::uint32_t>(in[off + 3]) << 24);
    };
    auto wr = [&](std::size_t off, std::uint32_t v) {
        for (int i = 0; i < 4; ++i)
            in[off + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i));
    };
    constexpr std::uint32_t kSupersede = 0, kOpen = 1, kCreateNew = 2, kOpenIf = 3, kOverwrite = 4, kOverwriteIf = 5;
    constexpr std::uint32_t kDeleteOnClose = 0x00001000;
    // FILE_WRITE_DATA|APPEND_DATA|WRITE_EA|DELETE_CHILD|WRITE_ATTRIBUTES, DELETE|WRITE_DAC|WRITE_OWNER,
    // MAXIMUM_ALLOWED, GENERIC_ALL, GENERIC_WRITE
    constexpr std::uint32_t kWriteBits = 0x00000002u | 0x00000004u | 0x00000010u | 0x00000040u | 0x00000100u |
                                         0x00010000u | 0x00040000u | 0x00080000u | 0x02000000u | 0x10000000u |
                                         0x40000000u;
    constexpr std::uint32_t kGenericRead = 0x80000000u, kReadAttributes = 0x00000080u;
    const std::uint32_t access = rd(0), disposition = rd(20), options = rd(24);
    if (options & kDeleteOnClose)
        return DriveIrpAction::DenyCreate;
    switch (disposition) {
        case kOpen:
            break;
        case kOpenIf:
            wr(20, kOpen);
            break;  // may open an existing file, may not create one
        case kSupersede:
        case kCreateNew:
        case kOverwrite:
        case kOverwriteIf:
            return DriveIrpAction::DenyCreate;
        default:
            return DriveIrpAction::DenyCreate;
    }
    std::uint32_t safe = access & ~kWriteBits;
    if (access & (0x02000000u | 0x10000000u))
        safe |= kGenericRead;  // MAXIMUM_ALLOWED / GENERIC_ALL => read
    if (safe == 0)
        safe = kReadAttributes;
    if (safe != access)
        wr(0, safe);
    return DriveIrpAction::Forward;
}

const char* securityProtocolName(std::uint32_t p) noexcept {
    if (p & 0x8u)
        return "nla-ext";
    if (p & 0x2u)
        return "nla";
    if (p & 0x1u)
        return "tls";
    if (p == 0)
        return "rdp";
    return "other";
}

}  // namespace remotewm::rdp
