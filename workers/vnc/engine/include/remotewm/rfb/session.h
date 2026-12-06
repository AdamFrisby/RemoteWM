// Sans-IO RFB 3.8 client state machine (RFC 6143 + community rfbproto extensions).
// Feed it server bytes; it writes client bytes to output() and pixels to an IFrameSink.
// Not thread-safe: drive it from one thread (see client.h for the threaded driver).
#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "remotewm/rfb/types.h"

namespace remotewm::rfb {

struct SessionConfig {
    SecurityPolicy policy;
    Limits limits;
    Pacing pacing;
    bool shared = true;                   // ClientInit shared flag
    bool requestCanonicalFormat = true;   // false: keep the server's native format and convert
    std::vector<std::int32_t> encodings;  // empty = default preference list (+ JPEG quality, see below)
    // Tight JPEG quality level (0..9) appended to the DEFAULT encoding list when the engine was built
    // with libturbojpeg; -1 = lossless only. An explicit `encodings` list is sent as given, except that
    // quality levels are removed when JPEG cannot be decoded (never advertise what we cannot honour).
    int jpegQuality = 8;
    std::chrono::milliseconds handshakeTimeout{15000};
    // A SetDesktopSize request the server has not answered after this long is settled as Timeout.
    std::chrono::milliseconds desktopSizeTimeout{5000};
    VisibilityTier initialTier = VisibilityTier::Focused;
    // Apple schemes: once the credentials are on the wire, macOS may hold the login until the person at the Mac
    // approves it (or its login window is ready). After `approvalNotice` of waiting the session reports
    // ISessionEvents::waitingForServerApproval and keeps waiting up to `approvalTimeout` (instead of the
    // handshake timeout) before failing with Timeout.
    std::chrono::milliseconds approvalNotice{3000};
    std::chrono::milliseconds approvalTimeout{120000};
};

std::vector<std::int32_t> defaultEncodings();
bool jpegAvailable() noexcept;  // built with libturbojpeg
std::string latin1ToUtf8(std::span<const std::uint8_t>);
std::string utf8ToLatin1(std::string_view utf8);  // unrepresentable code points become '?'

class Session {
public:
    using Clock = std::chrono::steady_clock;

    Session(SessionConfig config, IFrameSink& sink, ISessionEvents& events);
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Transport facts decide the security policy outcome.
    void start(Clock::time_point now, bool peerIsLoopback, bool transportAlreadyEncrypted = false);

    Status feed(std::span<const std::uint8_t> data, Clock::time_point now);
    Status tick(Clock::time_point now);
    std::optional<Clock::time_point> nextDeadline() const;
    void transportClosed(std::string_view reason);

    std::vector<std::uint8_t>& output() noexcept { return out_; }
    // VeNCrypt: when set, the driver must wrap the transport in TLS (after flushing output()),
    // then call tlsEstablished() once the handshake completes, or tlsFailed().
    std::optional<TlsRequest> takeTlsRequest();
    Status tlsEstablished(const CertificateInfo& peer, Clock::time_point now);
    void tlsFailed(std::string_view reason);

    // Input / control. Ignored (returning Unavailable) unless Running.
    Status sendKey(std::uint32_t keysym, bool down);
    Status sendPointer(std::uint16_t x, std::uint16_t y, std::uint8_t buttonMask);
    Status clientCutText(std::string_view utf8);
    Status releaseAll();  // key-up for every tracked keysym and button release (design §26.7)
    // SetDesktopSize. An error means nothing was sent: Unavailable (not running, or a request is still
    // outstanding), Unsupported (no ExtendedDesktopSize from the server), InvalidArgument (size outside
    // limits). A sent request is settled through ISessionEvents::desktopSizeRequestSettled. Without `now`
    // the timeout counts from the last time the session saw the clock (feed/tick).
    Status requestDesktopSize(std::uint16_t width, std::uint16_t height, Clock::time_point now);
    Status requestDesktopSize(std::uint16_t width, std::uint16_t height) {
        return requestDesktopSize(width, height, lastNow_);
    }
    bool desktopSizeRequestOutstanding() const noexcept { return resizePending_; }
    void setVisibilityTier(VisibilityTier tier, Clock::time_point now);
    // Caps the update-request rate (SetVisibility.target_fps). Non-zero replaces the tier's default
    // spacing with 1/fps measured request-to-request; 0 returns to the tier default. A hidden session
    // without keepalive stays suppressed whatever the target.
    void setTargetFps(std::uint32_t fps, Clock::time_point now);
    void requestFullRefresh(Clock::time_point now);

