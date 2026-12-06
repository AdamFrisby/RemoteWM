// RFB client state machine and decoders, written from RFC 6143 and the community
// rfbproto specification (Tight, VeNCrypt, ExtendedDesktopSize). No third-party VNC code.
#include "remotewm/rfb/session.h"

#include <zlib.h>
#ifdef REMOTEWM_RFB_HAVE_TURBOJPEG
#include <turbojpeg.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "remotewm/base/log.h"
#include "remotewm/rfb/apple_auth.h"
#include "remotewm/rfb/des.h"

namespace remotewm::rfb {
namespace {

struct Reader {
    const std::uint8_t* p;
    std::size_t n;
    std::size_t pos = 0;
    bool have(std::size_t k) const noexcept { return n - pos >= k; }
    std::size_t avail() const noexcept { return n - pos; }
    std::uint8_t u8() noexcept { return p[pos++]; }
    std::uint16_t u16() noexcept {
        const auto v = static_cast<std::uint16_t>((p[pos] << 8) | p[pos + 1]);
        pos += 2;
        return v;
    }
    std::uint32_t u32() noexcept {
        const std::uint32_t v = (static_cast<std::uint32_t>(p[pos]) << 24) |
                                (static_cast<std::uint32_t>(p[pos + 1]) << 16) |
                                (static_cast<std::uint32_t>(p[pos + 2]) << 8) | p[pos + 3];
        pos += 4;
        return v;
    }
    const std::uint8_t* take(std::size_t k) noexcept {
        const std::uint8_t* q = p + pos;
        pos += k;
        return q;
    }
};

// Persistent inflate stream with pull-style bounded reads: we only ever inflate as many
// bytes as the rectangle needs, so a decompression bomb cannot allocate (design §26.10).
class Inflater {
public:
    Inflater() = default;
    ~Inflater() { reset(); }
    Inflater(const Inflater&) = delete;
    Inflater& operator=(const Inflater&) = delete;
    void reset() {
        if (init_)
            inflateEnd(&z_);
        init_ = false;
    }
    bool setInput(const std::uint8_t* data, std::size_t size) {
        if (!init_) {
            std::memset(&z_, 0, sizeof(z_));
            if (inflateInit(&z_) != Z_OK)
                return false;
            init_ = true;
        }
        z_.next_in = const_cast<Bytef*>(data);
        z_.avail_in = static_cast<uInt>(size);
        return true;
    }
    bool read(std::uint8_t* out, std::size_t n) {
        z_.next_out = out;
        z_.avail_out = static_cast<uInt>(n);
        while (z_.avail_out > 0) {
            const uInt beforeIn = z_.avail_in, beforeOut = z_.avail_out;
            const int rc = inflate(&z_, Z_SYNC_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR)
                return false;
            if (z_.avail_out == 0)
                break;
            if (rc == Z_STREAM_END)
                return false;
            if (z_.avail_in == beforeIn && z_.avail_out == beforeOut)
                return false;  // starved
        }
        return true;
    }
    // Consume leftover input so the stream stays in sync; refuse excessive trailing output.
    bool drain(std::size_t maxTrailing) {
        std::uint8_t junk[1024];
        std::size_t total = 0;
        while (z_.avail_in > 0) {
            z_.next_out = junk;
            z_.avail_out = sizeof(junk);
            const uInt beforeIn = z_.avail_in;
            const int rc = inflate(&z_, Z_SYNC_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR)
                return false;
            total += sizeof(junk) - z_.avail_out;
            if (total > maxTrailing)
                return false;
            if (rc == Z_STREAM_END)
                break;
            if (z_.avail_in == beforeIn && z_.avail_out == sizeof(junk))
                return false;
        }
        return true;
    }

private:
    z_stream z_{};
    bool init_ = false;
};

std::string sanitise(const std::uint8_t* p, std::size_t n) {
    std::string s;
    s.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
        s.push_back((p[i] >= 0x20 && p[i] < 0x7F) ? static_cast<char>(p[i]) : '?');
    return s;
}

bool isUtf8(const std::uint8_t* p, std::size_t n) {
    std::size_t i = 0;
    while (i < n) {
        const std::uint8_t c = p[i];
        std::size_t extra = 0;
        if (c < 0x80)
            extra = 0;
        else if ((c & 0xE0) == 0xC0 && c >= 0xC2)
            extra = 1;
        else if ((c & 0xF0) == 0xE0)
            extra = 2;
        else if ((c & 0xF8) == 0xF0 && c <= 0xF4)
            extra = 3;
        else
            return false;
        for (std::size_t k = 1; k <= extra; ++k)
            if (i + k >= n || (p[i + k] & 0xC0) != 0x80)
                return false;
        i += extra + 1;
    }
    return true;
}

// Extended clipboard flags (community rfbproto, "Extended Clipboard Pseudo-Encoding").
[[maybe_unused]] constexpr std::uint32_t kClipText = 1u << 0, kClipFormatMask = 0xFFFFu, kClipCaps = 1u << 24,
                                         kClipRequest = 1u << 25, kClipPeek = 1u << 26, kClipNotify = 1u << 27,
                                         kClipProvide = 1u << 28;

// One zlib stream per message, sync-flushed (what TigerVNC writes and expects).
bool deflateOnce(const std::vector<std::uint8_t>& in, std::vector<std::uint8_t>& out) {
    z_stream z{};
    if (deflateInit(&z, Z_DEFAULT_COMPRESSION) != Z_OK)
        return false;
    out.resize(deflateBound(&z, static_cast<uLong>(in.size())) + 64);
    z.next_in = const_cast<Bytef*>(in.data());
    z.avail_in = static_cast<uInt>(in.size());
    z.next_out = out.data();
    z.avail_out = static_cast<uInt>(out.size());
    const int rc = deflate(&z, Z_SYNC_FLUSH);
    const bool ok = rc == Z_OK && z.avail_in == 0;
    out.resize(out.size() - z.avail_out);
    deflateEnd(&z);
    return ok;
}

constexpr std::uint32_t kVeNCryptPlain = 256, kTlsNone = 257, kTlsVnc = 258, kTlsPlain = 259, kX509None = 260,
                        kX509Vnc = 261, kX509Plain = 262;

}  // namespace

struct Session::Impl {
    Inflater zrle;
    std::array<Inflater, 4> tight;
    std::vector<std::uint8_t> scratch;
#ifdef REMOTEWM_RFB_HAVE_TURBOJPEG
    tjhandle jpeg = nullptr;
    ~Impl() {
        if (jpeg)
            tjDestroy(jpeg);
    }
#endif
};

bool jpegAvailable() noexcept {
#ifdef REMOTEWM_RFB_HAVE_TURBOJPEG
    return true;
#else
    return false;
#endif
}

const char* toString(SessionState s) noexcept {
    switch (s) {
        case SessionState::Idle:
            return "idle";
        case SessionState::Handshaking:
            return "handshaking";
        case SessionState::Authenticating:
            return "authenticating";
        case SessionState::Initialising:
            return "initialising";
        case SessionState::Running:
            return "running";
        case SessionState::Failed:
            return "failed";
        case SessionState::Closed:
            return "closed";
    }
    return "?";
}

const char* toString(FailureKind k) noexcept {
    switch (k) {
        case FailureKind::None:
            return "none";
        case FailureKind::ConnectFailed:
            return "connect_failed";
        case FailureKind::Timeout:
            return "timeout";
        case FailureKind::ProtocolViolation:
            return "protocol_violation";
        case FailureKind::LimitExceeded:
            return "limit_exceeded";
        case FailureKind::UnsupportedVersion:
            return "unsupported_version";
        case FailureKind::UnsupportedSecurity:
            return "unsupported_security";
        case FailureKind::InsecureTransportRefused:
            return "insecure_transport_refused";
        case FailureKind::AuthenticationFailed:
            return "authentication_failed";
        case FailureKind::AuthenticationCancelled:
            return "authentication_cancelled";
        case FailureKind::ServerIdentityRejected:
            return "server_identity_rejected";
        case FailureKind::TlsFailed:
            return "tls_failed";
        case FailureKind::ServerRefused:
            return "server_refused";
        case FailureKind::ConnectionLost:
            return "connection_lost";
        case FailureKind::Unsupported:
            return "unsupported";
    }
    return "?";
}

const char* toString(SecurityScheme s) noexcept {
    switch (s) {
        case SecurityScheme::None:
            return "none";
        case SecurityScheme::VncAuth:
            return "vnc-auth";
        case SecurityScheme::TlsNone:
            return "vencrypt-tls-none";
        case SecurityScheme::TlsVnc:
            return "vencrypt-tls-vnc";
        case SecurityScheme::TlsPlain:
            return "vencrypt-tls-plain";
        case SecurityScheme::X509None:
            return "vencrypt-x509-none";
        case SecurityScheme::X509Vnc:
            return "vencrypt-x509-vnc";
        case SecurityScheme::X509Plain:
            return "vencrypt-x509-plain";
        case SecurityScheme::Plain:
            return "vencrypt-plain";
        case SecurityScheme::AppleDh:
            return "apple-dh";
        case SecurityScheme::AppleRsa:
            return "apple-rsa";
    }
    return "?";
}

void SecretBuffer::assign(const void* data, std::size_t size) {
    clear();
    const auto* p = static_cast<const std::uint8_t*>(data);
    bytes_.assign(p, p + size);
}
void SecretBuffer::clear() noexcept {
    if (!bytes_.empty())
        secureZero(bytes_.data(), bytes_.size());
    bytes_.clear();
}

std::vector<std::int32_t> defaultEncodings() {
    using namespace encoding;
    return {Tight,
            ZRLE,
            Hextile,
            RRE,
            CopyRect,
            Raw,
            Cursor,
            DesktopSize,
            LastRect,
            ExtendedDesktopSize,
            ExtendedClipboard,
            ContinuousUpdates,
            Fence};
}

std::string latin1ToUtf8(std::span<const std::uint8_t> in) {
    std::string out;
    out.reserve(in.size());
    for (std::uint8_t c : in) {
        if (c < 0x80)
            out.push_back(static_cast<char>(c));
        else {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

std::string utf8ToLatin1(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<std::uint8_t>(s[i]);
        std::uint32_t cp = '?';
        std::size_t len = 1;
        if (c < 0x80)
            cp = c;
        else if ((c & 0xE0) == 0xC0)
            len = 2;
        else if ((c & 0xF0) == 0xE0)
            len = 3;
        else if ((c & 0xF8) == 0xF0)
            len = 4;
        if (len > 1) {
            if (i + len > s.size())
                len = 1;
            else if (len == 2 && (static_cast<std::uint8_t>(s[i + 1]) & 0xC0) == 0x80)
                cp = (static_cast<std::uint32_t>(c & 0x1F) << 6) | (static_cast<std::uint8_t>(s[i + 1]) & 0x3F);
            else {
                bool ok = true;
                for (std::size_t k = 1; k < len; ++k)
                    ok = ok && (static_cast<std::uint8_t>(s[i + k]) & 0xC0) == 0x80;
                if (!ok)
                    len = 1;
                cp = 0x100;  // not representable
            }
        }
        out.push_back(cp < 0x100 ? static_cast<char>(cp) : '?');
        i += len;
    }
    return out;
}

Session::Session(SessionConfig config, IFrameSink& sink, ISessionEvents& events)
    : cfg_(std::move(config)), sink_(sink), events_(events), impl_(std::make_unique<Impl>()) {
    tier_ = cfg_.initialTier;
    auto isQuality = [](std::int32_t e) {
        return e >= encoding::JpegQualityLevel0 && e <= encoding::JpegQualityLevel9;
    };
    if (cfg_.encodings.empty()) {
        cfg_.encodings = defaultEncodings();
        if (jpegAvailable() && cfg_.jpegQuality >= 0)
            cfg_.encodings.push_back(encoding::JpegQualityLevel0 + std::min(cfg_.jpegQuality, 9));
    } else if (!jpegAvailable()) {
        std::erase_if(cfg_.encodings, isQuality);
    }
    const bool tight = std::find(cfg_.encodings.begin(), cfg_.encodings.end(), encoding::Tight) != cfg_.encodings.end();
    for (std::int32_t e : cfg_.encodings) {
        if (e == encoding::ExtendedClipboard)
            extClipAdvertised_ = true;
        if (e == encoding::Fence)
            fenceAdvertised_ = true;
        if (e == encoding::ContinuousUpdates)
            cuAdvertised_ = true;
        if (isQuality(e) && tight) {
            jpegAdvertised_ = true;
            caps_.jpegQualityLevel = e - encoding::JpegQualityLevel0;
        }
    }
}

void Session::wipePendingClipboard() noexcept {
    if (!clipPending_.empty())
        secureZero(clipPending_.data(), clipPending_.size());
    clipPending_.clear();
    clipPendingValid_ = false;
}

Session::~Session() {
    // Unsent output may hold a VeNCrypt Plain password; never leave it in freed memory.
    if (!out_.empty())
        secureZero(out_.data(), out_.size());
    wipePendingClipboard();
}

void Session::put16(std::uint16_t v) {
    out_.push_back(static_cast<std::uint8_t>(v >> 8));
    out_.push_back(static_cast<std::uint8_t>(v));
}
void Session::put32(std::uint32_t v) {
    put16(static_cast<std::uint16_t>(v >> 16));
    put16(static_cast<std::uint16_t>(v));
}
void Session::putBytes(const void* p, std::size_t n) {
    const auto* b = static_cast<const std::uint8_t*>(p);
    out_.insert(out_.end(), b, b + n);
}

void Session::setState(SessionState s) {
    if (state_ == s)
        return;
    state_ = s;
    events_.stateChanged(s, s == SessionState::Failed ? &failure_ : nullptr);
}

Session::Step Session::failWith(FailureKind kind, ErrorCode code, std::string message) {
    if (phase_ == Phase::Dead)
        return Step::Fail;
    phase_ = Phase::Dead;
    failure_ = Failure{kind, Error{code, std::move(message)}};
    log::warn("rfb", "session.failed", {{"kind", toString(kind)}, {"message", failure_.error.message}});
    if (resizePending_)
        settleResize(false, fail(ErrorCode::Unavailable, "session ended before the server answered SetDesktopSize"), 0);
    setState(SessionState::Failed);
    return Step::Fail;
}

void Session::start(Clock::time_point now, bool peerIsLoopback, bool transportAlreadyEncrypted) {
    loopback_ = peerIsLoopback;
    encrypted_ = transportAlreadyEncrypted;
    caps_.encrypted = encrypted_;
    startedAt_ = now;
    phase_ = Phase::Version;
    setState(SessionState::Handshaking);
}

void Session::transportClosed(std::string_view reason) {
    if (phase_ == Phase::Dead)
        return;
    failWith(FailureKind::ConnectionLost, ErrorCode::Unavailable, std::string(reason));
}

std::optional<TlsRequest> Session::takeTlsRequest() {
    auto r = tlsRequest_;
    tlsRequest_.reset();
    return r;
}

void Session::tlsFailed(std::string_view reason) {
    failWith(FailureKind::TlsFailed, ErrorCode::ProtocolError, std::string(reason));
}

Status Session::feed(std::span<const std::uint8_t> data, Clock::time_point now) {
    lastNow_ = now;
    if (phase_ == Phase::Dead)
        return std::unexpected(failure_.error);
    if (phase_ == Phase::Idle)
        return fail(ErrorCode::InvalidArgument, "session not started");
    stats_.bytesIn += data.size();
    in_.insert(in_.end(), data.begin(), data.end());
    for (;;) {
        const Step s = step(now);
        if (s == Step::Fail) {
            in_.clear();
            rpos_ = 0;
            return std::unexpected(failure_.error);
        }
        if (s == Step::NeedMore)
            break;
    }
    if (rpos_ == in_.size()) {
        in_.clear();
        rpos_ = 0;
    } else if (rpos_ > (1u << 16)) {
        in_.erase(in_.begin(), in_.begin() + static_cast<std::ptrdiff_t>(rpos_));
        rpos_ = 0;
    }
    return {};
}

Session::Step Session::step(Clock::time_point now) {
    if (skip_ > 0) {
        const std::size_t avail = in_.size() - rpos_;
        if (avail == 0)
            return Step::NeedMore;
        const std::size_t k = static_cast<std::size_t>(std::min<std::uint64_t>(avail, skip_));
        rpos_ += k;
        skip_ -= k;
        return Step::Progress;
    }
    switch (phase_) {
        case Phase::Version:
            return stepVersion();
        case Phase::SecurityTypes:
            return stepSecurityTypes();
        case Phase::SecurityType33:
            return stepSecurityType33();
        case Phase::FailReason:
            return stepFailReason();
        case Phase::VncChallenge:
            return stepVncChallenge();
        case Phase::VeNCryptVersion:
            return stepVeNCryptVersion();
        case Phase::VeNCryptAck:
            return stepVeNCryptAck();
        case Phase::VeNCryptSubtypes:
            return stepVeNCryptSubtypes();
        case Phase::VeNCryptSubAck:
            return stepVeNCryptSubAck();
        case Phase::AppleDhParams:
            return stepAppleDhParams();
        case Phase::AppleRsaKey:
            return stepAppleRsaKey();
        case Phase::AppleRsaAck:
            return stepAppleRsaAck();
        case Phase::WaitTls:
            if (in_.size() - rpos_ > 0)
                return failWith(FailureKind::ProtocolViolation, ErrorCode::ProtocolError,
                                "plaintext data before TLS handshake");
            return Step::NeedMore;
        case Phase::SecurityResult:
            return stepSecurityResult();
        case Phase::ServerInit:
            return stepServerInit(now);
        case Phase::Running:
            switch (sub_) {
                case Sub::Message:
                    return stepMessage();
                case Sub::RectHeader:
                    return stepRectHeader(now);
                case Sub::RectBody:
                    return stepRectBody(now);
                case Sub::ExtDesktopSize:
                    return stepExtDesktopSize(now);
                case Sub::CursorBody:
                    return stepCursor(now);
            }
            return Step::Fail;
        case Phase::Idle:
        case Phase::Dead:
            return Step::Fail;
    }
    return Step::Fail;
}

#define REMOTEWM_READER()                      \
    Reader r {                                 \
        in_.data() + rpos_, in_.size() - rpos_ \
    }
#define REMOTEWM_NEED(k)           \
    do {                           \
        if (!r.have(k))            \
            return Step::NeedMore; \
    } while (0)
#define REMOTEWM_PROTO(msg) failWith(FailureKind::ProtocolViolation, ErrorCode::ProtocolError, msg)

// ---------------------------------------------------------------- handshake

Session::Step Session::stepVersion() {
    REMOTEWM_READER();
    REMOTEWM_NEED(12);
    const std::uint8_t* v = r.take(12);
    auto digit = [](std::uint8_t c) { return c >= '0' && c <= '9'; };
    if (std::memcmp(v, "RFB ", 4) != 0 || v[7] != '.' || v[11] != '\n' || !digit(v[4]) || !digit(v[5]) ||
        !digit(v[6]) || !digit(v[8]) || !digit(v[9]) || !digit(v[10]))
        return failWith(FailureKind::UnsupportedVersion, ErrorCode::ProtocolError, "not an RFB server greeting");
    const int major = (v[4] - '0') * 100 + (v[5] - '0') * 10 + (v[6] - '0');
    const int minor = (v[8] - '0') * 100 + (v[9] - '0') * 10 + (v[10] - '0');
    if (major == 3 && minor >= 8)
        minor_ = 8;
    else if (major == 3 && minor == 7)
        minor_ = 7;
    else if (major == 3 && minor >= 3)
        minor_ = 3;
    else if (major > 3 && major < 10)
        minor_ = 8;
    else
        return failWith(FailureKind::UnsupportedVersion, ErrorCode::Unsupported,
                        "unsupported RFB version " + sanitise(v + 4, 7));
    char reply[13];
    std::snprintf(reply, sizeof(reply), "RFB 003.%03d\n", minor_);
    putBytes(reply, 12);
    caps_.protocolMinor = minor_;
    phase_ = minor_ == 3 ? Phase::SecurityType33 : Phase::SecurityTypes;
    rpos_ += r.pos;
    return Step::Progress;
}

bool Session::plaintextAllowed() const noexcept {
    if (encrypted_)
        return true;
    return !cfg_.policy.requireEncryption && (loopback_ || cfg_.policy.trustedTunnel);
}

Session::Step Session::stepSecurityTypes() {
    REMOTEWM_READER();
    REMOTEWM_NEED(1);
    const std::size_t n = r.u8();
    if (n == 0) {
        pendingFailKind_ = FailureKind::ServerRefused;
        phase_ = Phase::FailReason;
        rpos_ += r.pos;
        return Step::Progress;
    }
    if (n > cfg_.limits.maxSecurityTypes)
        return failWith(FailureKind::LimitExceeded, ErrorCode::ResourceExhausted, "too many security types");
    REMOTEWM_NEED(n);
    const std::uint8_t* types = r.take(n);
    rpos_ += r.pos;
    bool has19 = false, has2 = false, has1 = false, has30 = false, has33 = false;
    for (std::size_t i = 0; i < n; ++i) {
        has19 = has19 || types[i] == 19;
        has2 = has2 || types[i] == 2;
        has1 = has1 || types[i] == 1;
        has30 = has30 || types[i] == 30;
        has33 = has33 || types[i] == 33;
    }
    const auto& pol = cfg_.policy;
    // Strongest first: VeNCrypt (TLS); then the Apple schemes, which at least keep the password from a passive
    // observer; then VNC Authentication; then None. Apple 35/36 (SRP) are unpublished and never chosen.
    std::uint8_t chosen = 0;
    if (has19 && pol.allowVeNCrypt)
        chosen = 19;
    else if (has33 && pol.allowAppleRsa && plaintextAllowed())
        chosen = 33;
    else if (has30 && pol.allowAppleDh && plaintextAllowed())
        chosen = 30;
    else if (has2 && pol.allowVncAuth && plaintextAllowed())
        chosen = 2;
    else if (has1 && pol.allowNone && (encrypted_ || (loopback_ && !pol.requireEncryption)))
        chosen = 1;
    if (chosen == 0) {
        if ((has30 && pol.allowAppleDh) || (has33 && pol.allowAppleRsa))
            return failWith(
                FailureKind::InsecureTransportRefused, ErrorCode::PermissionDenied,
                "macOS Screen Sharing does not encrypt the session: it is only used over loopback, a trusted "
                "tunnel, or a network the profile marks as trusted (security level allow-unencrypted)");
        if (has2 && pol.allowVncAuth)
            return failWith(
                FailureKind::InsecureTransportRefused, ErrorCode::PermissionDenied,
                "server offers only unencrypted VNC authentication and the path is not loopback or a trusted tunnel");
        if (has1 || has2 || has19 || has30 || has33)
            return failWith(FailureKind::InsecureTransportRefused, ErrorCode::PermissionDenied,
                            "server security types are not permitted by the connection policy");
        return failWith(FailureKind::UnsupportedSecurity, ErrorCode::Unsupported,
                        "server offers no supported security type");
    }
    put8(chosen);
    return beginSecurity(chosen);
}

Session::Step Session::stepSecurityType33() {
    REMOTEWM_READER();
    REMOTEWM_NEED(4);
    const std::uint32_t type = r.u32();
    rpos_ += r.pos;
    const auto& pol = cfg_.policy;
    if (type == 0) {
        pendingFailKind_ = FailureKind::ServerRefused;
        phase_ = Phase::FailReason;
        return Step::Progress;
    }
    if (type == 1) {
        if (!(pol.allowNone && (encrypted_ || (loopback_ && !pol.requireEncryption))))
            return failWith(FailureKind::InsecureTransportRefused, ErrorCode::PermissionDenied,
                            "security type None is not permitted by policy");
        return beginSecurity(1);
    }
    if (type == 2) {
        if (!pol.allowVncAuth || !plaintextAllowed())
            return failWith(FailureKind::InsecureTransportRefused, ErrorCode::PermissionDenied,
                            "unencrypted VNC authentication is only permitted over loopback or a trusted tunnel");
        return beginSecurity(2);
    }
    return failWith(FailureKind::UnsupportedSecurity, ErrorCode::Unsupported,
                    "server selected an unknown security type");
}

Session::Step Session::beginSecurity(std::uint8_t type) {
    if (type == 19) {
        phase_ = Phase::VeNCryptVersion;
        return Step::Progress;
    }
    if (type == 30 || type == 33) {
        scheme_ = type == 30 ? SecurityScheme::AppleDh : SecurityScheme::AppleRsa;
        caps_.security = scheme_;
        setState(SessionState::Authenticating);
        if (type == 33) {
            // The key request must travel in the same write as the type byte (the server closes otherwise).
            const auto req = apple::rsaKeyRequest();
            putBytes(req.data(), req.size());
            phase_ = Phase::AppleRsaKey;
        } else {
            phase_ = Phase::AppleDhParams;
        }
        return Step::Progress;
    }
    scheme_ = type == 2 ? SecurityScheme::VncAuth : SecurityScheme::None;
    return afterSecurityChosenInner();
}

Session::Step Session::afterSecurityChosenInner() {
    caps_.security = scheme_;
    setState(SessionState::Authenticating);
    switch (scheme_) {
        case SecurityScheme::None:
        case SecurityScheme::TlsNone:
        case SecurityScheme::X509None:
            if (minor_ >= 8)
                phase_ = Phase::SecurityResult;
            else {
                sendClientInit();
                phase_ = Phase::ServerInit;
            }
            return Step::Progress;
        case SecurityScheme::VncAuth:
        case SecurityScheme::TlsVnc:
        case SecurityScheme::X509Vnc:
            phase_ = Phase::VncChallenge;
            return Step::Progress;
        case SecurityScheme::Plain:
        case SecurityScheme::TlsPlain:
        case SecurityScheme::X509Plain: {
            Credentials creds;
            CredentialRequest req{scheme_, true, encrypted_};
            const auto t0 = Clock::now();
            const bool ok = events_.requestCredentials(req, creds);
            startedAt_ += Clock::now() - t0;  // do not count user think-time against the handshake timeout
            if (!ok)
                return failWith(FailureKind::AuthenticationCancelled, ErrorCode::Cancelled, "credentials not provided");
            if (creds.username.size() > 1024 || creds.password.size() > 1024)
                return failWith(FailureKind::AuthenticationCancelled, ErrorCode::InvalidArgument,
                                "credentials too long");
            // The password sits in out_ until the driver has written it (the driver zeroises what it
            // flushes): reserve first so no reallocation leaves a copy behind in freed memory.
            out_.reserve(out_.size() + 8 + creds.username.size() + creds.password.size() + 64);
            put32(static_cast<std::uint32_t>(creds.username.size()));
            put32(static_cast<std::uint32_t>(creds.password.size()));
            putBytes(creds.username.data(), creds.username.size());
            putBytes(creds.password.data(), creds.password.size());
            creds.password.clear();
            phase_ = Phase::SecurityResult;
            return Step::Progress;
        }
        case SecurityScheme::AppleDh:
        case SecurityScheme::AppleRsa:
            break;  // handled by beginSecurity
    }
    return Step::Fail;
}

// ---------------------------------------------------------------- Apple (macOS Screen Sharing)

bool Session::appleCredentials(Credentials& creds) {
    CredentialRequest req{scheme_, true, encrypted_};
    const auto t0 = Clock::now();
    const bool ok = events_.requestCredentials(req, creds);
    startedAt_ += Clock::now() - t0;
    if (!ok) {
        failWith(FailureKind::AuthenticationCancelled, ErrorCode::Cancelled, "credentials not provided");
        return false;
    }
    if (creds.username.empty()) {
        creds.password.clear();
        failWith(FailureKind::AuthenticationCancelled, ErrorCode::InvalidArgument,
                 "macOS Screen Sharing needs the macOS account name: set the username on the profile or credential");
        return false;
    }
    return true;
}

void Session::armApprovalWait() {
    approvalArmed_ = true;
    approvalNotified_ = false;
    authSentAt_ = lastNow_;
    caps_.appleAuth = true;
}

Session::Step Session::stepAppleDhParams() {
    REMOTEWM_READER();
    REMOTEWM_NEED(4);
    apple::DhServerParams p;
    p.generator = r.u16();
    const std::size_t keyLen = r.u16();
    if (keyLen == 0 || keyLen > apple::kMaxDhKeyBytes)
        return REMOTEWM_PROTO("Apple Diffie-Hellman key size out of range");
    REMOTEWM_NEED(2 * keyLen);
    const std::uint8_t* prime = r.take(keyLen);
    const std::uint8_t* pub = r.take(keyLen);
    p.prime.assign(prime, prime + keyLen);
    p.serverPublic.assign(pub, pub + keyLen);
    rpos_ += r.pos;
    if (auto st = apple::validateDh(p); !st) {
        if (st.error().code == ErrorCode::Unsupported)  // too weak: refuse before the password is involved
            return failWith(FailureKind::UnsupportedSecurity, ErrorCode::Unsupported, st.error().message);
        return failWith(FailureKind::ProtocolViolation, ErrorCode::ProtocolError, st.error().message);
    }
    Credentials creds;
    if (!appleCredentials(creds))
        return Step::Fail;
    auto resp = apple::dhRespond(p, creds.username, {creds.password.data(), creds.password.size()});
    creds.password.clear();
    if (!resp) {
        const bool input = resp.error().code == ErrorCode::InvalidArgument;
        return failWith(input ? FailureKind::AuthenticationCancelled : FailureKind::ProtocolViolation,
                        resp.error().code, resp.error().message);
    }
    putBytes(resp->encryptedCredentials.data(), resp->encryptedCredentials.size());
    putBytes(resp->clientPublic.data(), resp->clientPublic.size());
    armApprovalWait();
    phase_ = Phase::SecurityResult;
    return Step::Progress;
}

Session::Step Session::stepAppleRsaKey() {
    REMOTEWM_READER();
    REMOTEWM_NEED(4);
    const std::uint32_t len = r.u32();
    if (len < 2 + 4 + 1 || len > 2 + 4 + apple::kMaxRsaKeyDer + 64)
        return REMOTEWM_PROTO("Apple RSA key packet length out of range");
    REMOTEWM_NEED(len);
    const unsigned version = r.u16();
    const std::uint32_t keyLen = r.u32();
    if (keyLen == 0 || keyLen > len - 6)
        return REMOTEWM_PROTO("Apple RSA key length inconsistent with its packet");
    const std::uint8_t* der = r.take(keyLen);
    r.take(len - 6 - keyLen);  // trailing byte(s), observed as one 0
    rpos_ += r.pos;
    const std::span<const std::uint8_t> key{der, keyLen};
    if (auto bits = apple::rsaKeyBits(key); !bits) {
        if (bits.error().code == ErrorCode::Unsupported)
            return failWith(FailureKind::UnsupportedSecurity, ErrorCode::Unsupported, bits.error().message);
        return failWith(FailureKind::ProtocolViolation, ErrorCode::ProtocolError, bits.error().message);
    }
    caps_.serverKeySha256 = apple::sha256Hex(key);
    log::info("rfb", "session.apple_rsa_key", {{"sha256", caps_.serverKeySha256}, {"version", version}});
    Credentials creds;
    if (!appleCredentials(creds))
        return Step::Fail;
    auto packet = apple::rsaCredentialPacket(key, creds.username, {creds.password.data(), creds.password.size()});
    creds.password.clear();
    if (!packet) {
        const bool input = packet.error().code == ErrorCode::InvalidArgument;
        return failWith(input ? FailureKind::AuthenticationCancelled : FailureKind::ProtocolViolation,
                        packet.error().code, packet.error().message);
    }
    putBytes(packet->data(), packet->size());
    armApprovalWait();
    phase_ = Phase::AppleRsaAck;
    return Step::Progress;
}

Session::Step Session::stepAppleRsaAck() {
    REMOTEWM_READER();
    REMOTEWM_NEED(4);
    const std::uint32_t v = r.u32();
    rpos_ += r.pos;
    if (v != 0)
        return REMOTEWM_PROTO("unexpected Apple RSA acknowledgement " + std::to_string(v));
    phase_ = Phase::SecurityResult;
    return Step::Progress;
}

Session::Step Session::stepFailReason() {
    REMOTEWM_READER();
    REMOTEWM_NEED(4);
    const std::uint32_t len = r.u32();
    const ErrorCode code =
        pendingFailKind_ == FailureKind::AuthenticationFailed ? ErrorCode::Unauthenticated : ErrorCode::Unavailable;
    if (len > cfg_.limits.maxReasonLength)
        return failWith(pendingFailKind_, code, "server refused (reason omitted: oversized)");
    REMOTEWM_NEED(len);
    return failWith(pendingFailKind_, code, "server: " + sanitise(r.take(len), len));
}

Session::Step Session::stepVncChallenge() {
    REMOTEWM_READER();
    REMOTEWM_NEED(16);
    const std::uint8_t* challenge = r.take(16);
    Credentials creds;
    CredentialRequest req{scheme_, false, encrypted_};
    const auto t0 = Clock::now();
    const bool ok = events_.requestCredentials(req, creds);
    startedAt_ += Clock::now() - t0;
    if (!ok)
        return failWith(FailureKind::AuthenticationCancelled, ErrorCode::Cancelled, "password not provided");
    std::uint8_t response[16];
    vncAuthResponse({creds.password.data(), creds.password.size()}, challenge, response);
    creds.password.clear();
    putBytes(response, 16);
    caps_.legacyPasswordAuth = true;
    rpos_ += r.pos;
    phase_ = Phase::SecurityResult;
    return Step::Progress;
}

Session::Step Session::stepVeNCryptVersion() {
    REMOTEWM_READER();
    REMOTEWM_NEED(2);
    const unsigned major = r.u8(), minor = r.u8();
    rpos_ += r.pos;
    if (major != 0 || minor < 2)
        return failWith(FailureKind::UnsupportedSecurity, ErrorCode::Unsupported, "unsupported VeNCrypt version");
    put8(0);
    put8(2);
    phase_ = Phase::VeNCryptAck;
    return Step::Progress;
}

Session::Step Session::stepVeNCryptAck() {
    REMOTEWM_READER();
    REMOTEWM_NEED(1);
    const unsigned ack = r.u8();
    rpos_ += r.pos;
    if (ack != 0)
        return failWith(FailureKind::UnsupportedSecurity, ErrorCode::Unsupported, "server rejected VeNCrypt version");
    phase_ = Phase::VeNCryptSubtypes;
    return Step::Progress;
}

Session::Step Session::stepVeNCryptSubtypes() {
    REMOTEWM_READER();
    REMOTEWM_NEED(1);
    const std::size_t n = r.u8();
    if (n == 0)
        return REMOTEWM_PROTO("VeNCrypt offered no subtypes");
    REMOTEWM_NEED(n * 4);
    std::vector<std::uint32_t> subs(n);
    for (auto& s : subs)
        s = r.u32();
    rpos_ += r.pos;
    const auto& pol = cfg_.policy;
    auto has = [&](std::uint32_t t) { return std::find(subs.begin(), subs.end(), t) != subs.end(); };
    std::uint32_t chosen = 0;
    bool sawKnown = false;
    // Preference: verified TLS with auth, verified TLS, anonymous TLS, then plaintext subtypes.
    const std::uint32_t order[] = {kX509Vnc, kX509Plain, kX509None, kTlsVnc, kTlsPlain, kTlsNone, 2, kVeNCryptPlain, 1};
    for (std::uint32_t t : order) {
        if (!has(t))
            continue;
        sawKnown = true;
        bool ok = false;
        switch (t) {
            case kX509Vnc:
                ok = pol.allowVncAuth;
                break;
            case kX509Plain:
                ok = true;
                break;
            case kX509None:
                ok = pol.allowNoAuthOverTls;
                break;
            case kTlsVnc:
                ok = pol.allowAnonymousTls && pol.allowVncAuth;
                break;
            case kTlsPlain:
                ok = pol.allowAnonymousTls;
                break;
            case kTlsNone:
                ok = pol.allowAnonymousTls && pol.allowNoAuthOverTls;
                break;
            case 2:
                ok = pol.allowVncAuth && plaintextAllowed();
                break;
            case kVeNCryptPlain:
                ok = plaintextAllowed();
                break;
            case 1:
                ok = pol.allowNone && (encrypted_ || (loopback_ && !pol.requireEncryption));
                break;
            default:
                break;
        }
        if (ok) {
            chosen = t;
            break;
        }
    }
    if (chosen == 0) {
        if (sawKnown)
            return failWith(FailureKind::InsecureTransportRefused, ErrorCode::PermissionDenied,
                            "no VeNCrypt subtype offered by the server is permitted by the connection policy");
        return failWith(FailureKind::UnsupportedSecurity, ErrorCode::Unsupported, "no supported VeNCrypt subtype");
    }
    switch (chosen) {
        case kX509Vnc:
            scheme_ = SecurityScheme::X509Vnc;
            break;
        case kX509Plain:
            scheme_ = SecurityScheme::X509Plain;
            break;
        case kX509None:
            scheme_ = SecurityScheme::X509None;
            break;
        case kTlsVnc:
            scheme_ = SecurityScheme::TlsVnc;
            break;
        case kTlsPlain:
            scheme_ = SecurityScheme::TlsPlain;
            break;
        case kTlsNone:
            scheme_ = SecurityScheme::TlsNone;
            break;
        case 2:
            scheme_ = SecurityScheme::VncAuth;
            break;
        case kVeNCryptPlain:
            scheme_ = SecurityScheme::Plain;
            break;
        default:
            scheme_ = SecurityScheme::None;
            break;
    }
    put32(chosen);
    phase_ = Phase::VeNCryptSubAck;
    return Step::Progress;
}

Session::Step Session::stepVeNCryptSubAck() {
    REMOTEWM_READER();
    REMOTEWM_NEED(1);
    const unsigned ack = r.u8();
    rpos_ += r.pos;
    if (ack != 1)
        return failWith(FailureKind::UnsupportedSecurity, ErrorCode::Unsupported, "server rejected VeNCrypt subtype");
    switch (scheme_) {
        case SecurityScheme::X509None:
        case SecurityScheme::X509Vnc:
        case SecurityScheme::X509Plain:
            tlsRequest_ = TlsRequest{TlsMode::X509};
            phase_ = Phase::WaitTls;
            return Step::Progress;
        case SecurityScheme::TlsNone:
        case SecurityScheme::TlsVnc:
        case SecurityScheme::TlsPlain:
            tlsRequest_ = TlsRequest{TlsMode::Anonymous};
            phase_ = Phase::WaitTls;
            return Step::Progress;
        default:
            return afterSecurityChosenInner();
    }
}

Status Session::tlsEstablished(const CertificateInfo& peer, Clock::time_point now) {
    if (phase_ != Phase::WaitTls)
        return fail(ErrorCode::InvalidArgument, "no TLS upgrade pending");
    const bool x509 = scheme_ == SecurityScheme::X509None || scheme_ == SecurityScheme::X509Vnc ||
                      scheme_ == SecurityScheme::X509Plain;
    if (x509) {
        if (peer.anonymous || peer.der.empty()) {
            failWith(FailureKind::ServerIdentityRejected, ErrorCode::IdentityMismatch,
                     "server presented no certificate");
            return std::unexpected(failure_.error);
        }
        const auto t0 = Clock::now();
        const bool ok = events_.verifyServerCertificate(peer);
        startedAt_ += Clock::now() - t0;
        if (!ok) {
            failWith(FailureKind::ServerIdentityRejected, ErrorCode::IdentityMismatch,
                     "server certificate rejected by pinning policy");
            return std::unexpected(failure_.error);
        }
        caps_.serverIdentityVerified = true;
    }
    encrypted_ = true;
    caps_.encrypted = true;
    if (afterSecurityChosenInner() == Step::Fail)
        return std::unexpected(failure_.error);
    return feed({}, now);
}

Session::Step Session::stepSecurityResult() {
    REMOTEWM_READER();
    REMOTEWM_NEED(4);
    const std::uint32_t result = r.u32();
    rpos_ += r.pos;
    if (result == 0) {
        sendClientInit();
        phase_ = Phase::ServerInit;
        return Step::Progress;
    }
    if (minor_ >= 8) {
        pendingFailKind_ = FailureKind::AuthenticationFailed;
        phase_ = Phase::FailReason;
        return Step::Progress;
    }
    return failWith(FailureKind::AuthenticationFailed, ErrorCode::Unauthenticated,
                    result == 2 ? "too many authentication attempts" : "authentication failed");
}

void Session::sendClientInit() {
    put8(cfg_.shared ? 1 : 0);
    setState(SessionState::Initialising);
}

Session::Step Session::stepServerInit(Clock::time_point now) {
    REMOTEWM_READER();
    REMOTEWM_NEED(24);
    const std::uint32_t w = r.u16(), h = r.u16();
    const PixelFormat serverPf = PixelFormat::parse(r.take(16));
    const std::uint32_t nameLen = r.u32();
    if (nameLen > cfg_.limits.maxNameLength)
        return failWith(FailureKind::LimitExceeded, ErrorCode::ResourceExhausted, "desktop name too long");
    REMOTEWM_NEED(nameLen);
    const std::uint8_t* name = r.take(nameLen);
    caps_.desktopName = isUtf8(name, nameLen) ? std::string(reinterpret_cast<const char*>(name), nameLen)
                                              : latin1ToUtf8({name, nameLen});
    rpos_ += r.pos;

    PixelFormat use = PixelFormat::canonical();
    if (!cfg_.requestCanonicalFormat && serverPf.valid())
        use = serverPf;
    else
        sendSetPixelFormat(use);
    codec_ = PixelCodec(use);
    caps_.wireFormat = use;
    if (applyResize(w, h) == Step::Fail)
        return Step::Fail;
    sink_.desktopName(caps_.desktopName);
    return enterRunning(now);
}

Session::Step Session::enterRunning(Clock::time_point now) {
    sendSetEncodings();
    phase_ = Phase::Running;
    sub_ = Sub::Message;
    setState(SessionState::Running);
    events_.capabilitiesChanged(caps_);
    needFull_ = false;
    sendUpdateRequest(false, now);
    return Step::Progress;
}

Status Session::debugForceRunning(std::uint16_t width, std::uint16_t height, const PixelFormat& wireFormat,
                                  Clock::time_point now) {
    if (!wireFormat.valid())
        return fail(ErrorCode::InvalidArgument, "invalid pixel format");
    startedAt_ = now;
    phase_ = Phase::ServerInit;
    codec_ = PixelCodec(wireFormat);
    caps_.wireFormat = wireFormat;
    caps_.protocolMinor = 8;
    if (applyResize(width, height) == Step::Fail)
        return std::unexpected(failure_.error);
    enterRunning(now);
    return {};
}

Session::Step Session::applyResize(std::uint32_t w, std::uint32_t h) {
    const auto& lim = cfg_.limits;
    if (w == 0 || h == 0 || w > lim.maxDimension || h > lim.maxDimension ||
        static_cast<std::uint64_t>(w) * h > lim.maxPixels)
        return failWith(FailureKind::LimitExceeded, ErrorCode::ResourceExhausted,
                        "framebuffer size " + std::to_string(w) + "x" + std::to_string(h) + " outside limits");
    fb_ = sink_.resize(static_cast<std::uint16_t>(w), static_cast<std::uint16_t>(h));
    if (fb_.data == nullptr || fb_.strideBytes < static_cast<std::size_t>(w) * 4 || (fb_.strideBytes % 4) != 0 ||
        (reinterpret_cast<std::uintptr_t>(fb_.data) % alignof(Bgra)) != 0) {
        fb_ = {};
        fbW_ = fbH_ = 0;
        return failWith(FailureKind::LimitExceeded, ErrorCode::ResourceExhausted,
                        "frame sink could not provide a framebuffer");
    }
    fbW_ = w;
    fbH_ = h;
    caps_.width = static_cast<std::uint16_t>(w);
    caps_.height = static_cast<std::uint16_t>(h);
    if (phase_ == Phase::Running) {
        needFull_ = true;
        events_.capabilitiesChanged(caps_);
        if (cuActive_ && !cuDisabling_) {  // no requests while pushed: re-cover the new area, ask for it in full
            sendEnableContinuous(true);
            needFull_ = false;
            sendUpdateRequest(false, lastNow_);
        }
    }
    return Step::Progress;
}

// ---------------------------------------------------------------- client messages

void Session::sendSetPixelFormat(const PixelFormat& pf) {
    put8(0);
    put8(0);
    put8(0);
    put8(0);
    std::uint8_t b[16];
    pf.serialize(b);
    putBytes(b, 16);
}

void Session::sendSetEncodings() {
    put8(2);
    put8(0);
    put16(static_cast<std::uint16_t>(cfg_.encodings.size()));
    for (std::int32_t e : cfg_.encodings)
        put32(static_cast<std::uint32_t>(e));
}

void Session::sendUpdateRequest(bool incremental, Clock::time_point now) {
    if (fbW_ == 0)
        return;
    lastRequestAt_ = now;
    put8(3);
    put8(incremental ? 1 : 0);
    put16(0);
    put16(0);
    put16(static_cast<std::uint16_t>(fbW_));
    put16(static_cast<std::uint16_t>(fbH_));
    requestOutstanding_ = true;
    nextRequestAt_.reset();
    ++stats_.updateRequests;
}

std::chrono::microseconds Session::tierInterval() const {
    if (targetFps_ > 0 && !(tier_ == VisibilityTier::Hidden && cfg_.pacing.hiddenKeepalive.count() == 0))
        return std::chrono::microseconds(1000000 / targetFps_);
    switch (tier_) {
        case VisibilityTier::Focused:
            return cfg_.pacing.focused;
        case VisibilityTier::Visible:
            return cfg_.pacing.visible;
        case VisibilityTier::Thumbnail:
            return cfg_.pacing.thumbnail;
        case VisibilityTier::Hidden:
            return cfg_.pacing.hiddenKeepalive;
    }
    return std::chrono::microseconds{0};
}

void Session::frameDone(Clock::time_point now) {
    ++stats_.frames;
    sink_.frameComplete();
    requestOutstanding_ = false;
    sub_ = Sub::Message;
    if (cuActive_ && !cuDisabling_) {  // the server pushes the next update itself
        nextRequestAt_.reset();
        return;
    }
    if (tier_ == VisibilityTier::Hidden && cfg_.pacing.hiddenKeepalive.count() == 0) {
        nextRequestAt_.reset();  // suppressed until revealed
        return;
    }
    const auto interval = tierInterval();
    // A target rate is measured request-to-request (so the achieved rate is the target, not target
    // minus the server's turnaround); the tier defaults are a pause after each completed frame.
    const auto due = targetFps_ > 0 ? lastRequestAt_ + interval : now + interval;
    if (interval.count() == 0 || due <= now) {
        sendUpdateRequest(!needFull_, now);
        needFull_ = false;
    } else {
        nextRequestAt_ = due;
    }
}

Status Session::tick(Clock::time_point now) {
    lastNow_ = now;
    if (phase_ == Phase::Dead)
        return std::unexpected(failure_.error);
    if (phase_ == Phase::Idle)
        return {};
    if (phase_ != Phase::Running) {
        if (approvalArmed_) {
            if (!approvalNotified_ && now - authSentAt_ >= cfg_.approvalNotice) {
                approvalNotified_ = true;
                log::info("rfb", "session.waiting_for_approval", {{"timeout_ms", cfg_.approvalTimeout.count()}});
                events_.waitingForServerApproval(cfg_.approvalTimeout);
            }
            if (now - authSentAt_ > cfg_.approvalTimeout && now - startedAt_ > cfg_.handshakeTimeout) {
                failWith(
                    FailureKind::Timeout, ErrorCode::Timeout,
                    "the Mac did not finish the login within " + std::to_string(cfg_.approvalTimeout.count() / 1000) +
                        " s of receiving the credentials (nobody approved the screen sharing request at the Mac, or "
                        "its login window did not come up)");
                return std::unexpected(failure_.error);
            }
            return {};
        }
        if (now - startedAt_ > cfg_.handshakeTimeout) {
            failWith(FailureKind::Timeout, ErrorCode::Timeout, "RFB handshake timed out");
            return std::unexpected(failure_.error);
        }
        return {};
    }
    if (resizePending_ && now >= resizeDeadline_) {
        log::warn("rfb", "session.desktop_size_timeout", {{"width", resizeReqW_}, {"height", resizeReqH_}});
        settleResize(false, fail(ErrorCode::Timeout, "server did not answer SetDesktopSize"), 0);
    }
    if (!requestOutstanding_ && nextRequestAt_ && now >= *nextRequestAt_ && !(cuActive_ && !cuDisabling_)) {
        sendUpdateRequest(!needFull_, now);
        needFull_ = false;
    }
    return {};
}

std::optional<Session::Clock::time_point> Session::nextDeadline() const {
    if (phase_ == Phase::Dead || phase_ == Phase::Idle)
        return std::nullopt;
    if (phase_ != Phase::Running) {
        const auto handshake = startedAt_ + cfg_.handshakeTimeout + std::chrono::milliseconds(1);
        if (!approvalArmed_)
            return handshake;
        const auto approval = std::max(handshake, authSentAt_ + cfg_.approvalTimeout + std::chrono::milliseconds(1));
        if (!approvalNotified_)
            return std::min(approval, authSentAt_ + cfg_.approvalNotice);
        return approval;
    }
    std::optional<Clock::time_point> next;
    if (!requestOutstanding_)
        next = nextRequestAt_;
    if (resizePending_ && (!next || resizeDeadline_ < *next))
        next = resizeDeadline_;
    return next;
}

void Session::setVisibilityTier(VisibilityTier tier, Clock::time_point now) {
    if (tier == tier_)
        return;
    const bool reveal = tier_ == VisibilityTier::Hidden;
    tier_ = tier;
    if (phase_ != Phase::Running)
        return;
    updateContinuous(now);
    if (reveal) {
        requestFullRefresh(now);  // design §26.5 "Reveal"
        return;
    }
    if (tier == VisibilityTier::Hidden && cfg_.pacing.hiddenKeepalive.count() == 0) {
        nextRequestAt_.reset();
        return;
    }
    if (!requestOutstanding_)
        nextRequestAt_ = now;  // re-evaluate cadence promptly
}

void Session::setTargetFps(std::uint32_t fps, Clock::time_point now) {
    fps = std::min<std::uint32_t>(fps, 1000);
    if (fps == targetFps_)
        return;
    targetFps_ = fps;
    updateContinuous(now);
    if (phase_ != Phase::Running || requestOutstanding_ || !nextRequestAt_)
        return;
    // A request is scheduled under the old cadence: re-time it (never earlier than the new spacing allows).
    const auto interval = tierInterval();
    nextRequestAt_ = fps > 0 ? std::max(now, lastRequestAt_ + interval) : now;
}

void Session::sendEnableContinuous(bool enable) {
    put8(150);  // EnableContinuousUpdates
    put8(enable ? 1 : 0);
    put16(0);
    put16(0);
    put16(static_cast<std::uint16_t>(fbW_));
    put16(static_cast<std::uint16_t>(fbH_));
}

// Server-pushed updates only where the full rate is wanted: the focused tile without a frame-rate cap below
// the local maximum. Everything else keeps request pacing (§33.4 caps, hidden suppression).
void Session::updateContinuous(Clock::time_point now) {
    if (phase_ != Phase::Running || !cuServer_ || !fenceAdvertised_ || fbW_ == 0)
        return;
    const bool want = tier_ == VisibilityTier::Focused && (targetFps_ == 0 || targetFps_ >= 60);
    if (want && !cuActive_) {
        cuActive_ = true;
        cuDisabling_ = false;
        sendEnableContinuous(true);
        nextRequestAt_.reset();
        log::info("rfb", "continuous_updates", {{"enabled", 1}});
    } else if (!want && cuActive_ && !cuDisabling_) {
        cuDisabling_ = true;  // keep treating updates as pushed until the server confirms
        sendEnableContinuous(false);
        log::info("rfb", "continuous_updates", {{"enabled", 0}});
    }
    (void)now;
}

void Session::requestFullRefresh(Clock::time_point now) {
    if (phase_ != Phase::Running)
        return;
    needFull_ = false;
    sendUpdateRequest(false, now);
}

Status Session::sendKey(std::uint32_t keysym, bool down) {
    if (phase_ != Phase::Running)
        return fail(ErrorCode::Unavailable, "session not running");
    if (down)
        pressed_.insert(keysym);
    else
        pressed_.erase(keysym);
    put8(4);
    put8(down ? 1 : 0);
    put16(0);
    put32(keysym);
    return {};
}

Status Session::sendPointer(std::uint16_t x, std::uint16_t y, std::uint8_t buttonMask) {
    if (phase_ != Phase::Running)
        return fail(ErrorCode::Unavailable, "session not running");
    if (fbW_ > 0 && x >= fbW_)
        x = static_cast<std::uint16_t>(fbW_ - 1);
    if (fbH_ > 0 && y >= fbH_)
        y = static_cast<std::uint16_t>(fbH_ - 1);
    buttonMask_ = buttonMask;
    ptrX_ = x;
    ptrY_ = y;
    put8(5);
    put8(buttonMask);
    put16(x);
    put16(y);
    return {};
}

Status Session::clientCutText(std::string_view utf8) {
    if (phase_ != Phase::Running)
        return fail(ErrorCode::Unavailable, "session not running");
    if (utf8.size() > cfg_.limits.maxCutTextLength)
        return fail(ErrorCode::ResourceExhausted, "clipboard text too large");
    if (extClipActive_) {
        // Announce; the server asks for the text when one of its applications wants it (it advertises
        // an unsolicited-provide limit of its own choosing, TigerVNC: 0).
        wipePendingClipboard();
        clipPending_.assign(utf8);
        clipPendingValid_ = true;
        sendExtendedClipboard(kClipNotify | kClipText, {});
        return {};
    }
    const std::string latin1 = utf8ToLatin1(utf8);
    if (latin1.size() > cfg_.limits.maxCutTextLength)
        return fail(ErrorCode::ResourceExhausted, "clipboard text too large");
    put8(6);
    put8(0);
    put8(0);
    put8(0);
    put32(static_cast<std::uint32_t>(latin1.size()));
    putBytes(latin1.data(), latin1.size());
    return {};
}

Status Session::releaseAll() {
    if (phase_ != Phase::Running) {
        pressed_.clear();
        buttonMask_ = 0;
        return fail(ErrorCode::Unavailable, "session not running");
    }
    const std::vector<std::uint32_t> keys(pressed_.begin(), pressed_.end());
    for (std::uint32_t k : keys)
        (void)sendKey(k, false);
    if (buttonMask_ != 0)
        (void)sendPointer(ptrX_, ptrY_, 0);
    return {};
}

Status Session::requestDesktopSize(std::uint16_t width, std::uint16_t height, Clock::time_point now) {
    if (phase_ != Phase::Running)
        return fail(ErrorCode::Unavailable, "session not running");
    if (!caps_.resize)
        return fail(ErrorCode::Unsupported, "server does not support ExtendedDesktopSize");
    if (width == 0 || height == 0 || width > cfg_.limits.maxDimension || height > cfg_.limits.maxDimension ||
        static_cast<std::uint64_t>(width) * height > cfg_.limits.maxPixels)
        return fail(ErrorCode::InvalidArgument, "requested size outside limits");
    // One outstanding request: replies carry no request id, so a second one could not be told apart.
    if (resizePending_)
        return fail(ErrorCode::Unavailable, "a resize is already outstanding");
    std::vector<Screen> screens = screens_;
    if (screens.empty())
        screens.push_back(Screen{0, 0, 0, 0, width, height});
    if (screens.size() == 1) {
        screens[0].x = screens[0].y = 0;
        screens[0].w = width;
        screens[0].h = height;
    } else {
        screens.resize(1);  // collapse to a single screen covering the new framebuffer
        screens[0].x = screens[0].y = 0;
        screens[0].w = width;
        screens[0].h = height;
    }
    put8(251);
    put8(0);
    put16(width);
    put16(height);
    put8(static_cast<std::uint8_t>(screens.size()));
    put8(0);
    for (const auto& s : screens) {
        put32(s.id);
        put16(s.x);
        put16(s.y);
        put16(s.w);
        put16(s.h);
        put32(s.flags);
    }
    resizePending_ = true;
    resizeReqW_ = width;
    resizeReqH_ = height;
    resizeDeadline_ = now + cfg_.desktopSizeTimeout;
    return {};
}

void Session::settleResize(bool applied, Status status, std::uint16_t serverStatus) {
    resizePending_ = false;
    DesktopSizeOutcome o;
    o.applied = applied;
    o.status = std::move(status);
    o.serverStatus = serverStatus;
    o.requestedWidth = resizeReqW_;
    o.requestedHeight = resizeReqH_;
    o.width = static_cast<std::uint16_t>(fbW_);  // <= limits.maxDimension <= 65535 by applyResize
    o.height = static_cast<std::uint16_t>(fbH_);
    events_.desktopSizeRequestSettled(o);
}

// The framebuffer geometry was (re)announced by the server while a SetDesktopSize is outstanding.
// `replyToClient`: the announcement is the server's successful answer to a client request.
void Session::resizeObserved(bool replyToClient) {
    if (!resizePending_)
        return;
    const bool match = fbW_ == resizeReqW_ && fbH_ == resizeReqH_;
    if (match)
        settleResize(true, {}, 0);
    else if (replyToClient)
        settleResize(false, fail(ErrorCode::Unavailable, "server applied a different desktop size"), 0);
}

// ---------------------------------------------------------------- server messages

Session::Step Session::stepMessage() {
    REMOTEWM_READER();
    REMOTEWM_NEED(1);
    const unsigned type = r.u8();
    switch (type) {
        case 0: {  // FramebufferUpdate
            REMOTEWM_NEED(3);
            r.u8();
            const std::uint32_t n = r.u16();
            if (n > cfg_.limits.maxRectsPerUpdate)
                return failWith(FailureKind::LimitExceeded, ErrorCode::ResourceExhausted, "too many rectangles");
            rectsLeft_ = n;
            untilLastRect_ = n == 0xFFFF;
            sub_ = Sub::RectHeader;
            rpos_ += r.pos;
            return Step::Progress;
        }
        case 1: {  // SetColourMapEntries
            REMOTEWM_NEED(5);
            r.u8();
            const std::uint32_t first = r.u16(), n = r.u16();
            REMOTEWM_NEED(static_cast<std::size_t>(n) * 6);
            for (std::uint32_t i = 0; i < n; ++i) {
                const std::uint32_t red = r.u16() >> 8, green = r.u16() >> 8, blue = r.u16() >> 8;
                codec_.setPaletteEntry(first + i, (red << 16) | (green << 8) | blue);
            }
            rpos_ += r.pos;
            return Step::Progress;
        }
        case 2:
            rpos_ += r.pos;
            sink_.bell();
            return Step::Progress;
        case 3: {  // ServerCutText
            REMOTEWM_NEED(7);
            r.take(3);
            std::uint32_t len = r.u32();
            const bool extended = extClipAdvertised_ && (len & 0x80000000u) != 0 && len != 0x80000000u;
            if (extended)
                len = 0u - len;  // negative length: an extended clipboard message of |len| bytes
            if (len > cfg_.limits.maxCutTextLength) {
                // Oversized (or an un-negotiated extended clipboard message): skip without buffering.
                rpos_ += r.pos;
                skip_ = len;
                log::warn("rfb", "cuttext.skipped_oversized", {{"length", len}});
                return Step::Progress;
            }
            if (extended) {
                REMOTEWM_NEED(len);
                const std::uint8_t* body = r.take(len);
                rpos_ += r.pos;
                return extendedClipboardMessage(body, len);
            }
            REMOTEWM_NEED(len);
            const std::uint8_t* text = r.take(len);
            rpos_ += r.pos;
            sink_.serverCutText(latin1ToUtf8({text, len}));
            return Step::Progress;
        }
        // Extension messages whose framing is known: tolerated (logged, skipped) even though we never ask for
        // them, so a server that sends one anyway does not lose the session.
        case 150:  // EndOfContinuousUpdates: support announcement (after SetEncodings), or the end of a disable
            rpos_ += r.pos;
            if (!cuAdvertised_) {
                log::info("rfb", "server_message.ignored", {{"type", type}});
            } else if (!cuServer_) {
                cuServer_ = true;
                updateContinuous(lastNow_);
            } else if (cuDisabling_) {
                cuActive_ = cuDisabling_ = false;
                if (!requestOutstanding_)
                    nextRequestAt_ = lastNow_;  // back to request pacing
            }
            return Step::Progress;
        case 248: {  // ServerFence: 3 padding, U32 flags, U8 length, payload (<= 64)
            REMOTEWM_NEED(8);
            r.take(3);
            const std::uint32_t flags = r.u32();
            const std::size_t len = r.u8();
            if (len > 64)
                return REMOTEWM_PROTO("fence payload too long");
            REMOTEWM_NEED(len);
            const std::uint8_t* payload = r.take(len);
            rpos_ += r.pos;
            constexpr std::uint32_t kRequest = 1u << 31, kKnown = 0x7;  // BlockBefore | BlockAfter | SyncNext
            if (!fenceAdvertised_) {
                log::info("rfb", "server_message.ignored", {{"type", type}});
            } else if (flags & kRequest) {
                // Everything before the fence has been processed (we parse in order) and we answer at once, so
                // BlockBefore / BlockAfter / SyncNext are satisfied by construction.
                put8(248);
                put8(0);
                put8(0);
                put8(0);
                put32(flags & kKnown);
                put8(static_cast<std::uint8_t>(len));
                if (len)
                    putBytes(payload, len);
            }
            return Step::Progress;
        }
        case 250: {  // xvp: padding, version, code
            REMOTEWM_NEED(3);
            r.take(3);
            rpos_ += r.pos;
            log::info("rfb", "server_message.ignored", {{"type", type}});
            return Step::Progress;
        }
        default:
            return REMOTEWM_PROTO("unknown server message type " + std::to_string(type));
    }
}

Session::Step Session::rectDone(Clock::time_point now, bool damaged) {
    ++stats_.rects;
    if (damaged && rect_.w > 0 && rect_.h > 0)
        sink_.damage(rect_);
    sub_ = Sub::RectHeader;
    progress_ = 0;
    rectHeaderDone_ = false;
    if (!untilLastRect_ && rectsLeft_ > 0)
        --rectsLeft_;
    if (!untilLastRect_ && rectsLeft_ == 0)
        frameDone(now);
    return Step::Progress;
}

Session::Step Session::stepRectHeader(Clock::time_point now) {
    if (!untilLastRect_ && rectsLeft_ == 0) {
        frameDone(now);
        return Step::Progress;
    }
    REMOTEWM_READER();
    REMOTEWM_NEED(12);
    rect_.x = r.u16();
    rect_.y = r.u16();
    rect_.w = r.u16();
    rect_.h = r.u16();
    rectEnc_ = static_cast<std::int32_t>(r.u32());
    rpos_ += r.pos;
    progress_ = 0;
    rectHeaderDone_ = false;
    using namespace encoding;
    switch (rectEnc_) {
        case LastRect:
            untilLastRect_ = false;
            rectsLeft_ = 0;
            ++stats_.rects;
            frameDone(now);
            return Step::Progress;
        case DesktopSize:
            if (applyResize(rect_.w, rect_.h) == Step::Fail)
                return Step::Fail;
            resizeObserved(false);  // a server answering SetDesktopSize with a plain DesktopSize
            return rectDone(now, false);
        case ExtendedDesktopSize:
            sub_ = Sub::ExtDesktopSize;
            return Step::Progress;
        case Cursor:
            if (rect_.w > cfg_.limits.maxCursorDimension || rect_.h > cfg_.limits.maxCursorDimension)
                return failWith(FailureKind::LimitExceeded, ErrorCode::ResourceExhausted, "cursor too large");
            sub_ = Sub::CursorBody;
            return Step::Progress;
        case Raw:
        case CopyRect:
        case RRE:
        case Hextile:
        case ZRLE:
        case Tight:
            if (static_cast<std::uint32_t>(rect_.x) + rect_.w > fbW_ ||
                static_cast<std::uint32_t>(rect_.y) + rect_.h > fbH_)
                return REMOTEWM_PROTO("rectangle outside framebuffer");
            sub_ = Sub::RectBody;
            return Step::Progress;
        default:
            return failWith(FailureKind::Unsupported, ErrorCode::ProtocolError,
                            "server used unadvertised encoding " + std::to_string(rectEnc_));
    }
}

Session::Step Session::stepRectBody(Clock::time_point now) {
    using namespace encoding;
    Step s = Step::Fail;
    switch (rectEnc_) {
        case Raw:
            s = decodeRaw();
            break;
        case CopyRect:
            s = decodeCopyRect();
            break;
        case RRE:
            s = decodeRre();
            break;
        case Hextile:
            s = decodeHextile();
            break;
        case ZRLE:
            s = decodeZrle();
            break;
        case Tight:
            s = decodeTight();
            break;
        default:
            break;
    }
    if (s != Step::Progress)
        return s;
    if (sub_ != Sub::RectBody)
        return Step::Progress;  // unreachable; defensive
    if (progress_ != UINT32_MAX)
        return Step::Progress;  // more units of this rect to come
    switch (rectEnc_) {
        case Raw:
            ++stats_.rectsRaw;
            break;
        case CopyRect:
            ++stats_.rectsCopy;
            break;
        case RRE:
            ++stats_.rectsRre;
            break;
        case Hextile:
            ++stats_.rectsHextile;
            break;
        case ZRLE:
            ++stats_.rectsZrle;
            break;
        case Tight:
            ++stats_.rectsTight;
            break;
        default:
            break;
    }
    return rectDone(now, true);
}

Session::Step Session::stepExtDesktopSize(Clock::time_point now) {
    REMOTEWM_READER();
    REMOTEWM_NEED(4);
    const std::size_t n = r.u8();
    r.take(3);
    REMOTEWM_NEED(n * 16);
    std::vector<Screen> screens(n);
    for (auto& s : screens) {
        s.id = r.u32();
        s.x = r.u16();
        s.y = r.u16();
        s.w = r.u16();
        s.h = r.u16();
        s.flags = r.u32();
    }
    rpos_ += r.pos;
    const unsigned reason = rect_.x, status = rect_.y;
    const bool firstAdvert = !caps_.resize;
    caps_.resize = true;
    if (reason == 1 && status != 0) {  // our request was refused: keep the current geometry
        events_.desktopResizeResult(false, static_cast<std::uint16_t>(status));
        if (resizePending_) {  // (an unsolicited refusal settles nothing)
            ErrorCode code = ErrorCode::Unknown;
            std::string why = "server refused SetDesktopSize (status " + std::to_string(status) + ")";
            switch (status) {
                case 1:
                    code = ErrorCode::PermissionDenied;
                    why = "resize is administratively prohibited by the server";
                    break;
                case 2:
                    code = ErrorCode::ResourceExhausted;
                    why = "server is out of resources for the requested size";
                    break;
                case 3:
                    code = ErrorCode::InvalidArgument;
                    why = "server rejected the requested screen layout";
                    break;
                default:
                    break;
            }
            log::info("rfb", "session.desktop_size_refused", {{"status", status}});
            settleResize(false, fail(code, std::move(why)), static_cast<std::uint16_t>(status));
        }
        if (firstAdvert)
            events_.capabilitiesChanged(caps_);
        return rectDone(now, false);
    }
    screens_ = std::move(screens);
    if (rect_.w != fbW_ || rect_.h != fbH_) {
        if (applyResize(rect_.w, rect_.h) == Step::Fail)
            return Step::Fail;
    } else if (firstAdvert) {
        events_.capabilitiesChanged(caps_);
    }
    if (resizePending_) {
        // Servers may announce the new size as a server-side change (reason 0) before, or instead of,
        // the formal reply (TigerVNC does both): either one answers the request.
        if (reason == 1 || (fbW_ == resizeReqW_ && fbH_ == resizeReqH_))
            events_.desktopResizeResult(true, 0);
        resizeObserved(reason == 1);
    }
    return rectDone(now, false);
}

Session::Step Session::stepCursor(Clock::time_point now) {
    REMOTEWM_READER();
    const std::size_t w = rect_.w, h = rect_.h, bpp = codec_.bpp();
    const std::size_t maskRow = (w + 7) / 8;
    const std::size_t need = w * h * bpp + maskRow * h;  // bounded: w,h <= maxCursorDimension
    REMOTEWM_NEED(need);
    const std::uint8_t* px = r.take(w * h * bpp);
    const std::uint8_t* mask = r.take(maskRow * h);
    rpos_ += r.pos;
    CursorShape shape;
    shape.width = rect_.w;
    shape.height = rect_.h;
    shape.hotspotX = rect_.x;
    shape.hotspotY = rect_.y;
    shape.pixels.resize(w * h);
    for (std::size_t y = 0; y < h; ++y)
        for (std::size_t x = 0; x < w; ++x) {
            const bool opaque = (mask[y * maskRow + x / 8] >> (7 - (x % 8))) & 1;
            const Bgra c = codec_.readPixel(px + (y * w + x) * bpp);
            shape.pixels[y * w + x] = opaque ? c : (c & 0x00FFFFFFu);
        }
    if (!caps_.remoteCursor) {
        caps_.remoteCursor = true;
        events_.capabilitiesChanged(caps_);
    }
    sink_.cursor(shape);
    return rectDone(now, false);
}

// ---------------------------------------------------------------- extended clipboard

void Session::sendExtendedClipboard(std::uint32_t flags, std::span<const std::uint8_t> payload) {
    put8(6);
    put8(0);
    put8(0);
    put8(0);
    put32(0u - static_cast<std::uint32_t>(4 + payload.size()));
    put32(flags);
    putBytes(payload.data(), payload.size());
}

Session::Step Session::extendedClipboardMessage(const std::uint8_t* data, std::size_t size) {
    if (size < 4)
        return REMOTEWM_PROTO("extended clipboard message too short");
    Reader r{data, size};
    const std::uint32_t flags = r.u32();
    // A caps message carries the caps bit plus every action the sender supports; all others one action.
    const std::uint32_t action = flags & (kClipRequest | kClipPeek | kClipNotify | kClipProvide);
    if (flags & kClipCaps) {
        // Per-format size list follows (ignored: we never send unsolicited data). The message must
        // carry one u32 per advertised format.
        std::size_t formats = 0;
        for (std::uint32_t bit = 0; bit < 16; ++bit)
            formats += (flags >> bit) & 1u;
        if (r.avail() < formats * 4)
            return REMOTEWM_PROTO("extended clipboard caps truncated");
        extClipServerFlags_ = flags;
        // Usable when the server takes announcements and asks for / hands over UTF-8 text.
        const std::uint32_t needed = kClipText | kClipRequest | kClipNotify | kClipProvide;
        const bool usable = (flags & needed) == needed;
        if (usable) {
            const std::uint8_t noUnsolicited[4] = {0, 0, 0, 0};  // text: nothing without a request
            sendExtendedClipboard(kClipCaps | kClipText | kClipRequest | kClipPeek | kClipNotify | kClipProvide,
                                  noUnsolicited);
        }
        if (usable != extClipActive_) {
            extClipActive_ = usable;
            caps_.clipboardUtf8 = usable;
            events_.capabilitiesChanged(caps_);
        }
        return Step::Progress;
    }
    if (!extClipActive_)
        return Step::Progress;  // nothing negotiated: ignore
    switch (action) {
        case kClipNotify:            // the server's clipboard changed
            wipePendingClipboard();  // ours is no longer the current one
            if (flags & kClipText)
                sendExtendedClipboard(kClipRequest | kClipText, {});
            return Step::Progress;
        case kClipPeek:
            sendExtendedClipboard(kClipNotify | (clipPendingValid_ ? kClipText : 0u), {});
            return Step::Progress;
        case kClipRequest: {
            if (!(flags & kClipText) || !clipPendingValid_)
                return Step::Progress;
            std::vector<std::uint8_t> plain;
            plain.reserve(clipPending_.size() + clipPending_.size() / 8 + 8);
            plain.resize(4);
            for (std::size_t i = 0; i < clipPending_.size(); ++i) {  // wire text uses CRLF line ends
                const char ch = clipPending_[i];
                if (ch == '\n' && (i == 0 || clipPending_[i - 1] != '\r'))
                    plain.push_back('\r');
                plain.push_back(static_cast<std::uint8_t>(ch));
            }
            plain.push_back(0);  // NUL-terminated, counted in the size
            const auto n = static_cast<std::uint32_t>(plain.size() - 4);
            plain[0] = static_cast<std::uint8_t>(n >> 24);
            plain[1] = static_cast<std::uint8_t>(n >> 16);
            plain[2] = static_cast<std::uint8_t>(n >> 8);
            plain[3] = static_cast<std::uint8_t>(n);
            std::vector<std::uint8_t> z;
            const bool ok = deflateOnce(plain, z);
            secureZero(plain.data(), plain.size());
            if (ok)
                sendExtendedClipboard(kClipProvide | kClipText, z);
            return Step::Progress;
        }
        case kClipProvide: {
            if (!(flags & kClipText))
                return Step::Progress;
            // Text is the lowest format bit, hence the first entry of the stream. Pull-style bounded
            // inflate: a bomb cannot allocate more than the cut-text limit.
            Inflater z;
            if (!z.setInput(data + r.pos, r.avail()))
                return Step::Progress;
            std::uint8_t lenBytes[4];
            if (!z.read(lenBytes, 4))
                return REMOTEWM_PROTO("extended clipboard: corrupt zlib data");
            const std::uint32_t n = (static_cast<std::uint32_t>(lenBytes[0]) << 24) |
                                    (static_cast<std::uint32_t>(lenBytes[1]) << 16) |
                                    (static_cast<std::uint32_t>(lenBytes[2]) << 8) | lenBytes[3];
            if (n > cfg_.limits.maxCutTextLength) {
                log::warn("rfb", "cuttext.skipped_oversized", {{"length", n}});
                return Step::Progress;
            }
            std::string text(n, '\0');
            if (n > 0 && !z.read(reinterpret_cast<std::uint8_t*>(text.data()), n))
                return REMOTEWM_PROTO("extended clipboard: truncated text");
            while (!text.empty() && text.back() == '\0')
                text.pop_back();
            std::string out;
            out.reserve(text.size());
            for (std::size_t i = 0; i < text.size(); ++i)
                if (!(text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n'))
                    out.push_back(text[i]);
            secureZero(text.data(), text.size());
            if (isUtf8(reinterpret_cast<const std::uint8_t*>(out.data()), out.size()))
                sink_.serverCutText(out);
            else
                log::warn("rfb", "cuttext.invalid_utf8_dropped");
            secureZero(out.data(), out.size());
            return Step::Progress;
        }
        default:
            return Step::Progress;  // unknown / combined actions: ignore
    }
}

// ---------------------------------------------------------------- decoders

Bgra* Session::row(std::uint32_t y) noexcept {
    return reinterpret_cast<Bgra*>(fb_.data + static_cast<std::size_t>(y) * fb_.strideBytes);
}

void Session::fill(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, Bgra c) noexcept {
    for (std::uint32_t j = 0; j < h; ++j)
        std::fill_n(row(y + j) + x, w, c);
}

// progress_ == UINT32_MAX marks "rect finished" for stepRectBody.
Session::Step Session::decodeRaw() {
    REMOTEWM_READER();
    const std::size_t rowBytes = static_cast<std::size_t>(rect_.w) * codec_.bpp();
    if (rowBytes == 0 || rect_.h == 0) {
        progress_ = UINT32_MAX;
        return Step::Progress;
    }
    const std::uint32_t rowsLeft = rect_.h - progress_;
    const auto rows = static_cast<std::uint32_t>(std::min<std::size_t>(rowsLeft, r.avail() / rowBytes));
    if (rows == 0)
        return Step::NeedMore;
    for (std::uint32_t i = 0; i < rows; ++i)
        codec_.readRow(r.take(rowBytes), row(rect_.y + progress_ + i) + rect_.x, rect_.w);
    rpos_ += r.pos;
    progress_ += rows;
    if (progress_ == rect_.h)
        progress_ = UINT32_MAX;
    return Step::Progress;
}

Session::Step Session::decodeCopyRect() {
    REMOTEWM_READER();
    REMOTEWM_NEED(4);
    const std::uint32_t sx = r.u16(), sy = r.u16();
    rpos_ += r.pos;
    if (sx + rect_.w > fbW_ || sy + rect_.h > fbH_)
        return REMOTEWM_PROTO("CopyRect source outside framebuffer");
    const std::size_t bytes = static_cast<std::size_t>(rect_.w) * 4;
    if (bytes > 0) {
        if (sy < rect_.y) {
            for (std::uint32_t j = rect_.h; j-- > 0;)
                std::memmove(row(rect_.y + j) + rect_.x, row(sy + j) + sx, bytes);
        } else {
            for (std::uint32_t j = 0; j < rect_.h; ++j)
                std::memmove(row(rect_.y + j) + rect_.x, row(sy + j) + sx, bytes);
        }
    }
    progress_ = UINT32_MAX;
    return Step::Progress;
}

Session::Step Session::decodeRre() {
    REMOTEWM_READER();
    const std::size_t bpp = codec_.bpp();
    if (!rectHeaderDone_) {
        REMOTEWM_NEED(4 + bpp);
        const std::uint32_t n = r.u32();
        const Bgra bg = codec_.readPixel(r.take(bpp));
        if (n > static_cast<std::uint64_t>(rect_.w) * rect_.h)
            return REMOTEWM_PROTO("RRE sub-rectangle count exceeds rectangle area");
        fill(rect_.x, rect_.y, rect_.w, rect_.h, bg);
        rpos_ += r.pos;
        rectHeaderDone_ = true;
        progress_ = n;
        if (n == 0)
            progress_ = UINT32_MAX;
        return Step::Progress;
    }
    const std::size_t each = bpp + 8;
    const auto count = static_cast<std::uint32_t>(std::min<std::size_t>(progress_, r.avail() / each));
    if (count == 0)
        return Step::NeedMore;
    for (std::uint32_t i = 0; i < count; ++i) {
        const Bgra c = codec_.readPixel(r.take(bpp));
        const std::uint32_t x = r.u16(), y = r.u16(), w = r.u16(), h = r.u16();
        if (x + w > rect_.w || y + h > rect_.h)
            return REMOTEWM_PROTO("RRE sub-rectangle outside rectangle");
        fill(rect_.x + x, rect_.y + y, w, h, c);
    }
    rpos_ += r.pos;
    progress_ -= count;
    if (progress_ == 0)
        progress_ = UINT32_MAX;
    return Step::Progress;
}

Session::Step Session::decodeHextile() {
    const std::uint32_t tilesX = (rect_.w + 15u) / 16u, tilesY = (rect_.h + 15u) / 16u;
    const std::uint32_t total = tilesX * tilesY;
    if (total == 0) {
        progress_ = UINT32_MAX;
        return Step::Progress;
    }
    if (progress_ == 0)
        hexBg_ = hexFg_ = 0xFF000000u;
    const std::size_t bpp = codec_.bpp();
    bool any = false;
    while (progress_ < total) {
        REMOTEWM_READER();
        if (!r.have(1))
            return any ? Step::Progress : Step::NeedMore;
        const std::uint32_t tx = (progress_ % tilesX) * 16u, ty = (progress_ / tilesX) * 16u;
        const std::uint32_t tw = std::min<std::uint32_t>(16u, rect_.w - tx),
                            th = std::min<std::uint32_t>(16u, rect_.h - ty);
        const std::uint32_t ox = rect_.x + tx, oy = rect_.y + ty;
        const unsigned flags = r.u8();
        if (flags & 1) {  // Raw
            const std::size_t need = static_cast<std::size_t>(tw) * th * bpp;
            if (!r.have(need))
                return any ? Step::Progress : Step::NeedMore;
            for (std::uint32_t j = 0; j < th; ++j)
                codec_.readRow(r.take(tw * bpp), row(oy + j) + ox, tw);
        } else {
            std::size_t need = ((flags & 2) ? bpp : 0) + ((flags & 4) ? bpp : 0) + ((flags & 8) ? 1 : 0);
            if (!r.have(need))
                return any ? Step::Progress : Step::NeedMore;
            Bgra bg = hexBg_, fg = hexFg_;
            if (flags & 2)
                bg = codec_.readPixel(r.take(bpp));
            if (flags & 4)
                fg = codec_.readPixel(r.take(bpp));
            std::size_t nsub = 0;
            if (flags & 8)
                nsub = r.u8();
            const std::size_t each = ((flags & 16) ? bpp : 0) + 2;
            if (!r.have(nsub * each))
                return any ? Step::Progress : Step::NeedMore;
            fill(ox, oy, tw, th, bg);
            for (std::size_t i = 0; i < nsub; ++i) {
                if (flags & 16)
                    fg = codec_.readPixel(r.take(bpp));
                const unsigned xy = r.u8(), wh = r.u8();
                const std::uint32_t sx = xy >> 4, sy = xy & 15, sw = (wh >> 4) + 1u, sh = (wh & 15) + 1u;
                if (sx + sw > tw || sy + sh > th)
                    return REMOTEWM_PROTO("Hextile sub-rectangle outside tile");
                fill(ox + sx, oy + sy, sw, sh, fg);
            }
            hexBg_ = bg;
            hexFg_ = fg;
        }
        rpos_ += r.pos;
        ++progress_;
        any = true;
    }
    progress_ = UINT32_MAX;
    return Step::Progress;
}

Session::Step Session::decodeZrle() {
    REMOTEWM_READER();
    REMOTEWM_NEED(4);
    const std::uint32_t len = r.u32();
    if (len > cfg_.limits.maxCompressedBlock)
        return failWith(FailureKind::LimitExceeded, ErrorCode::ResourceExhausted, "ZRLE block too large");
    REMOTEWM_NEED(len);
    const std::uint8_t* data = r.take(len);
    rpos_ += r.pos;
    Inflater& z = impl_->zrle;
    if (!z.setInput(data, len))
        return failWith(FailureKind::LimitExceeded, ErrorCode::ResourceExhausted, "zlib init failed");
    const std::size_t cp = codec_.cpixel();
    auto bad = [this](const char* what) { return REMOTEWM_PROTO(std::string("ZRLE: ") + what); };
    std::uint8_t buf[64 * 64 * 4];
    Bgra palette[128];
    for (std::uint32_t ty = 0; ty < rect_.h; ty += 64) {
        const std::uint32_t th = std::min<std::uint32_t>(64u, rect_.h - ty);
        for (std::uint32_t tx = 0; tx < rect_.w; tx += 64) {
            const std::uint32_t tw = std::min<std::uint32_t>(64u, rect_.w - tx);
            const std::uint32_t ox = rect_.x + tx, oy = rect_.y + ty;
            std::uint8_t sub = 0;
            if (!z.read(&sub, 1))
                return bad("truncated or corrupt zlib data");
            if (sub == 0) {
                if (!z.read(buf, static_cast<std::size_t>(tw) * th * cp))
                    return bad("truncated raw tile");
                const std::uint8_t* p = buf;
                for (std::uint32_t j = 0; j < th; ++j) {
                    Bgra* dst = row(oy + j) + ox;
                    for (std::uint32_t i = 0; i < tw; ++i, p += cp)
                        dst[i] = codec_.readCPixel(p);
                }
            } else if (sub == 1) {
                if (!z.read(buf, cp))
                    return bad("truncated solid tile");
                fill(ox, oy, tw, th, codec_.readCPixel(buf));
            } else if (sub <= 16) {
                const unsigned n = sub;
                if (!z.read(buf, n * cp))
                    return bad("truncated palette");
                for (unsigned i = 0; i < n; ++i)
                    palette[i] = codec_.readCPixel(buf + i * cp);
                const unsigned bits = n == 2 ? 1 : (n <= 4 ? 2 : 4);
                const std::size_t rowBytes = (static_cast<std::size_t>(tw) * bits + 7) / 8;
                if (!z.read(buf, rowBytes * th))
                    return bad("truncated packed tile");
                for (std::uint32_t j = 0; j < th; ++j) {
                    const std::uint8_t* src = buf + j * rowBytes;
                    Bgra* dst = row(oy + j) + ox;
                    for (std::uint32_t i = 0; i < tw; ++i) {
                        const unsigned bitPos = i * bits;
                        const unsigned idx = (src[bitPos / 8] >> (8 - bits - (bitPos % 8))) & ((1u << bits) - 1);
                        if (idx >= n)
                            return bad("palette index out of range");
                        dst[i] = palette[idx];
                    }
                }
            } else if (sub == 128 || sub >= 130) {
                const unsigned n = sub == 128 ? 0 : sub - 128u;
                if (n > 0) {
                    if (!z.read(buf, n * cp))
                        return bad("truncated RLE palette");
                    for (unsigned i = 0; i < n; ++i)
                        palette[i] = codec_.readCPixel(buf + i * cp);
                }
                const std::uint32_t total = tw * th;
                std::uint32_t done = 0;
                while (done < total) {
                    Bgra c;
                    std::uint32_t run = 1;
                    bool hasRun = true;
                    if (n == 0) {
                        if (!z.read(buf, cp))
                            return bad("truncated RLE tile");
                        c = codec_.readCPixel(buf);
                    } else {
                        std::uint8_t idx = 0;
                        if (!z.read(&idx, 1))
                            return bad("truncated palette RLE tile");
                        hasRun = (idx & 0x80) != 0;
                        idx &= 0x7F;
                        if (idx >= n)
                            return bad("palette index out of range");
                        c = palette[idx];
                    }
                    if (hasRun) {
                        std::uint8_t b = 255;
                        while (b == 255) {
                            if (!z.read(&b, 1))
                                return bad("truncated run length");
                            run += b;
                            if (run > total)
                                return bad("run exceeds tile");
                        }
                    }
                    if (run > total - done)
                        return bad("run exceeds tile");
                    for (std::uint32_t k = 0; k < run; ++k, ++done)
                        row(oy + done / tw)[ox + done % tw] = c;
                }
            } else {
                return bad("invalid tile subencoding");
            }
        }
    }
    if (!z.drain(cfg_.limits.maxZlibTrailingBytes))
        return bad("excess or corrupt trailing zlib data");
    progress_ = UINT32_MAX;
    return Step::Progress;
}

Session::Step Session::decodeTight() {
    REMOTEWM_READER();
    REMOTEWM_NEED(1);
    const unsigned ctl = r.u8();
    const unsigned type = ctl >> 4;
    const std::size_t tp = codec_.tpixel();
    auto bad = [this](const char* what) { return REMOTEWM_PROTO(std::string("Tight: ") + what); };
    auto applyResets = [&] {
        for (unsigned i = 0; i < 4; ++i)
            if (ctl & (1u << i))
                impl_->tight[i].reset();
    };
    if (rect_.w == 0 || rect_.h == 0)
        return bad("empty rectangle");
    if (type == 8) {  // fill
        REMOTEWM_NEED(tp);
        const Bgra c = codec_.readTPixel(r.take(tp));
        rpos_ += r.pos;
        applyResets();
        fill(rect_.x, rect_.y, rect_.w, rect_.h, c);
        progress_ = UINT32_MAX;
        return Step::Progress;
    }
    if (type == 9)
        return decodeTightJpeg(ctl);
    if (type > 9)
        return bad("invalid compression control");
    const unsigned stream = type & 3;
    unsigned filter = 0;
    if (type & 4) {
        REMOTEWM_NEED(1);
        filter = r.u8();
    }
    Bgra palette[256];
    unsigned palN = 0;
    std::size_t rowBytes = static_cast<std::size_t>(rect_.w) * tp;
    if (filter == 1) {
        REMOTEWM_NEED(1);
        palN = r.u8() + 1u;
        REMOTEWM_NEED(palN * tp);
        for (unsigned i = 0; i < palN; ++i)
            palette[i] = codec_.readTPixel(r.take(tp));
        rowBytes = palN <= 2 ? (static_cast<std::size_t>(rect_.w) + 7) / 8 : rect_.w;
    } else if (filter == 2) {
        return failWith(FailureKind::Unsupported, ErrorCode::ProtocolError, "Tight gradient filter is not supported");
    } else if (filter != 0) {
        return bad("unknown filter");
    }
    const std::uint64_t dataLen = static_cast<std::uint64_t>(rowBytes) * rect_.h;
    const std::uint8_t* rawData = nullptr;
    const std::uint8_t* zData = nullptr;
    std::size_t zLen = 0;
    if (dataLen < 12) {
        REMOTEWM_NEED(static_cast<std::size_t>(dataLen));
        rawData = r.take(static_cast<std::size_t>(dataLen));
    } else {
        std::uint32_t len = 0;
        REMOTEWM_NEED(1);
        std::uint8_t b = r.u8();
        len = b & 0x7F;
        if (b & 0x80) {
            REMOTEWM_NEED(1);
            b = r.u8();
            len |= static_cast<std::uint32_t>(b & 0x7F) << 7;
            if (b & 0x80) {
                REMOTEWM_NEED(1);
                len |= static_cast<std::uint32_t>(r.u8()) << 14;
            }
        }
        if (len > cfg_.limits.maxCompressedBlock)
            return failWith(FailureKind::LimitExceeded, ErrorCode::ResourceExhausted, "Tight block too large");
        REMOTEWM_NEED(len);
        zData = r.take(len);
        zLen = len;
    }
    rpos_ += r.pos;
    applyResets();
    Inflater& z = impl_->tight[stream];
    if (zData && !z.setInput(zData, zLen))
        return failWith(FailureKind::LimitExceeded, ErrorCode::ResourceExhausted, "zlib init failed");
    auto& scratch = impl_->scratch;
    if (scratch.size() < rowBytes)
        scratch.resize(rowBytes);
    for (std::uint32_t j = 0; j < rect_.h; ++j) {
        const std::uint8_t* src;
        if (rawData)
            src = rawData + static_cast<std::size_t>(j) * rowBytes;
        else {
            if (!z.read(scratch.data(), rowBytes))
                return bad("truncated or corrupt zlib data");
            src = scratch.data();
        }
        Bgra* dst = row(rect_.y + j) + rect_.x;
        if (filter == 0) {
            for (std::uint32_t i = 0; i < rect_.w; ++i)
                dst[i] = codec_.readTPixel(src + i * tp);
        } else if (palN <= 2) {
            for (std::uint32_t i = 0; i < rect_.w; ++i) {
                const unsigned idx = (src[i / 8] >> (7 - (i % 8))) & 1u;
                if (idx >= palN)
                    return bad("palette index out of range");
                dst[i] = palette[idx];
            }
        } else {
            for (std::uint32_t i = 0; i < rect_.w; ++i) {
                if (src[i] >= palN)
                    return bad("palette index out of range");
                dst[i] = palette[src[i]];
            }
        }
    }
    if (zData && !z.drain(cfg_.limits.maxZlibTrailingBytes))
        return bad("excess or corrupt trailing zlib data");
    progress_ = UINT32_MAX;
    return Step::Progress;
}

}  // namespace remotewm::rfb

namespace remotewm::rfb {

// Tight "JPEG" compression: compact length + a baseline JPEG of exactly the rectangle's size. Only
// reachable when a quality level was advertised, which requires libturbojpeg (design §40.1).
Session::Step Session::decodeTightJpeg(unsigned ctl) {
    if (!jpegAdvertised_)
        return failWith(FailureKind::Unsupported, ErrorCode::ProtocolError,
                        "Tight JPEG sent although no quality level was advertised");
#ifndef REMOTEWM_RFB_HAVE_TURBOJPEG
    (void)ctl;
    return failWith(FailureKind::Unsupported, ErrorCode::ProtocolError, "Tight JPEG is not supported by this build");
#else
    Reader r{in_.data() + rpos_, in_.size() - rpos_};
    r.pos = 1;  // control byte (presence checked by decodeTight)
    auto bad = [this](const std::string& what) { return REMOTEWM_PROTO("Tight JPEG: " + what); };
    std::uint32_t len = 0;
    REMOTEWM_NEED(1);
    std::uint8_t b = r.u8();
    len = b & 0x7F;
    if (b & 0x80) {
        REMOTEWM_NEED(1);
        b = r.u8();
        len |= static_cast<std::uint32_t>(b & 0x7F) << 7;
        if (b & 0x80) {
            REMOTEWM_NEED(1);
            len |= static_cast<std::uint32_t>(r.u8()) << 14;
        }
    }
    if (len > cfg_.limits.maxCompressedBlock)
        return failWith(FailureKind::LimitExceeded, ErrorCode::ResourceExhausted, "Tight JPEG block too large");
    REMOTEWM_NEED(len);
    const std::uint8_t* jpeg = r.take(len);
    rpos_ += r.pos;
    for (unsigned i = 0; i < 4; ++i)
        if (ctl & (1u << i))
            impl_->tight[i].reset();
    if (!impl_->jpeg)
        impl_->jpeg = tjInitDecompress();
    if (!impl_->jpeg)
        return failWith(FailureKind::LimitExceeded, ErrorCode::ResourceExhausted, "JPEG decoder unavailable");
    int w = 0, h = 0, subsamp = 0, colourspace = 0;
    if (len == 0 || tjDecompressHeader3(impl_->jpeg, jpeg, len, &w, &h, &subsamp, &colourspace) != 0)
        return bad("invalid header");
    // The image must be exactly the rectangle: no scaling, no decode into a buffer sized by the server.
    if (w != rect_.w || h != rect_.h)
        return bad("image size differs from the rectangle");
    auto& scratch = impl_->scratch;
    const std::size_t pitch = static_cast<std::size_t>(rect_.w) * 4;
    if (scratch.size() < pitch * rect_.h)
        scratch.resize(pitch * rect_.h);
    // Strict: a warning (truncated or corrupt entropy data) is a protocol violation, not a grey block.
    if (tjDecompress2(impl_->jpeg, jpeg, len, scratch.data(), w, static_cast<int>(pitch), h, TJPF_BGRA,
                      TJFLAG_ACCURATEDCT) != 0)
        return bad("corrupt image data");
    for (std::uint32_t j = 0; j < rect_.h; ++j) {
        Bgra* dst = row(rect_.y + j) + rect_.x;
        std::memcpy(dst, scratch.data() + j * pitch, pitch);
        for (std::uint32_t i = 0; i < rect_.w; ++i)
            dst[i] |= 0xFF000000u;
    }
    ++stats_.rectsTightJpeg;
    progress_ = UINT32_MAX;
    return Step::Progress;
#endif
}

}  // namespace remotewm::rfb
