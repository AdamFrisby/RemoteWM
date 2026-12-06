// Plain data types of the RDP engine (design §25). Qt-free, FreeRDP-free.
#pragma once
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"

namespace remotewm::rdp {

// Hard limits applied to hostile remote input (§32.5).
inline constexpr std::uint32_t kMinDesktopDim = 200;
inline constexpr std::uint32_t kMaxDesktopDim = 8192;
inline constexpr std::size_t kDefaultClipboardCapBytes = 4u * 1024u * 1024u;
inline constexpr std::uint32_t kMaxPointerDim = 384;
inline constexpr std::size_t kMaxMonitors = 16;
inline constexpr std::uint64_t kMaxClipboardImagePixels = 16u * 1024u * 1024u;  // decoded image cap
inline constexpr std::size_t kMaxClipboardImageBytes = 32u * 1024u * 1024u;     // encoded PNG / DIB cap

// Zeroised-on-destruction, move-only secret buffer. Never log its contents.
class SecureString {
public:
    SecureString() = default;
    explicit SecureString(std::string_view s) : buf_(s.begin(), s.end()) {}
    SecureString(const SecureString&) = delete;
    SecureString& operator=(const SecureString&) = delete;
    SecureString(SecureString&& o) noexcept : buf_(std::move(o.buf_)) { o.wipe(); }
    SecureString& operator=(SecureString&& o) noexcept {
        if (this != &o) {
            wipe();
            buf_ = std::move(o.buf_);
            o.wipe();
        }
        return *this;
    }
    ~SecureString() { wipe(); }
    void wipe() noexcept {
        if (!buf_.empty()) {
            volatile char* p = buf_.data();
            for (std::size_t i = 0; i < buf_.size(); ++i)
                p[i] = 0;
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

struct Rect {
    std::int32_t x = 0, y = 0, w = 0, h = 0;
    bool operator==(const Rect&) const = default;
};

// One requested remote monitor (§25.5). Rects are in a common virtual-desktop coordinate space
// with any origin; the engine normalises so the primary monitor is at 0,0.
struct MonitorRequest {
    Rect rect;
    bool primary = false;
    std::uint32_t scalePercent = 100;
    bool operator==(const MonitorRequest&) const = default;
};

// RDP Gateway (UC-110, §15.5). Enabled when host is non-empty. The gateway secret is requested
// through onCredentials(AuthReason::Gateway) and its certificate is checked against ITS OWN pin.
struct GatewayParams {
    std::string host;
    std::uint16_t port = 443;
    std::string username, domain;
    std::string pinnedCertSha256;  // hex; empty = trust-on-first-use via onCertificate(gateway=true)
    bool operator==(const GatewayParams&) const = default;
};

// Drive redirection of ONE explicit directory (§16.6). Off unless enabled.
struct DriveRedirection {
    bool enabled = false;
    std::string path;               // absolute, existing directory
    std::string name = "RemoteWM";  // label shown remotely: 1..8 chars [A-Za-z0-9_-]
    bool readOnly = true;           // every create/write/delete/rename IRP is refused by the engine
    bool operator==(const DriveRedirection&) const = default;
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
    std::uint32_t colorDepth = 32;  // only 32 is supported
    bool gfx = true;                // RDPGFX pipeline (software decode)
    bool gfxH264 = false;           // AVC420 + AVC444(v2) caps; set it only when h264Support().available()
    bool remoteFx = true;
    bool nsCodec = true;
    bool dynamicResolution = true;         // Display Control channel
    bool clipboardText = true;             // cliprdr channel (text, HTML and images share it)
    bool audioPlayback = false;            // rdpsnd; needs an IAudioSink given to the engine
    std::vector<MonitorRequest> monitors;  // 0/1 entries = single monitor of width x height
    std::string pinnedCertSha256;          // hex, ':' optional; empty = trust-on-first-use via callback
    GatewayParams gateway;
    DriveRedirection drive;
    std::uint32_t keyboardLayout = 0;  // 0 = FreeRDP default
    std::uint32_t connectTimeoutMs = 15000;
    std::size_t clipboardCapBytes = kDefaultClipboardCapBytes;
    std::size_t clipboardImageCapBytes = kMaxClipboardImageBytes;  // encoded PNG, both directions
    bool quietFreeRdpLog = true;                                   // WLog root level WARN instead of INFO
    // RemoteApp (RAIL, ADR 0011): the session is a RemoteApp session (no shell, windows reported through
    // RdpCallbacks::onRailWindows). The optional initial program is executed right after the RAIL handshake; its
    // result decides whether the server really serves RemoteApps (Refused otherwise).
    bool remoteApp = false;
    std::string railInitialProgram, railInitialWorkingDir, railInitialArguments;
    std::uint32_t railHandshakeTimeoutMs = 30000;  // no RAIL handshake by then => Refused
};

enum class ConnectionState { Idle, Connecting, Connected, Disconnecting, Disconnected };
const char* toString(ConnectionState) noexcept;

// Finer-grained failure class than ErrorCode, for diagnostics/UI.
// Capability: the server refused this client's capabilities (e.g. it requires H.264 graphics). Retrying with the
// same build/profile cannot succeed, so it is reported as non-retryable.
enum class RdpErrorKind {
    None,
    Authentication,
    Network,
    Identity,
    Licence,
    Security,
    Timeout,
    ServerDisconnect,
    Cancelled,
    AccessDenied,
    Capability,
    Other
};
const char* toString(RdpErrorKind) noexcept;

struct RdpError {
    Error error;
    RdpErrorKind kind = RdpErrorKind::Other;
    std::uint32_t freerdpCode = 0;
};

enum class AuthReason { Nla, Tls, Rdp, Gateway, Other };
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
    bool gateway = false;  // certificate of the RDP Gateway (checked against GatewayParams::pinnedCertSha256)
};
enum class CertDecision { Reject, AcceptOnce };  // persistence of a pin is the host's job

struct PointerShape {
    std::uint32_t width = 0, height = 0, hotX = 0, hotY = 0;
    std::vector<std::uint8_t> bgra;  // width*height*4, straight alpha
};
enum class PointerMode { Shape, Hidden, SystemDefault };

// Can the linked FreeRDP decode RDPGFX H.264 (AVC420/AVC444)? `built`: FreeRDP was compiled with WITH_GFX_H264
// (from freerdp_get_build_config()); `decoder`: an H.264 decoder context could be created at runtime (for
// OpenH264 loaded at runtime this means libopenh264 was found). Advertising AVC without a decoder would make the
// server send frames nobody can decode, so both are required.
struct H264Support {
    bool built = false;
    bool decoder = false;
    std::string detail;  // human readable, e.g. "WITH_GFX_H264=OFF" or "OpenH264 decoder available"
    bool available() const noexcept { return built && decoder; }
};

struct RdpCapabilities {
    std::string freerdpVersion;
    std::string securityProtocol;  // "nla", "nla-ext", "tls", "rdp"
    std::uint32_t desktopWidth = 0, desktopHeight = 0, colorDepth = 0;
    bool gfxPipeline = false;        // rdpgfx channel actually connected
    bool dynamicResolution = false;  // disp channel connected and caps received
    std::uint32_t dispMaxMonitors = 0;
    std::uint64_t dispMaxMonitorArea = 0;
    bool multiMonitor = false;  // server accepted a >1 monitor layout, or disp allows >1 monitors
    bool suppressOutput = false;
    bool clipboardText = false;     // cliprdr channel ready
    bool clipboardHtml = false;     // cliprdr ready ("HTML Format" is a registered format)
    bool clipboardImages = false;   // cliprdr ready and the PNG codec is built in
    bool clipboardFiles = false;    // cliprdr ready and the server streams files (CB_STREAM_FILECLIP_ENABLED)
    bool audioPlayback = false;     // rdpsnd negotiated: the server announced its audio formats
    bool driveRedirection = false;  // rdpdr channel connected with our drive registered
    bool driveReadOnly = false;
    bool gateway = false;  // connected through an RDP Gateway
    bool unicodeInput = false;
    bool relativeMouse = false;
    bool horizontalWheel = false;
    bool extendedMouseButtons = false;
    bool remoteApp = false;  // RAIL handshake done: windows arrive as RAIL window orders
    bool gfxH264 = false;    // AVC420/AVC444 were advertised in the RDPGFX capabilities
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

// Layout in effect on the single desktop surface (§25.5).
struct MonitorLayout {
    std::vector<MonitorRequest> monitors;  // primary at 0,0
    std::uint32_t desktopWidth = 0, desktopHeight = 0;
    bool matchesRequest = false;    // desktop size == bounding box of the last requested layout
    std::uint32_t maxMonitors = 0;  // Display Control limit (0 = channel absent)
    bool operator==(const MonitorLayout&) const = default;
};

// Outcome of a requestResize / requestMonitorLayout that was actually sent (§25.4).
struct DisplayRequestResult {
    bool applied = false;
    Status status;                        // Timeout when the server never resized
    std::uint32_t width = 0, height = 0;  // desktop size when the request settled
};

// ---- clipboard (§16.5, §25.7) ----
enum class ClipFormat { Text, Html, Png };  // UTF-8 text, UTF-8 HTML fragment, PNG image
struct ClipFormatSet {
    bool text = false, html = false, image = false;
    bool any() const { return text || html || image; }
    bool has(ClipFormat f) const { return f == ClipFormat::Text ? text : f == ClipFormat::Html ? html : image; }
    bool operator==(const ClipFormatSet&) const = default;
};

// ---- audio (§17.2, §25.8) ----
struct AudioFormat {
    std::uint32_t sampleRate = 0;
    std::uint16_t channels = 0;
    std::uint16_t bitsPerSample = 0;  // always 16 (signed little endian) when delivered by the engine
    bool valid() const {
        return sampleRate >= 8000 && sampleRate <= 192000 && channels >= 1 && channels <= 8 && bitsPerSample == 16;
    }
    std::uint32_t bytesPerFrame() const { return static_cast<std::uint32_t>(channels) * (bitsPerSample / 8u); }
    bool operator==(const AudioFormat&) const = default;
};

}  // namespace remotewm::rdp