    SessionState state() const noexcept { return state_; }
    const Failure& failure() const noexcept { return failure_; }
    const Capabilities& capabilities() const noexcept { return caps_; }
    const Stats& stats() const noexcept { return stats_; }
    std::size_t pressedKeyCount() const noexcept { return pressed_.size(); }

    // Test/fuzz hook: skip the handshake and enter Running with the given geometry/format.
    Status debugForceRunning(std::uint16_t width, std::uint16_t height, const PixelFormat& wireFormat,
                             Clock::time_point now);

private:
    struct Impl;
    enum class Step { Progress, NeedMore, Fail };
    enum class Phase {
        Idle,
        Version,
        SecurityTypes,
        SecurityType33,
        FailReason,
        VncChallenge,
        VeNCryptVersion,
        VeNCryptAck,
        VeNCryptSubtypes,
        VeNCryptSubAck,
        WaitTls,
        AppleDhParams,
        AppleRsaKey,
        AppleRsaAck,
        SecurityResult,
        ServerInit,
        Running,
        Dead
    };
    enum class Sub { Message, RectHeader, RectBody, ExtDesktopSize, CursorBody };

    Step step(Clock::time_point now);
    Step failWith(FailureKind kind, ErrorCode code, std::string message);
    void setState(SessionState s);
    void put8(std::uint8_t v) { out_.push_back(v); }
    void put16(std::uint16_t v);
    void put32(std::uint32_t v);
    void putBytes(const void* p, std::size_t n);

    Step stepVersion();
    Step stepSecurityTypes();
    Step stepSecurityType33();
    Step stepFailReason();
    Step stepVncChallenge();
    Step stepVeNCryptVersion();
    Step stepVeNCryptAck();
    Step stepVeNCryptSubtypes();
    Step stepVeNCryptSubAck();
    Step stepAppleDhParams();
    Step stepAppleRsaKey();
    Step stepAppleRsaAck();
    bool appleCredentials(Credentials& creds);  // false: failed (failure recorded)
    void armApprovalWait();
    Step stepSecurityResult();
    Step stepServerInit(Clock::time_point now);
    Step stepMessage();
    Step stepRectHeader(Clock::time_point now);
    Step stepRectBody(Clock::time_point now);
    Step stepExtDesktopSize(Clock::time_point now);
    Step stepCursor(Clock::time_point now);
    Step decodeRaw();
    Step decodeCopyRect();
    Step decodeRre();
    Step decodeHextile();
    Step decodeZrle();
    Step decodeTight();
    Step decodeTightJpeg(unsigned ctl);
    Step extendedClipboardMessage(const std::uint8_t* data, std::size_t size);
    void sendExtendedClipboard(std::uint32_t flags, std::span<const std::uint8_t> payload);
    void wipePendingClipboard() noexcept;

    Step beginSecurity(std::uint8_t type);
    Step afterSecurityChosenInner();  // start inner auth for scheme_
    Step proceedAfterAuthSent();
    void sendClientInit();
    Step enterRunning(Clock::time_point now);
    Step applyResize(std::uint32_t w, std::uint32_t h);
    void settleResize(bool applied, Status status, std::uint16_t serverStatus);
    void resizeObserved(bool replyToClient);
    Step rectDone(Clock::time_point now, bool damaged);
    void frameDone(Clock::time_point now);
    void sendUpdateRequest(bool incremental, Clock::time_point now);
    void updateContinuous(Clock::time_point now);  // enable/disable server-pushed updates for the current tier
    void sendEnableContinuous(bool enable);
    void sendSetEncodings();
    void sendSetPixelFormat(const PixelFormat&);
    std::chrono::microseconds tierInterval() const;
    Bgra* row(std::uint32_t y) noexcept;
    void fill(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, Bgra c) noexcept;
    bool plaintextAllowed() const noexcept;

