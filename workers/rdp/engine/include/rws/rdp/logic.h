// Pure, server-independent logic of the RDP engine (unit-tested without FreeRDP objects).
#pragma once
#include <chrono>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "rws/base/result.h"
#include "rws/rdp/frame_sink.h"
#include "rws/rdp/types.h"

namespace rws::rdp {

// ---- settings model (§25.2): user intent -> exact values written to rdpSettings ----
struct SettingsPlan {
    std::string host;
    std::uint16_t port = 3389;
    std::string username, domain;
    std::uint32_t width = 0, height = 0;
    std::uint32_t desktopScaleFactor = 100;  // 100..500
    std::uint32_t deviceScaleFactor = 100;   // 100, 140 or 180 (MS-RDPBCGR)
    bool nla = true, tls = false, rdpSecurity = false, negotiate = true;
    std::uint32_t colorDepth = 32;
    bool gfx = false, gfxH264 = false, remoteFx = false, nsCodec = false;
    bool displayControl = false;
    bool clipboard = false;
    bool audioPlayback = false;              // rdpsnd static + dynamic channel with our device plugin
    // multi-monitor (§25.5): empty = single monitor; otherwise >= 2 entries in RDP coordinates
    // (primary at 0,0) and width/height hold the bounding box.
    std::vector<MonitorRequest> monitors;
    // RDP Gateway (UC-110). Credentials are NEVER shared with the target implicitly.
    bool gatewayEnabled = false;
    std::string gatewayHost, gatewayUsername, gatewayDomain;
    std::uint16_t gatewayPort = 443;
    bool gatewayUseSameCredentials = false;  // always false: separate credential kind
    bool gatewayBypassLocal = false;         // always false: never silently skip the gateway
    // drive redirection (§16.6)
    bool driveRedirection = false;
    std::string drivePath, driveName;
    bool driveReadOnly = true;
    std::uint32_t keyboardLayout = 0;
    std::uint32_t connectTimeoutMs = 15000;
    bool autoReconnect = false;              // always false: reconnect is the caller's policy
    bool externalCertificateManagement = true;  // always true: every certificate reaches our callback
    bool ignoreCertificate = false;          // always false (§32.5)
    bool remoteApp = false;                  // RAIL (ADR 0011): RemoteApplicationMode + language bar support
    bool operator==(const SettingsPlan&) const = default;
};
Result<SettingsPlan> buildSettingsPlan(const RdpConnectParams& params);

// ---- multi-monitor (§25.5) ----
struct MonitorPlan {
    std::vector<MonitorRequest> rdp;      // RDP / Display Control coordinates: primary at 0,0
    std::vector<MonitorRequest> surface;  // same monitors in desktop-surface pixels: bounding box at 0,0
    std::uint32_t width = 0, height = 0;  // bounding box == desktop surface size
    bool operator==(const MonitorPlan&) const = default;
};
// Validates and normalises a requested layout: 1..kMaxMonitors monitors, each 200..8192 px (width
// rounded down to even), scale 100..500, exactly one primary (none flagged => the first), no
// overlaps, every monitor edge-adjacent to the rest (no gaps), bounding box <= kMaxDesktopDim per
// side. maxMonitors / maxTotalArea are the server's Display Control limits (0 = unknown).
Result<MonitorPlan> planMonitorLayout(std::span<const MonitorRequest> requested, std::uint32_t maxMonitors = 0,
                                      std::uint64_t maxTotalArea = 0);
// The layout to report for a desktop of w x h given the last accepted plan (nullptr = none).
MonitorLayout effectiveMonitorLayout(const MonitorPlan* requested, std::uint32_t desktopW, std::uint32_t desktopH,
                                     std::uint32_t scalePercent, std::uint32_t maxMonitors);

// ---- drive redirection (§16.6) ----
// Pure checks (absolute path without control characters, label 1..8 of [A-Za-z0-9_-]) plus
// "exists and is a directory".
Status validateDriveRedirection(const DriveRedirection& d);
enum class DriveIrpAction { Forward, DenyCreate, DenyWrite, DenySetInformation, DenyOther };
// Read-only enforcement in front of FreeRDP's drive device. `input` is the IRP payload that
// follows the common 20-byte header; a permitted IRP_MJ_CREATE is patched in place so the file
// can only ever be opened for reading (write access bits cleared, OPEN_IF degraded to OPEN).
// Malformed/short create requests are denied.
DriveIrpAction filterReadOnlyDriveIrp(std::uint32_t majorFunction, std::span<std::uint8_t> input);

// ---- certificate pinning (§15.7) ----
std::string normalizeFingerprint(std::string_view fp);  // lowercase hex, separators removed
PinStatus checkPin(std::string_view pinned, std::string_view presented);

// ---- pressed-key tracking for releaseAll (§13) ----
struct KeyId {
    std::uint8_t scancode = 0;
    bool extended = false;
    auto operator<=>(const KeyId&) const = default;
};
class PressedKeyTracker {
public:
    void onKey(KeyId key, bool down);
    bool isDown(KeyId key) const { return down_.contains(key); }
    std::size_t size() const { return down_.size(); }
    std::vector<KeyId> drain();  // returns keys needing key-up, clears the set
private:
    std::set<KeyId> down_;
};

// ---- clipboard text (§25.7) ----
// UTF-8 -> CF_UNICODETEXT payload: UTF-16LE, lone LF -> CRLF, NUL terminated.
Result<std::vector<std::uint8_t>> utf8ToClipboardUtf16(std::string_view utf8, std::size_t capBytes);
// CF_UNICODETEXT payload -> UTF-8: stops at first NUL, CRLF -> LF, bad surrogates -> U+FFFD.
Result<std::string> clipboardUtf16ToUtf8(std::span<const std::uint8_t> utf16le, std::size_t capBytes);

// ---- rich clipboard (§16.5): hardened converters, all sizes capped ----
// UTF-8 HTML fragment -> Windows "HTML Format" (CF_HTML) payload with correct byte offsets.
Result<std::vector<std::uint8_t>> htmlToClipboardHtmlFormat(std::string_view utf8Fragment, std::size_t capBytes);
// CF_HTML payload -> UTF-8 fragment (StartFragment..EndFragment, falling back to StartHTML..EndHTML).
// Offsets are bounds-checked; invalid UTF-8 is replaced with U+FFFD; NULs are dropped.
Result<std::string> clipboardHtmlFormatToHtml(std::span<const std::uint8_t> cfHtml, std::size_t capBytes);

struct BgraImage {
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> bgra;  // top-down, straight alpha, width*height*4
    bool operator==(const BgraImage&) const = default;
};
// CF_DIB (BITMAPINFOHEADER / V4 / V5 + optional masks/palette + pixels) -> BGRA. Supports
// uncompressed 1/4/8-bit paletted, 16/24/32-bit BI_RGB and BI_BITFIELDS, bottom-up and top-down.
Result<BgraImage> dibToBgra(std::span<const std::uint8_t> dib, std::uint64_t maxPixels = kMaxClipboardImagePixels);
// BGRA -> CF_DIB (40-byte header, 32-bit BI_RGB, bottom-up).
Result<std::vector<std::uint8_t>> bgraToDib(const BgraImage& image, std::size_t capBytes = kMaxClipboardImageBytes);
// PNG codec (libpng simplified API). pngCodecBuilt() is false when libpng was not available at
// build time; both converters then fail with Unsupported.
bool pngCodecBuilt() noexcept;
Result<BgraImage> pngToBgra(std::span<const std::uint8_t> png, std::uint64_t maxPixels = kMaxClipboardImagePixels);
Result<std::vector<std::uint8_t>> bgraToPng(const BgraImage& image, std::size_t capBytes = kMaxClipboardImageBytes);

// ---- paint bounds (§25.3, §32.5) ----
// Intersects with [0,w)x[0,h); nullopt if empty/overflowing.
std::optional<Rect> clampRect(const Rect& r, std::uint32_t boundW, std::uint32_t boundH);
// Copies `rect` of a 32bpp source into dst. Returns false (copying nothing) on any inconsistency.
bool copyRect32(const std::uint8_t* src, std::uint32_t srcW, std::uint32_t srcH, std::uint32_t srcStride,
                const FrameBuffer& dst, const Rect& rect);
bool validDesktopSize(std::uint64_t w, std::uint64_t h);

// ---- dynamic resolution guard (§25.4) ----
class ResizeDebouncer {
public:
    using Clock = std::chrono::steady_clock;
    struct Config {
        std::chrono::milliseconds minInterval{5000};
        double minAreaChange = 0.15;
        std::chrono::milliseconds outstandingTimeout{5000};
    };
    ResizeDebouncer() = default;
    explicit ResizeDebouncer(Config c) : cfg_(c) {}
    // Unavailable => try again later (rate limit / outstanding); InvalidArgument => bad size;
    // AlreadyExists => not different enough from the current size.
    Status admit(std::uint32_t w, std::uint32_t h, std::uint32_t curW, std::uint32_t curH,
                 Clock::time_point now, bool force);
    void sent(Clock::time_point now) { outstanding_ = true; lastSent_ = now; everSent_ = true; }
    void applied() { outstanding_ = false; }
    bool outstanding(Clock::time_point now);
private:
    Config cfg_;
    bool outstanding_ = false, everSent_ = false;
    Clock::time_point lastSent_{};
};

// ---- error mapping ----
RdpError mapFreeRdpError(std::uint32_t freerdpLastError);
const char* securityProtocolName(std::uint32_t selectedProtocol) noexcept;

}  // namespace rws::rdp
