#include "remotewm/stream/session.h"

#include <algorithm>
#include <cstring>

namespace remotewm::stream {

namespace {
constexpr std::uint64_t kMs = 1'000'000ull;
constexpr std::size_t kRecentFrames = 32;
constexpr std::uint64_t kRecentAgeNs = 500 * kMs;
}  // namespace

// ======================================================= sender ===================================================
SenderSession::SenderSession(Transport& t, SenderCallbacks cb) : t_(t), cb_(std::move(cb)) {}

std::uint32_t SenderSession::submit(Codec codec, bool keyframe, std::vector<std::uint8_t> bytes) {
    OutgoingFrame f;
    f.id = nextFrameId_++;
    f.codec = codec;
    f.flags = keyframe ? kVideoFlagKeyframe : 0;
    f.bytes = std::move(bytes);
    f.queuedNs = nowNs();
    std::vector<std::vector<std::uint8_t>> msgs;
    Packetizer::packetize(f, lossPpm_, msgs);
    for (auto& m : msgs)
        (void)t_.send(Channel::Video, m, f.id);
    t_.flush();
    ++stats_.framesSent;
    stats_.bytesSent += f.bytes.size();
    recent_.push_back(std::move(f));
    while (recent_.size() > kRecentFrames || (recent_.size() > 1 && nowNs() - recent_.front().queuedNs > kRecentAgeNs))
        recent_.pop_front();
    return recent_.back().id;
}

void SenderSession::onMessage(std::span<const std::uint8_t> msg) {
    const auto type = peekType(msg);
    if (!type)
        return;
    const std::uint64_t now = nowNs();
    lastPeerNs_ = now;  // any authenticated message proves the client is alive (Feedback arrives every 10 ms)
    switch (*type) {
        case MsgType::Input: {
            auto ev = parseInput(msg);
            if (!ev)
                return;
            for (const auto& e : *ev) {
                if (e.seq <= injectedSeq_)
                    continue;  // redundant copy of an event already injected
                if (cb_.inject)
                    cb_.inject(e);
                injectedSeq_ = e.seq;
                injectNs_ = nowNs();
                ++stats_.inputEvents;
            }
            sendStatus(now);  // immediate ack: stops the client's redundancy and gives it an RTT sample
            t_.flush();
            break;
        }
        case MsgType::Feedback: {
            auto fb = parseFeedback(msg);
            if (!fb)
                return;
            lossPpm_ = fb->lossPpm;
            stats_.lossPpm = lossPpm_;
            echoClientNs_ = fb->clientNs;
            echoRecvNs_ = now;
            if (fb->echoServerNs && now > fb->echoServerNs + fb->echoHoldNs)
                stats_.rttNs = now - fb->echoServerNs - fb->echoHoldNs;
            if (fb->keyRequestSerial != keySerialSeen_) {
                keySerialSeen_ = fb->keyRequestSerial;
                ++stats_.keyRequests;
                if (cb_.keyframeRequested)
                    cb_.keyframeRequested();
            }
            if (!fb->lostFrames.empty() && cb_.resync)
                cb_.resync(fb->lostFrames);
            if (fb->cursorSerialAck == shape_.serial)
                shapeAcked_ = shape_.serial;
            std::vector<std::vector<std::uint8_t>> repair;
            for (const auto& n : fb->nacks) {
                for (auto& f : recent_)
                    if (f.id == n.frameId) {
                        Packetizer::repair(f, n.block, n.need, repair);
                        break;
                    }
                ++stats_.nacks;
            }
            stats_.repairShards += repair.size();
            for (auto& m : repair)
                (void)t_.send(Channel::Video, m);
            t_.flush();
            break;
        }
        case MsgType::Config: {
            auto c = parseConfig(msg);
            if (!c)
                return;
            if (c->serial != configSerial_) {
                configSerial_ = c->serial;
                if (cb_.configChanged)
                    cb_.configChanged(*c);
            }
            statusDue_ = true;
            break;
        }
        default:
            break;
    }
}

void SenderSession::sendStatus(std::uint64_t now) {
    StatusMsg s;
    s.flags = static_cast<std::uint8_t>((cursorVisible_ ? kStatusCursorVisible : 0) | consoleFlags_);
    s.cursorX = cursorX_;
    s.cursorY = cursorY_;
    s.cursorSerial = shape_.serial;
    s.configSerial = configSerial_;
    s.width = width_;
    s.height = height_;
    s.fecPermille = static_cast<std::uint32_t>(parityFor(32, lossPpm_) * 1000 / 32);
    s.inputAckSeq = injectedSeq_;
    s.inputAckInjectNs = injectNs_;
    s.serverNs = now;
    s.echoClientNs = echoClientNs_;
    s.echoHoldNs = echoClientNs_ ? now - echoRecvNs_ : 0;
    std::vector<std::uint8_t> m;
    serialize(m, s);
    (void)t_.send(Channel::Status, m);
    lastStatusNs_ = now;
    statusDue_ = false;
}

void SenderSession::setCursorPosition(std::int32_t x, std::int32_t y, bool visible) {
    if (x == cursorX_ && y == cursorY_ && visible == cursorVisible_)
        return;
    cursorX_ = x;
    cursorY_ = y;
    cursorVisible_ = visible;
    statusDue_ = true;
}

void SenderSession::setCursorShape(std::uint16_t w, std::uint16_t h, std::uint16_t hotX, std::uint16_t hotY,
                                   std::vector<std::uint8_t> bgra) {
    if (w == 0 || h == 0 || w > kMaxCursorDim || h > kMaxCursorDim || bgra.size() != std::size_t{w} * h * 4)
        return;
    shape_.w = w;
    shape_.h = h;
    shape_.hx = std::min<std::uint16_t>(hotX, w - 1);
    shape_.hy = std::min<std::uint16_t>(hotY, h - 1);
    shape_.bgra = std::move(bgra);
    ++shape_.serial;
    sendCursorShape();
}

void SenderSession::sendCursorShape() {
    if (!shape_.serial || shapeAcked_ == shape_.serial || !t_.established())
        return;
    for (std::size_t off = 0; off < shape_.bgra.size(); off += kCursorChunk) {
        CursorChunk c;
        c.width = shape_.w;
        c.height = shape_.h;
        c.hotX = shape_.hx;
        c.hotY = shape_.hy;
        c.serial = shape_.serial;
        c.offset = static_cast<std::uint32_t>(off);
        c.data =
            std::span<const std::uint8_t>(shape_.bgra.data() + off, std::min(kCursorChunk, shape_.bgra.size() - off));
        std::vector<std::uint8_t> m;
        serialize(m, c);
        (void)t_.send(Channel::Cursor, m);
    }
    lastShapeNs_ = nowNs();
    statusDue_ = true;
}

void SenderSession::tick(std::uint64_t now) {
    if (!t_.established())
        return;
    if (statusDue_ || now - lastStatusNs_ >= 20 * kMs)
        sendStatus(now);
    if (shape_.serial && shapeAcked_ != shape_.serial && now - lastShapeNs_ >= 50 * kMs)
        sendCursorShape();
    t_.flush();
}

std::uint64_t SenderSession::nextTimeoutNs() const {
    if (!t_.established())
        return UINT64_MAX;
    std::uint64_t t = statusDue_ ? 0 : lastStatusNs_ + 20 * kMs;
    if (shape_.serial && shapeAcked_ != shape_.serial)
        t = std::min(t, lastShapeNs_ + 50 * kMs);
    return t;
}

// ====================================================== receiver ==================================================
ReceiverSession::ReceiverSession(Transport& t, ReceiverConfig cfg, FrameSink& sink)
    : t_(t), cfg_(std::move(cfg)), sink_(sink) {}

ReceiverStats ReceiverSession::stats() const {
    ReceiverStats s = stats_;
    s.reassembly = reasm_.stats();
    s.rttNs = srttNs_;
    return s;
}

void ReceiverSession::requestKeyframe() {
    ++keySerial_;
    ++stats_.keyRequests;
    waitingForKey_ = !isTileCodec(decoderCodec_);
    lastKeyRequestNs_ = nowNs();
    sendFeedback(lastKeyRequestNs_, {}, {});
}

void ReceiverSession::onMessage(std::span<const std::uint8_t> msg) {
    const auto type = peekType(msg);
    if (!type)
        return;
    const std::uint64_t now = nowNs();
    switch (*type) {
        case MsgType::Video:
            if (auto f = parseVideo(msg))
                onVideo(*f, now);
            break;
        case MsgType::Status: {
            auto s = parseStatus(msg);
            if (!s)
                return;
            echoServerNs_ = s->serverNs;
            echoRecvNs_ = now;
            if (s->echoClientNs && now > s->echoClientNs + s->echoHoldNs) {
                const std::uint64_t sample = now - s->echoClientNs - s->echoHoldNs;
                srttNs_ = srttNs_ ? (srttNs_ * 7 + sample) / 8 : sample;
            }
            configAcked_ = s->configSerial;
            while (!unacked_.empty() && unacked_.front().seq <= s->inputAckSeq) {
                if (unacked_.size() == 1 || unacked_[1].seq > s->inputAckSeq)
                    stats_.lastInputAckLatencyNs = now - unacked_.front().tNs;
                unacked_.pop_front();
                ++stats_.inputAcked;
            }
            if (s->cursorSerial && s->cursorSerial == cursorSerial_) {
            }  // shape already applied
            sink_.cursorPosition(s->cursorX, s->cursorY, s->flags & kStatusCursorVisible);
            if (const int console = s->flags & kStatusConsoleMask; console != consoleSeen_) {
                consoleSeen_ = console;
                sink_.consoleState(static_cast<std::uint8_t>(console));
            }
            break;
        }
        case MsgType::CursorShape: {
            auto c = parseCursorChunk(msg);
            if (!c || c->serial == cursorSerial_)
                return;
            const std::size_t total = std::size_t{c->width} * c->height * 4;
            if (c->serial != cursorAssembling_ || cursorBuf_.size() != total) {
                if (c->serial < cursorAssembling_)
                    return;  // older shape still in flight
                cursorAssembling_ = c->serial;
                cursorHdr_ = *c;
                cursorBuf_.assign(total, 0);
                cursorChunks_.assign((total + kCursorChunk - 1) / kCursorChunk, false);
            }
            if (c->width != cursorHdr_.width || c->height != cursorHdr_.height)
                return;
            std::memcpy(cursorBuf_.data() + c->offset, c->data.data(), c->data.size());
            cursorChunks_[c->offset / kCursorChunk] = true;
            if (std::all_of(cursorChunks_.begin(), cursorChunks_.end(), [](bool b) { return b; })) {
                cursorSerial_ = c->serial;
                cursorAck_ = c->serial;
                sink_.cursorShape(cursorHdr_.width, cursorHdr_.height, cursorHdr_.hotX, cursorHdr_.hotY, cursorBuf_);
                sendFeedback(now, {}, {});
            }
            break;
        }
        default:
            break;
    }
}

void ReceiverSession::onVideo(const VideoFragment& f, std::uint64_t now) {
    auto done = reasm_.add(f, now);
    if (done) {
        if (done->id > lastApplied_)
            ready_.emplace(done->id, std::move(*done));
        deliverReady(now);
    }
}

std::uint64_t ReceiverSession::gapDeadlineNs() const {
    // Time we wait for a missing earlier frame (NACK repair) before giving up and asking for a keyframe:
    // a few RTTs, at least 8 ms so a LAN repair always fits, at most 60 ms.
    return std::clamp<std::uint64_t>(4 * srttNs_ + 4 * kMs, 8 * kMs, 60 * kMs);
}

void ReceiverSession::deliverReady(std::uint64_t now) {
    while (!ready_.empty()) {
        auto it = ready_.begin();
        CompleteFrame& f = it->second;
        auto env = parseEnvelope(f.bytes);
        if (!env || env->codec != f.codec) {  // authenticated but malformed: drop, resync
            ready_.erase(it);
            ++stats_.decodeErrors;
            requestKeyframe();
            continue;
        }
        const bool key = f.flags & kVideoFlagKeyframe;
        const bool tiles = isTileCodec(f.codec);
        const bool inOrder = f.id == lastApplied_ + 1;
        if (tiles) {
            // Tile frames are self-contained per tile: apply now; earlier unfinished frames are given up and their
            // tiles re-sent by the sender with current content.
            if (!inOrder) {
                for (std::uint32_t id = lastApplied_ + 1; id < f.id && pendingLost_.size() < kMaxLostFrames; ++id)
                    pendingLost_.push_back(id);
                (void)reasm_.abandonUpTo(f.id - 1);
            }
        } else if (waitingForKey_ && !key) {
            ready_.erase(it);  // undecodable until the keyframe arrives
            ++stats_.framesDropped;
            continue;
        } else if (!inOrder && !key && !waitingForKey_) {
            if (!gapSinceNs_)
                gapSinceNs_ = now;
            if (now - gapSinceNs_ < gapDeadlineNs())
                return;  // wait for NACK repair of the missing frame
            (void)reasm_.abandonUpTo(f.id - 1);
            gapSinceNs_ = 0;
            requestKeyframe();
            continue;
        }
        gapSinceNs_ = 0;
        if (key && !tiles)
            (void)reasm_.abandonUpTo(f.id - 1);
        CompleteFrame frame = std::move(f);
        ready_.erase(it);
        decodeFrame(frame, *env, now);
        lastApplied_ = frame.id;
        // Anything older than what we just applied is useless now.
        while (!ready_.empty() && ready_.begin()->first <= lastApplied_)
            ready_.erase(ready_.begin());
    }
}

void ReceiverSession::decodeFrame(CompleteFrame& f, const FrameEnvelope& env, std::uint64_t now) {
    FrameTiming t;
    t.frameId = f.id;
    t.codec = f.codec;
    t.keyframe = f.flags & kVideoFlagKeyframe;
    t.bytes = static_cast<std::uint32_t>(f.bytes.size());
    t.fragments = f.fragments;
    t.recovered = f.recoveredShards;
    t.nackRounds = f.nackRounds;
    t.damageNs = env.damageNs;
    t.captureNs = env.captureNs;
    t.encodeDoneNs = env.encodeDoneNs;
    t.firstSendNs = f.firstSendNs;
    t.lastSendNs = f.lastSendNs;
    t.inputSeq = env.inputSeq;
    t.inputInjectNs = env.inputInjectNs;
    t.firstRecvNs = f.firstRecvNs;
    t.completeNs = f.completeNs;
    (void)now;
    if (!decoder_ || decoderCodec_ != f.codec || width_ != env.width || height_ != env.height) {
        if (!isTileCodec(f.codec) && !t.keyframe) {  // a new decoder needs a keyframe
            requestKeyframe();
            return;
        }
        auto d = makeDecoder(f.codec, env.width, env.height, cfg_.hardwareDecode, cfg_.device, cfg_.decodeThreads);
        if (!d) {
            ++stats_.decodeErrors;
            return;
        }
        decoder_ = std::move(*d);
        decoderCodec_ = f.codec;
        width_ = env.width;
        height_ = env.height;
        if (isTileCodec(f.codec) && !t.keyframe)
            requestKeyframe();  // a fresh tile canvas needs every tile once
    }
    auto target = sink_.beginFrame(width_, height_, isTileCodec(f.codec));
    if (!target)
        return;
    t.decodeStartNs = nowNs();
    auto r = decoder_->decode(std::span<const std::uint8_t>(f.bytes).subspan(kEnvelopeBytes), t.keyframe, *target);
    t.decodeDoneNs = nowNs();
    stats_.decodeNsTotal += t.decodeDoneNs - t.decodeStartNs;
    if (!r) {
        ++stats_.decodeErrors;
        requestKeyframe();
        return;
    }
    if (!r->produced)
        return;
    waitingForKey_ = false;
    t.convertNs = r->convertNs;
    t.readbackNs = r->readbackNs;
    sink_.publish(*r, t);
    ++stats_.framesDecoded;
    if (onTiming_)
        onTiming_(t);
}

void ReceiverSession::sendFeedback(std::uint64_t now, std::vector<Nack> nacks, std::vector<std::uint32_t> lost) {
    if (!t_.established())
        return;
    Feedback fb;
    fb.flags = waitingForKey_ ? kFeedbackWantKeyframe : 0;
    fb.lastCompleteFrame = lastApplied_;
    fb.keyRequestSerial = keySerial_;
    fb.cursorSerialAck = cursorAck_;
    fb.lossPpm = reasm_.stats().lossPpm;
    fb.clientNs = now;
    fb.echoServerNs = echoServerNs_;
    fb.echoHoldNs = echoServerNs_ ? now - echoRecvNs_ : 0;
    fb.nacks = std::move(nacks);
    fb.lostFrames = std::move(lost);
    std::vector<std::uint8_t> m;
    serialize(m, fb);
    (void)t_.send(Channel::Feedback, m);
    lastFeedbackNs_ = now;
}

void ReceiverSession::sendInput(InputEvent e) {
    e.seq = nextSeq_++;
    if (!e.tNs)
        e.tNs = nowNs();
    unacked_.push_back(e);
    while (unacked_.size() > 4096)
        unacked_.pop_front();  // peer gone; bounded
    ++stats_.inputSent;
    transmitInput(nowNs(), false);
    t_.flush();
}

void ReceiverSession::transmitInput(std::uint64_t now, bool resend) {
    if (!t_.established() || unacked_.empty())
        return;
    std::vector<InputEvent> batch;
    if (cfg_.inputReliable) {
        for (const auto& e : unacked_)
            if (e.seq > sentUpTo_ && batch.size() < kMaxInputEvents)
                batch.push_back(e);
        if (batch.empty())
            return;
    } else {
        // Redundancy: every Input message carries the oldest unacknowledged events (up to 32), so one lost datagram
        // costs nothing as long as the next one (or the resend timer) gets through.
        for (const auto& e : unacked_) {
            if (batch.size() == kMaxInputEvents)
                break;
            batch.push_back(e);
        }
        if (resend)
            ++stats_.inputResent;
    }
    std::vector<std::uint8_t> m;
    serialize(m, batch);
    (void)t_.send(Channel::Input, m);
    sentUpTo_ = std::max(sentUpTo_, batch.back().seq);
    lastInputTxNs_ = now;
}

std::uint64_t ReceiverSession::nextTimeoutNs() const {
    std::uint64_t t = lastFeedbackNs_ + 10 * kMs;
    if (!unacked_.empty() && !cfg_.inputReliable)
        t = std::min(t, lastInputTxNs_ + std::max<std::uint64_t>(kMs, srttNs_ * 5 / 4 + 500'000));
    if (!ready_.empty() && gapSinceNs_)
        t = std::min(t, gapSinceNs_ + gapDeadlineNs());
    if (reasm_.oldestIncomplete())
        t = std::min(t, nowNs() + kMs / 2);
    return t;
}

void ReceiverSession::tick(std::uint64_t now) {
    if (!t_.established())
        return;
    // Config until echoed.
    if (cfg_.request.serial && configAcked_ != cfg_.request.serial &&
        (lastConfigTxNs_ == 0 || (!cfg_.configReliable && now - lastConfigTxNs_ > 100 * kMs))) {
        std::vector<std::uint8_t> m;
        serialize(m, cfg_.request);
        (void)t_.send(Channel::Config, m);
        lastConfigTxNs_ = now;
    }
    // NACKs: a block is reported once it has been quiet for ~half an RTT (>= 0.3 ms), repeated every RTT.
    std::vector<Nack> nacks;
    const std::uint64_t quiet = std::max<std::uint64_t>(300'000, srttNs_ / 2);
    reasm_.collectNacks(now, quiet, std::max<std::uint64_t>(kMs, srttNs_ * 3 / 2), nacks);
    // Frames older than the repair budget are abandoned.
    for (std::uint32_t id : reasm_.expire(now, std::max<std::uint64_t>(gapDeadlineNs() * 2, 40 * kMs))) {
        if (isTileCodec(decoderCodec_)) {
            if (pendingLost_.size() < kMaxLostFrames)
                pendingLost_.push_back(id);
        } else if (!waitingForKey_)
            requestKeyframe();
    }
    deliverReady(now);
    // Keyframe still missing: the request travels in every Feedback (unreliable, but sent every 10 ms); if the
    // keyframe itself was lost beyond repair, ask for a NEW one (new serial) after a generous timeout.
    if (waitingForKey_ && now - lastKeyRequestNs_ > std::max<std::uint64_t>(150 * kMs, 6 * srttNs_))
        requestKeyframe();
    if (!nacks.empty() || !pendingLost_.empty() || now - lastFeedbackNs_ >= 10 * kMs)
        sendFeedback(now, std::move(nacks), std::exchange(pendingLost_, {}));
    if (!unacked_.empty() && !cfg_.inputReliable &&
        now - lastInputTxNs_ >= std::max<std::uint64_t>(kMs, srttNs_ * 5 / 4 + 500'000))
        transmitInput(now, true);
    t_.flush();
}

}  // namespace remotewm::stream