    SessionConfig cfg_;
    IFrameSink& sink_;
    ISessionEvents& events_;
    std::unique_ptr<Impl> impl_;  // zlib streams, scratch buffers

    SessionState state_ = SessionState::Idle;
    Phase phase_ = Phase::Idle;
    Sub sub_ = Sub::Message;
    Failure failure_;
    Capabilities caps_;
    Stats stats_;

    std::vector<std::uint8_t> in_;
    std::size_t rpos_ = 0;
    std::uint64_t skip_ = 0;
    std::vector<std::uint8_t> out_;

    bool loopback_ = false, encrypted_ = false;
    int minor_ = 8;
    SecurityScheme scheme_ = SecurityScheme::None;
    FailureKind pendingFailKind_ = FailureKind::ServerRefused;
    std::optional<TlsRequest> tlsRequest_;
    Clock::time_point startedAt_{};
    // Apple login approval wait (see SessionConfig::approvalTimeout)
    bool approvalArmed_ = false, approvalNotified_ = false;
    Clock::time_point authSentAt_{};

    // Framebuffer
    FrameBufferView fb_;
    std::uint32_t fbW_ = 0, fbH_ = 0;
    PixelCodec codec_;

    // Update parsing
    std::uint32_t rectsLeft_ = 0;
    bool untilLastRect_ = false;
    Rect rect_;
    std::int32_t rectEnc_ = 0;
    std::uint32_t progress_ = 0;   // rows (Raw), tiles (Hextile), sub-rects left (RRE)
    bool rectHeaderDone_ = false;  // RRE
    Bgra hexBg_ = 0, hexFg_ = 0;
    struct Screen {
        std::uint32_t id, flags;
        std::uint16_t x, y, w, h;
    };
    std::vector<Screen> screens_;
    bool resizePending_ = false;  // one SetDesktopSize awaits its answer
    std::uint16_t resizeReqW_ = 0, resizeReqH_ = 0;
    Clock::time_point resizeDeadline_{};
    Clock::time_point lastNow_{};

    // Scheduling
    VisibilityTier tier_ = VisibilityTier::Focused;
    bool requestOutstanding_ = false;
    bool needFull_ = false;
    std::optional<Clock::time_point> nextRequestAt_;
    std::uint32_t targetFps_ = 0;  // 0 = tier default pacing
    Clock::time_point lastRequestAt_{};
    // ContinuousUpdates + Fence (rfbproto): the server pushes updates as damage happens instead of answering one
    // FramebufferUpdateRequest per frame. Used for the focused tier at the full rate only; other tiers keep
    // request pacing (their frame-rate caps).
    bool fenceAdvertised_ = false, cuAdvertised_ = false;
    bool cuServer_ = false;     // server announced support (EndOfContinuousUpdates after our SetEncodings)
    bool cuActive_ = false;     // we enabled it and have not disabled it
    bool cuDisabling_ = false;  // disable sent, waiting for EndOfContinuousUpdates

    // Extended clipboard (UTF-8). `clipPending_` is the text we announced with `notify` and hand over
    // when the server asks for it; wiped when replaced, superseded by the server's clipboard, or at exit.
    bool extClipAdvertised_ = false, extClipActive_ = false;
    std::uint32_t extClipServerFlags_ = 0;
    std::string clipPending_;
    bool clipPendingValid_ = false;
    bool jpegAdvertised_ = false;

    // Input tracking
    std::set<std::uint32_t> pressed_;
    std::uint8_t buttonMask_ = 0;
    std::uint16_t ptrX_ = 0, ptrY_ = 0;
};

}  // namespace remotewm::rfb
