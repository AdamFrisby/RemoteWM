// Platform-independent sender loop of the native stream (ADR 0013): capture/encode thread + network thread around
// a CaptureSource (X11 XDamage+XShm in tools/stream-host, DXGI Desktop Duplication in remotewm-host for Windows) and an
// input injector callback. Extracted from the remotewm-stream-host prototype; behaviour is unchanged:
//
//   capture/encode thread  waits for damage, reads back only damaged pixels, encodes. ONE frame in flight: while a
//                          frame is being encoded, new damage accumulates and is folded into the next capture.
//   network thread         owns the transport and the session; injects input the moment it arrives and acks it.
// Frames cross threads through a mailbox (mutex + waker), never a queue deeper than what one encode produced.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/stream/codec.h"
#include "remotewm/stream/session.h"
#include "remotewm/stream/transport.h"

namespace remotewm::stream {

struct CursorImage {
    std::uint16_t width = 0, height = 0, hotX = 0, hotY = 0;
    std::vector<std::uint8_t> bgra;  // premultiplied, width*height*4
    std::uint32_t serial = 0;
};

// Wakes a thread blocked in Waker::wait / a poll on fd(): eventfd on Linux, a loopback UDP socket pair on Windows.
class Waker {
public:
    Waker();
    ~Waker();
    Waker(const Waker&) = delete;
    Waker& operator=(const Waker&) = delete;
    void wake() const;
    void drain() const;
    int fd() const noexcept { return rfd_; }  // pollable (POLLIN while woken)
    bool valid() const noexcept { return rfd_ >= 0; }

private:
    int rfd_ = -1, wfd_ = -1;
};

// A desktop capture. Called only from the capture thread, except wake() (any thread).
class CaptureSource {
public:
    virtual ~CaptureSource() = default;
    virtual std::uint32_t width() const = 0;
    virtual std::uint32_t height() const = 0;
    // Processes pending OS events (damage, cursor). Returns true if damage is pending.
    virtual bool pump() = 0;
    virtual bool damagePending() const = 0;
    virtual std::uint64_t firstDamageNs() const = 0;  // when the pending damage was first seen (CLOCK_MONOTONIC)
    virtual void markAllDamaged() = 0;
    // Reads back the pending damage into frame() and returns the rectangles (full: the whole frame changed).
    virtual std::vector<Rect> capture(bool& full) = 0;
    virtual const std::uint8_t* frame() const = 0;  // BGRX, top-down
    virtual std::uint32_t stride() const = 0;
    virtual std::optional<CursorImage> takeCursorShape() = 0;
    virtual bool pointer(std::int32_t& x, std::int32_t& y) = 0;
    virtual bool cursorVisible() const { return true; }
    // Blocks until OS events may be pending, `waker` fired, or `timeoutNs` passed.
    virtual void wait(std::uint64_t timeoutNs, const Waker& waker) = 0;
    virtual std::string describe() const = 0;
    // The desktop geometry changed (resolution / display mode): the sender restarts the encoder.
    virtual bool geometryChanged() { return false; }
    // ADR 0014: the endpoint's console state as kStatus* console bits (secure desktop, logon screen, locked, withheld).
    virtual std::uint8_t consoleFlags() const { return 0; }
};

struct SenderOptions {
    EncoderConfig enc;  // width/height are taken from the capture
    std::uint32_t maxFps = 240;
    bool verbose = false;
    // Session mode (product use): the sender serves exactly one client and returns when that client has been
    // silent for `peerSilenceNs`, or when no client completed the handshake within `firstPeerTimeoutNs`.
    bool sessionMode = false;
    std::uint64_t firstPeerTimeoutNs = 20'000'000'000ull;
    std::uint64_t peerSilenceNs = 6'000'000'000ull;
    std::function<void(const std::string&)> log;  // diagnostic lines (stderr in the tools)
};

enum class SenderExit { Stopped, TransportFailed, PeerGone, NoPeer, EncoderFailed };
const char* toString(SenderExit) noexcept;

// Runs the sender until `stop` turns true (or the session ends in session mode). `inject` is called on the network
// thread for every input event, in order, exactly once.
SenderExit runSender(Transport& transport, CaptureSource& capture, std::function<void(const InputEvent&)> inject,
                     const SenderOptions& options, const std::atomic<bool>& stop);

}  // namespace remotewm::stream
