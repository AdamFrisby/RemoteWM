// Public value types and callback interfaces of the in-house RFB engine (design §26).
#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/rfb/pixel.h"

namespace remotewm::rfb {

struct Rect {
    std::uint16_t x = 0, y = 0, w = 0, h = 0;
    bool operator==(const Rect&) const = default;
};

// A caller-owned BGRA8 framebuffer. `data` must be 4-byte aligned, `strideBytes >= width*4`
// and a multiple of 4, and stay valid until the next IFrameSink::resize() call.
struct FrameBufferView {
    std::uint8_t* data = nullptr;
    std::size_t strideBytes = 0;
};

struct CursorShape {
    std::uint16_t width = 0, height = 0, hotspotX = 0, hotspotY = 0;
    std::vector<Bgra> pixels;  // width*height, straight alpha (0x00 or 0xFF); empty = hidden cursor
};

// All methods are invoked on the engine thread (the thread calling Session::feed/tick).
class IFrameSink {
public:
    virtual ~IFrameSink() = default;
    // Framebuffer (re)allocated. Return a buffer of width x height BGRA pixels; a null
    // `data` aborts the session with ResourceExhausted.
    virtual FrameBufferView resize(std::uint16_t width, std::uint16_t height) = 0;
    virtual void damage(const Rect& rect) = 0;          // pixels in rect were updated
    virtual void frameComplete() = 0;                   // one FramebufferUpdate fully applied
    virtual void cursor(const CursorShape&) {}
    virtual void bell() {}
    virtual void serverCutText(const std::string& /*utf8*/) {}
    virtual void desktopName(const std::string& /*utf8*/) {}
};

enum class SessionState { Idle, Handshaking, Authenticating, Initialising, Running, Failed, Closed };
const char* toString(SessionState) noexcept;

// Distinct failure classes so the UI can explain precisely (design §40).
enum class FailureKind {
    None,
    ConnectFailed,
    Timeout,
    ProtocolViolation,          // malformed/hostile server data
    LimitExceeded,              // dimension/length/decompression cap hit
    UnsupportedVersion,
    UnsupportedSecurity,        // only unknown security types offered: fail closed
    InsecureTransportRefused,   // unencrypted VNC over non-loopback without trusted-tunnel policy
    AuthenticationFailed,
    AuthenticationCancelled,    // credential callback declined
    ServerIdentityRejected,     // certificate pin callback rejected the server
    TlsFailed,
    ServerRefused,              // server sent a failure reason during negotiation
    ConnectionLost,
    Unsupported,                // server used a feature we did not advertise
};
const char* toString(FailureKind) noexcept;

struct Failure {
    FailureKind kind = FailureKind::None;
    Error error;
};

// AppleDh = security type 30 (rfbproto "Diffie-Hellman Authentication", macOS Screen Sharing with a macOS
// account), AppleRsa = Apple type 33 (unpublished; see apple_auth.h). Both protect only the credentials.
enum class SecurityScheme { None, VncAuth, TlsNone, TlsVnc, TlsPlain, X509None, X509Vnc, X509Plain, Plain, AppleDh, AppleRsa };
const char* toString(SecurityScheme) noexcept;

// Security policy (design §9.4, §15.6, §26.4, §32.3). Defaults are the shipping policy.
struct SecurityPolicy {
    bool allowNone = false;            // "None": explicit developer/test mode, loopback only
    bool allowVncAuth = true;          // legacy; only over loopback or a trusted tunnel when unencrypted
    bool trustedTunnel = false;        // profile explicitly marks the path as a trusted encrypted tunnel
    bool allowVeNCrypt = true;
    bool allowAnonymousTls = false;    // TLS* subtypes: encrypted but server identity unverifiable
    bool allowNoAuthOverTls = false;   // TLSNone/X509None
    bool requireEncryption = false;    // refuse every plaintext scheme, even on loopback / trusted tunnel
    // Apple schemes (macOS Screen Sharing). They encrypt the credentials but neither the session nor the server's
    // identity is protected, so like VNC Authentication they are only used where plaintext is permitted.
    bool allowAppleDh = true;          // type 30: preferred over VNC Authentication when offered
    bool allowAppleRsa = false;        // type 33: preferred over type 30 when enabled; wire format unverified (opt-in)
};

// Hostile-input limits (design §26.10).
struct Limits {
    std::uint32_t maxDimension = 16384;
    std::uint64_t maxPixels = 16384ull * 8192ull;
    std::uint32_t maxNameLength = 4096;
    std::uint32_t maxReasonLength = 4096;
    std::uint32_t maxCutTextLength = 4u << 20;       // larger server cut text is skipped, not buffered
    std::uint32_t maxCompressedBlock = 32u << 20;    // ZRLE/Tight compressed block
    std::uint32_t maxZlibTrailingBytes = 1u << 16;   // tolerated inflate output beyond what a rect needs
    std::uint32_t maxCursorDimension = 1024;
    std::uint32_t maxRectsPerUpdate = 65535;
    std::uint32_t maxSecurityTypes = 255;
};

enum class VisibilityTier { Focused, Visible, Thumbnail, Hidden };

struct Pacing {  // minimum spacing between incremental FramebufferUpdateRequests (design §26.5)
    std::chrono::milliseconds focused{0};
    std::chrono::milliseconds visible{66};
    std::chrono::milliseconds thumbnail{500};
    std::chrono::milliseconds hiddenKeepalive{0};  // 0 = no requests while hidden
};

// Honest capability snapshot (design §9.5, §26.9): only what negotiation actually established.
struct Capabilities {
    int protocolMinor = 0;                  // 3, 7 or 8
    SecurityScheme security = SecurityScheme::None;
    bool encrypted = false;                 // transport is TLS (VeNCrypt)
    bool serverIdentityVerified = false;    // certificate accepted by the pin callback
    bool legacyPasswordAuth = false;        // VNC Authentication was used (not encryption)
    bool appleAuth = false;                 // Apple type 30/33 login with a macOS account (session itself unencrypted)
    std::string serverKeySha256;            // Apple type 33: SHA-256 of the server's RSA public key (DER), hex
    bool resize = false;                    // server sent ExtendedDesktopSize: SetDesktopSize possible
    bool desktopSizeNotify = true;          // we follow server-initiated size changes
    bool remoteCursor = false;              // server sent a Cursor pseudo-rect
    bool clipboardText = true;              // Latin-1 cut text baseline
    bool clipboardUtf8 = false;             // extended clipboard (UTF-8 text) negotiated with the server
    int jpegQualityLevel = -1;              // Tight JPEG quality level advertised (0..9); -1 = lossless only
    bool audio = false;                     // generic RFB has none
    bool files = false;                     // generic RFB has none
    std::uint16_t width = 0, height = 0;
    PixelFormat wireFormat;
    std::string desktopName;
};

// Zeroising secret holder. The caller fills it inside requestCredentials(); the engine wipes
// it as soon as the response has been computed.
class SecretBuffer {
public:
    SecretBuffer() = default;
    ~SecretBuffer() { clear(); }
    SecretBuffer(const SecretBuffer&) = delete;
    SecretBuffer& operator=(const SecretBuffer&) = delete;
    void assign(const void* data, std::size_t size);
    void clear() noexcept;
    const std::uint8_t* data() const noexcept { return bytes_.data(); }
    std::size_t size() const noexcept { return bytes_.size(); }

private:
    std::vector<std::uint8_t> bytes_;
};

struct CredentialRequest {
    SecurityScheme scheme = SecurityScheme::VncAuth;
    bool needUsername = false;       // *Plain subtypes
    bool transportEncrypted = false;
};
struct Credentials {
    std::string username;
    SecretBuffer password;
};

struct CertificateInfo {
    std::string sha256Fingerprint;   // lowercase hex of the DER leaf certificate
    std::string subject, issuer;
    std::vector<std::uint8_t> der;
    bool chainTrustedBySystem = false;  // informational only; pinning decides
    bool anonymous = false;             // anonymous TLS: no certificate at all
};

enum class TlsMode { Anonymous, X509 };
struct TlsRequest {
    TlsMode mode = TlsMode::X509;
};

// Outcome of one SetDesktopSize request (Session::requestDesktopSize / Client::requestDesktopSize).
// Every request that was put on the wire is settled exactly once while its session lives: by the
// server's ExtendedDesktopSize reply, by a resize to the requested size, by the bounded timeout
// (SessionConfig::desktopSizeTimeout) or by the session failing. Client additionally reports requests
// the session refused to send (not running, unsupported, invalid size, one already outstanding).
struct DesktopSizeOutcome {
    bool applied = false;               // the desktop now has exactly the requested size
    Status status;                      // the reason when !applied
    std::uint16_t serverStatus = 0;     // ExtendedDesktopSize status of a refusal (1 prohibited, 2 out of resources, 3 invalid layout)
    std::uint16_t requestedWidth = 0, requestedHeight = 0;
    std::uint16_t width = 0, height = 0;  // desktop size in effect once the request settled
};

class ISessionEvents {
public:
    virtual ~ISessionEvents() = default;
    virtual void stateChanged(SessionState, const Failure* /*failure, non-null when Failed*/) {}
    virtual void capabilitiesChanged(const Capabilities&) {}
    // Called only when the negotiated scheme needs a secret. Return false to cancel.
    virtual bool requestCredentials(const CredentialRequest&, Credentials&) { return false; }
    // Pinning decision for X509 subtypes (design §15.7). Default rejects: fail closed.
    virtual bool verifyServerCertificate(const CertificateInfo&) { return false; }
    // Outcome of a client SetDesktopSize request (ExtendedDesktopSize status code; 0 = ok).
    virtual void desktopResizeResult(bool /*ok*/, std::uint16_t /*status*/) {}
    // Exactly one per SetDesktopSize request, see DesktopSizeOutcome.
    virtual void desktopSizeRequestSettled(const DesktopSizeOutcome&) {}
    // The credentials were sent but the server has not finished the login for SessionConfig::approvalNotice:
    // typically macOS waiting for the person at the Mac to approve the request, or for its login window. The
    // session keeps waiting until SessionConfig::approvalTimeout. Called at most once per session.
    virtual void waitingForServerApproval(std::chrono::milliseconds /*timeout*/) {}
};

struct Stats {
    std::uint64_t bytesIn = 0, bytesOut = 0;
    std::uint64_t frames = 0, rects = 0;
    std::uint64_t rectsRaw = 0, rectsCopy = 0, rectsRre = 0, rectsHextile = 0, rectsZrle = 0, rectsTight = 0;
    std::uint64_t rectsTightJpeg = 0;       // subset of rectsTight that was JPEG-compressed (lossy)
    std::uint64_t updateRequests = 0;
};

namespace encoding {
inline constexpr std::int32_t Raw = 0, CopyRect = 1, RRE = 2, Hextile = 5, Tight = 7, ZRLE = 16;
inline constexpr std::int32_t Cursor = -239, DesktopSize = -223, LastRect = -224, ExtendedDesktopSize = -308;
// Pseudo-encodings for server-pushed updates (docs/performance/latency.md): no request round trip per frame.
inline constexpr std::int32_t Fence = -312, ContinuousUpdates = -313;
inline constexpr std::int32_t ExtendedClipboard = static_cast<std::int32_t>(0xC0A1E5CEu);
// Tight JPEG quality levels 0 (worst) .. 9 (best). Only ever advertised when the engine can decode JPEG.
inline constexpr std::int32_t JpegQualityLevel0 = -32, JpegQualityLevel9 = -23;
}  // namespace encoding

}  // namespace remotewm::rfb
