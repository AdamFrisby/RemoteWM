// Minimal synthetic RFB 3.x server for deterministic tests (design M0.5, §39.7).
// Serves a deterministic test pattern, logs input, and can misbehave on request.
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "remotewm/rfb/pixel.h"

namespace remotewm::rfb::testing {

enum class Misbehaviour {
    None,
    ResizeMidStream,   // second update carries a DesktopSize change to half size
    OversizedRect,     // rectangle extends beyond the framebuffer
    TruncatedStream,   // closes the socket in the middle of a rectangle
    HugeCutText,       // ServerCutText claiming ~2 GiB
    ZlibBomb,          // ZRLE block inflating far beyond the rectangle
    HugeDimensions,    // ServerInit advertises 65535x65535
    HugeName,          // ServerInit name length 0x7fffffff
    UnknownSecurity,   // offers only security type 99
    GarbageVersion,    // greeting is not RFB
    StallHandshake,    // accepts and never speaks
    JpegWrongSize,     // Tight JPEG whose image is one pixel narrower than its rectangle (implies tightJpeg)
    JpegTruncated,     // Tight JPEG cut off in the middle of its entropy data (implies tightJpeg)
};

struct AuthAttempt {
    std::uint8_t securityType = 0;
    std::string username;            // as decrypted (Apple schemes)
    bool ok = false;
    bool paddingRandom = false;      // Apple: bytes after each NUL were not all zero
};

struct InputEvent {
    enum class Kind { Key, Pointer, CutText, SetDesktopSize, UpdateRequest, SetEncodings, SetPixelFormat } kind;
    std::uint32_t keysym = 0;
    bool down = false;
    std::uint16_t x = 0, y = 0, w = 0, h = 0;
    std::uint8_t buttons = 0;
    bool incremental = false;
    std::string text;
};

struct SyntheticServerOptions {
    std::uint16_t port = 0;  // 0 = ephemeral, loopback only
    std::uint16_t width = 320, height = 240;
    std::string version = "RFB 003.008\n";
    bool vncAuth = false;
    std::string password;            // VNC Authentication, or the macOS account password for Apple types 30/33
    // Security types offered to RFB 3.7+ clients, in order. Empty: {2} with vncAuth, else {1}. Supported here:
    // 1, 2, 30 (Apple Diffie-Hellman) and 33 (Apple RSA); anything else is offered but closes the connection
    // when chosen (e.g. 35/36, which a client must never pick).
    std::vector<std::uint8_t> securityTypes;
    std::string appleUsername;       // account name the Apple schemes accept (with `password`)
    std::uint16_t appleDhKeyBytes = 128;  // 128 = RFC 2409 group 2 (what macOS is reported to use), 256 = RFC 3526 group 14
    unsigned appleRsaBits = 2048;
    // Hold the (successful) SecurityResult, and so ServerInit, this long after the login (macOS waiting for the person at the Mac to approve).
    unsigned serverInitDelayMs = 0;
    // Before the first update, send messages a client never asked for but whose framing is known
    // (EndOfContinuousUpdates, ServerFence, xvp): a robust client skips them.
    bool sendExtensionMessages = false;
    std::int32_t forceEncoding = -1000;  // -1000 = first supported encoding in the client's list
    std::vector<std::int32_t> enabledEncodings = {0, 1, 2, 5, 7, 16};
    PixelFormat nativeFormat = PixelFormat::canonical();
    bool ignoreSetPixelFormat = false;
    bool animate = false;            // advance the pattern every 100 ms
    bool sendCursor = true;          // if the client advertises the Cursor pseudo-encoding
    bool extendedDesktopSize = true; // if the client advertises it
    bool allowResize = true;         // honour SetDesktopSize; false = refuse with resizeRefusalStatus
    // ExtendedDesktopSize status sent for a refused SetDesktopSize: 1 prohibited, 2 out of resources,
    // 3 invalid screen layout (anything else is passed through as given).
    std::uint16_t resizeRefusalStatus = 1;
    bool ignoreSetDesktopSize = false;  // read the request and never answer it
    // Non-zero: an accepted SetDesktopSize is answered (status 0) with this size instead of the requested one.
    std::uint16_t resizeGrantWidth = 0, resizeGrantHeight = 0;
    // Extended clipboard (UTF-8) when the client advertises the pseudo-encoding: caps on SetEncodings,
    // `request` after the client's `notify`, and the echo ("echo:<text>") travels back as
    // notify -> (client request) -> provide. false = legacy Latin-1 cut text only.
    bool extendedClipboard = true;
    // Tight rectangles with more than 256 colours are sent as JPEG (quality 95, 4:4:4) when the client
    // advertises a JPEG quality level. Lossy: pixels then only approximate patternPixel(). Needs
    // jpegSupported().
    bool tightJpeg = false;
    std::string desktopName = "remotewm-synthetic";
    Misbehaviour misbehave = Misbehaviour::None;
    bool verbose = false;            // log input events to stderr
};

// Deterministic pattern pixel (BGRA, alpha 0xFF) for frame `frame`.
Bgra patternPixel(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, std::uint32_t frame);

class SyntheticServer {
public:
    explicit SyntheticServer(SyntheticServerOptions options);
    ~SyntheticServer();
    static bool jpegSupported() noexcept;  // built with libturbojpeg
    bool start();  // binds 127.0.0.1 and spawns the accept thread
    void stop();
    std::uint16_t port() const noexcept { return port_; }
    std::vector<InputEvent> events() const;
    std::vector<AuthAttempt> authAttempts() const;
    std::size_t connectionsServed() const noexcept { return connections_.load(); }
    std::size_t jpegRectsSent() const noexcept { return jpegRects_.load(); }
    std::uint16_t currentWidth() const noexcept { return curW_.load(); }
    std::uint16_t currentHeight() const noexcept { return curH_.load(); }

private:
    void acceptLoop();
    void serve(int fd);
    void record(InputEvent e);

    SyntheticServerOptions opt_;
    int listenFd_ = -1;
    std::uint16_t port_ = 0;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<std::size_t> connections_{0}, jpegRects_{0};
    std::atomic<std::uint16_t> curW_{0}, curH_{0};
    mutable std::mutex mu_;
    std::vector<InputEvent> events_;
    std::vector<AuthAttempt> auth_;
};

}  // namespace remotewm::rfb::testing
