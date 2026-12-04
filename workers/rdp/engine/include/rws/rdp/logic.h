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
    bool audioPlayback = false;
    std::uint32_t keyboardLayout = 0;
    std::uint32_t connectTimeoutMs = 15000;
    bool autoReconnect = false;              // always false: reconnect is the caller's policy
    bool externalCertificateManagement = true;  // always true: every certificate reaches our callback
    bool ignoreCertificate = false;          // always false (§32.5)
    bool operator==(const SettingsPlan&) const = default;
};
Result<SettingsPlan> buildSettingsPlan(const RdpConnectParams& params);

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
