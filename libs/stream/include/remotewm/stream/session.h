// Stream session logic on top of a Transport: sender (remotewm-host side) and receiver (remotewm-stream-worker side).
// Both are single-threaded (the transport's thread). See libs/stream/README.md for the policies and why.
#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "remotewm/stream/codec.h"
#include "remotewm/stream/packetizer.h"
#include "remotewm/stream/transport.h"
#include "remotewm/stream/wire.h"

namespace remotewm::stream {

// ======================================================= sender ===================================================
struct SenderCallbacks {
    std::function<void(const InputEvent&)> inject;               // inject one event now (XTest on Linux)
    std::function<void()> keyframeRequested;                     // next frame must be decodable on its own
    std::function<void(std::span<const std::uint32_t>)> resync;  // tile codecs: frames the receiver lost
    std::function<void(const Config&)> configChanged;
};

struct SenderStats {
    std::uint64_t framesSent = 0, bytesSent = 0, repairShards = 0, nacks = 0, keyRequests = 0, inputEvents = 0;
    std::uint32_t lossPpm = 0;
    std::uint64_t rttNs = 0;
};

class SenderSession {
public:
    SenderSession(Transport& t, SenderCallbacks cb);
    void onMessage(std::span<const std::uint8_t> msg);
    // Hands an encoded frame (envelope + payload) to the network; returns its wire id.
    std::uint32_t submit(Codec codec, bool keyframe, std::vector<std::uint8_t> bytes);
    std::uint32_t peekNextFrameId() const noexcept { return nextFrameId_; }
    void setCursorPosition(std::int32_t x, std::int32_t y, bool visible);
    void setCursorShape(std::uint16_t w, std::uint16_t h, std::uint16_t hotX, std::uint16_t hotY,
                        std::vector<std::uint8_t> bgra);
    // ADR 0014 console state (kStatusConsoleMask bits); a change is sent at once.
    void setConsoleFlags(std::uint8_t flags) {
        flags &= kStatusConsoleMask;
        if (flags != consoleFlags_) {
            consoleFlags_ = flags;
            statusDue_ = true;
        }
    }
    void setGeometry(std::uint32_t w, std::uint32_t h) {
        width_ = w;
        height_ = h;
    }
    void tick(std::uint64_t now);
    std::uint64_t nextTimeoutNs() const;
    std::uint64_t lastInjectedSeq() const noexcept { return injectedSeq_; }
    std::uint64_t lastInjectNs() const noexcept { return injectNs_; }
    std::uint64_t lastPeerMessageNs() const noexcept { return lastPeerNs_; }  // 0 = none yet
    const SenderStats& stats() const noexcept { return stats_; }

private:
    void sendStatus(std::uint64_t now);
    void sendCursorShape();
    Transport& t_;
    SenderCallbacks cb_;
    std::deque<OutgoingFrame> recent_;  // for NACK repair (bounded by count and age)
    std::uint32_t nextFrameId_ = 1;
    std::uint32_t keySerialSeen_ = 0, configSerial_ = 0;
    std::uint32_t lossPpm_ = 0;
    std::uint64_t injectedSeq_ = 0, injectNs_ = 0, lastPeerNs_ = 0;
    std::uint64_t echoClientNs_ = 0, echoRecvNs_ = 0, lastStatusNs_ = 0, lastShapeNs_ = 0;
    std::int32_t cursorX_ = 0, cursorY_ = 0;
    bool cursorVisible_ = true, statusDue_ = false;
    std::uint8_t consoleFlags_ = 0;
    std::uint32_t width_ = 0, height_ = 0;
    struct Shape {
        std::uint16_t w = 0, h = 0, hx = 0, hy = 0;
        std::uint32_t serial = 0;
        std::vector<std::uint8_t> bgra;
    } shape_;
    std::uint32_t shapeAcked_ = 0;
    SenderStats stats_;
};

// ====================================================== receiver ==================================================
struct FrameTiming {
    std::uint32_t frameId = 0;
    Codec codec = Codec::None;
    bool keyframe = false;
    std::uint32_t bytes = 0, fragments = 0, recovered = 0, nackRounds = 0;
    // sender clock
    std::uint64_t damageNs = 0, captureNs = 0, encodeDoneNs = 0, firstSendNs = 0, lastSendNs = 0;
    std::uint64_t inputSeq = 0, inputInjectNs = 0;
    // receiver clock
    std::uint64_t firstRecvNs = 0, completeNs = 0, decodeStartNs = 0, decodeDoneNs = 0, convertNs = 0, publishNs = 0;
    std::uint64_t readbackNs = 0;  // GPU surface to CPU memory, part of conversion
};

class FrameSink {
public:
    virtual ~FrameSink() = default;
    // A BGRX buffer of exactly w x h. `preserve`: it must hold the latest published pixels (tile codecs patch it);
    // otherwise its content is undefined (video codecs rewrite every pixel; saves a frame-sized copy).
    virtual std::optional<DecodeTarget> beginFrame(std::uint32_t w, std::uint32_t h, bool preserve) = 0;
    // Publishes the buffer from beginFrame(); fills timing.publishNs.
    virtual void publish(const DecodeResult& r, FrameTiming& timing) = 0;
    virtual void cursorShape(std::uint16_t w, std::uint16_t h, std::uint16_t hotX, std::uint16_t hotY,
                             std::span<const std::uint8_t> bgra) = 0;
    virtual void cursorPosition(std::int32_t x, std::int32_t y, bool visible) = 0;
    // ADR 0014: the endpoint's console state changed (kStatusConsoleMask bits of Status.flags).
    virtual void consoleState(std::uint8_t /*flags*/) {}
};

struct ReceiverConfig {
    Config request;  // codec / fps / bitrate asked of the sender
    bool hardwareDecode = true;
    std::string device = "/dev/dri/renderD128";
    std::uint32_t decodeThreads = 4;
    bool inputReliable = false;  // transport delivers Input reliably (QUIC stream): no app redundancy
    bool configReliable = false;
};

struct ReceiverStats {
    std::uint64_t framesDecoded = 0, framesDropped = 0, decodeErrors = 0, keyRequests = 0;
    std::uint64_t inputSent = 0, inputResent = 0, inputAcked = 0;
    std::uint64_t lastInputAckLatencyNs = 0;  // event entered worker -> Status ack received
    std::uint64_t rttNs = 0;
    std::uint64_t decodeNsTotal = 0;
    ReassemblerStats reassembly;
};

class ReceiverSession {
public:
    ReceiverSession(Transport& t, ReceiverConfig cfg, FrameSink& sink);
    void onMessage(std::span<const std::uint8_t> msg);
    void sendInput(InputEvent e);  // seq assigned here
    void requestKeyframe();
    void tick(std::uint64_t now);
    std::uint64_t nextTimeoutNs() const;
    void setTimingCallback(std::function<void(const FrameTiming&)> cb) { onTiming_ = std::move(cb); }
    ReceiverStats stats() const;
    std::string decoderName() const { return decoder_ ? decoder_->describe() : std::string(); }
    std::uint32_t width() const noexcept { return width_; }
    std::uint32_t height() const noexcept { return height_; }

private:
    void onVideo(const VideoFragment& f, std::uint64_t now);
    void deliverReady(std::uint64_t now);
    void decodeFrame(CompleteFrame& f, const FrameEnvelope& env, std::uint64_t now);
    void sendFeedback(std::uint64_t now, std::vector<Nack> nacks, std::vector<std::uint32_t> lost);
    void transmitInput(std::uint64_t now, bool all);
    std::uint64_t gapDeadlineNs() const;

