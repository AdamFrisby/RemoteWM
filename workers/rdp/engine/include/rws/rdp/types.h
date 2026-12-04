// Plain data types of the RDP engine (design §25). Qt-free, FreeRDP-free.
#pragma once
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "rws/base/result.h"

namespace rws::rdp {

// Hard limits applied to hostile remote input (§32.5).
inline constexpr std::uint32_t kMinDesktopDim = 200;
inline constexpr std::uint32_t kMaxDesktopDim = 8192;
inline constexpr std::size_t kDefaultClipboardCapBytes = 4u * 1024u * 1024u;
inline constexpr std::uint32_t kMaxPointerDim = 384;

// Zeroised-on-destruction, move-only secret buffer. Never log its contents.
class SecureString {
public:
    SecureString() = default;
    explicit SecureString(std::string_view s) : buf_(s.begin(), s.end()) {}
    SecureString(const SecureString&) = delete;
    SecureString& operator=(const SecureString&) = delete;
    SecureString(SecureString&& o) noexcept : buf_(std::move(o.buf_)) { o.wipe(); }
    SecureString& operator=(SecureString&& o) noexcept {
        if (this != &o) { wipe(); buf_ = std::move(o.buf_); o.wipe(); }
        return *this;
    }
    ~SecureString() { wipe(); }
    void wipe() noexcept {
        if (!buf_.empty()) {
            volatile char* p = buf_.data();
            for (std::size_t i = 0; i < buf_.size(); ++i) p[i] = 0;
        }
        buf_.clear();
    }
    const char* data() const noexcept { return buf_.data(); }
    std::size_t size() const noexcept { return buf_.size(); }
    bool empty() const noexcept { return buf_.empty(); }

private:
    std::vector<char> buf_;
};

enum class SecurityPolicy {
    NlaRequired,  // CredSSP/NLA only (default)
    NlaOrTls,     // negotiate, NLA preferred, TLS allowed
    TlsOnly,      // TLS without NLA (server-side logon screen)
    // Standard RDP security (RC4) is never offered.
};

struct RdpConnectParams {
    std::string host;
    std::uint16_t port = 3389;
    std::string username;
    std::string domain;
    std::uint32_t width = 1920;
    std::uint32_t height = 1080;
    std::uint32_t scalePercent = 100;  // desktop scale factor 100..500
    SecurityPolicy security = SecurityPolicy::NlaRequired;
    std::uint32_t colorDepth = 32;     // only 32 is supported
    bool gfx = true;                   // RDPGFX pipeline (software decode)
    bool gfxH264 = false;              // only honoured if the FreeRDP build can decode it
    bool remoteFx = true;
    bool nsCodec = true;
    bool dynamicResolution = true;     // Display Control channel
    bool clipboardText = true;
    bool audioPlayback = false;        // not implemented: capability stays false
    bool multiMonitor = false;         // not implemented: start() fails with Unsupported
    std::string pinnedCertSha256;      // hex, ':' optional; empty = trust-on-first-use via callback
    std::string gatewayHost;           // non-empty => Unsupported (RDP Gateway deferred, §15.5)
    std::uint32_t keyboardLayout = 0;  // 0 = FreeRDP default
    std::uint32_t connectTimeoutMs = 15000;
    std::size_t clipboardCapBytes = kDefaultClipboardCapBytes;
    bool quietFreeRdpLog = true;       // WLog root level WARN instead of INFO
};

struct Rect {
    std::int32_t x = 0, y = 0, w = 0, h = 0;
    bool operator==(const Rect&) const = default;
};

enum class ConnectionState { Idle, Connecting, Connected, Disconnecting, Disconnected };
const char* toString(ConnectionState) noexcept;

// Finer-grained failure class than ErrorCode, for diagnostics/UI.
enum class RdpErrorKind { None, Authentication, Network, Identity, Licence, Security, Timeout,
                          ServerDisconnect, Cancelled, AccessDenied, Other };
const char* toString(RdpErrorKind) noexcept;

struct RdpError {
    Error error;
    RdpErrorKind kind = RdpErrorKind::Other;
    std::uint32_t freerdpCode = 0;
};

enum class AuthReason { Nla, Tls, Rdp, Other };
struct CredentialRequest {
    AuthReason reason = AuthReason::Nla;
    std::string usernameHint;
    std::string domainHint;
};
struct Credentials {
    std::string username;
    std::string domain;
    SecureString password;  // wiped by the engine right after handing it to FreeRDP
};

enum class PinStatus { NoPin, Match, Mismatch };
struct CertificateInfo {
    std::string host;
    std::uint16_t port = 0;
    std::string commonName, subject, issuer;
    std::string fingerprintSha256;  // lowercase hex, no separators
    PinStatus pin = PinStatus::NoPin;
};
enum class CertDecision { Reject, AcceptOnce };  // persistence of a pin is the host's job

struct PointerShape {
    std::uint32_t width = 0, height = 0, hotX = 0, hotY = 0;
    std::vector<std::uint8_t> bgra;  // width*height*4, straight alpha
};
enum class PointerMode { Shape, Hidden, SystemDefault };

struct RdpCapabilities {
    std::string freerdpVersion;
    std::string securityProtocol;  // "nla", "nla-ext", "tls", "rdp"
    std::uint32_t desktopWidth = 0, desktopHeight = 0, colorDepth = 0;
    bool gfxPipeline = false;        // rdpgfx channel actually connected
    bool dynamicResolution = false;  // disp channel connected and caps received
    std::uint32_t dispMaxMonitors = 0;
    std::uint64_t dispMaxMonitorArea = 0;
    bool multiMonitor = false;       // always false in this build (§25.5 stub)
    bool suppressOutput = false;
    bool clipboardText = false;      // cliprdr channel ready
    bool audioPlayback = false;      // always false in this build (§25.8 not implemented)
    bool unicodeInput = false;
    bool relativeMouse = false;
    bool horizontalWheel = false;
    bool extendedMouseButtons = false;
};

struct RdpMetrics {
    std::uint64_t frames = 0;
    std::uint64_t damageRects = 0;
    std::uint64_t damagePixels = 0;
    std::uint64_t droppedRects = 0;  // rejected by bounds checks
    std::optional<std::uint64_t> bytesIn, bytesOut;
    std::optional<std::uint32_t> rttMs;  // not available from FreeRDP 3 public API: always nullopt
};

enum class MouseButton { Left, Right, Middle, X1, X2 };

struct MonitorRequest {
    Rect rect;
    bool primary = false;
    std::uint32_t scalePercent = 100;
};

}  // namespace rws::rdp