    Transport& t_;
    ReceiverConfig cfg_;
    FrameSink& sink_;
    Reassembler reasm_;
    std::map<std::uint32_t, CompleteFrame> ready_;
    std::uint32_t lastApplied_ = 0;
    bool waitingForKey_ = true;
    std::uint64_t gapSinceNs_ = 0;
    std::unique_ptr<Decoder> decoder_;
    Codec decoderCodec_ = Codec::None;
    std::uint32_t width_ = 0, height_ = 0;
    std::uint32_t keySerial_ = 1;  // the first frame must be a keyframe: ask from the start
    std::uint64_t lastKeyRequestNs_ = 0;
    std::vector<std::uint32_t> pendingLost_;
    // input
    std::deque<InputEvent> unacked_;
    std::uint64_t nextSeq_ = 1, sentUpTo_ = 0, lastInputTxNs_ = 0;
    // status / rtt
    std::uint64_t echoServerNs_ = 0, echoRecvNs_ = 0, lastFeedbackNs_ = 0, srttNs_ = 0;
    std::uint32_t configAcked_ = 0;
    std::uint64_t lastConfigTxNs_ = 0;
    // cursor
    std::uint32_t cursorSerial_ = 0, cursorAssembling_ = 0, cursorAck_ = 0;
    int consoleSeen_ = -1;  // console bits of the last Status (ADR 0014); -1: report the first one too
    std::vector<std::uint8_t> cursorBuf_;
    std::vector<bool> cursorChunks_;
    CursorChunk cursorHdr_;
    ReceiverStats stats_;
    std::function<void(const FrameTiming&)> onTiming_;
};

// 32-byte key file (raw or 64 hex chars). Refuses files readable by group/other or not owned by the caller.
Result<std::vector<std::uint8_t>> readKeyFile(const std::string& path);
remotewm::Status writeNewKeyFile(const std::string& path);  // O_EXCL, 0600, random 32 bytes (hex)

}  // namespace remotewm::stream
