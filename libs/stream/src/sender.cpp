#include "remotewm/stream/sender.h"

#include <algorithm>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#endif

#include "remotewm/stream/packetizer.h"
#include "remotewm/stream/wire.h"

namespace remotewm::stream {

namespace {
constexpr std::uint64_t kBacklogPackets = 16;  // ~18 KB: less than one large frame

#ifdef _WIN32
using PollFd = WSAPOLLFD;
// WSAPoll has millisecond resolution; round up so a deadline is never polled early in a busy loop.
int pollFor(PollFd* p, unsigned n, std::uint64_t ns) {
    const int ms = static_cast<int>(std::min<std::uint64_t>((ns + 999'999) / 1'000'000, 1000));
    return ::WSAPoll(p, n, ms);
}
#else
using PollFd = pollfd;
int pollFor(PollFd* p, unsigned n, std::uint64_t ns) {
    const timespec ts{static_cast<time_t>(ns / 1'000'000'000ull), static_cast<long>(ns % 1'000'000'000ull)};
    return ::ppoll(p, n, &ts, nullptr);
}
#endif

struct Mailbox {
    std::mutex m;
    struct Item {
        Codec codec;
        bool key;
        std::vector<std::uint8_t> bytes;
    };
    std::deque<Item> frames;
    Waker waker;
};

struct Shared {
    std::atomic<bool> keyRequested{true};
    std::atomic<bool> configChanged{false};
    std::atomic<bool> encoderFailed{false};
    std::mutex lostMu;
    std::vector<std::uint32_t> lost;
    std::mutex cfgMu;
    Config cfg;
    std::atomic<std::uint64_t> inputSeq{0}, inputNs{0};
    std::atomic<std::int32_t> curX{0}, curY{0};
    std::atomic<bool> curVisible{true};
    std::atomic<std::uint8_t> console{0};  // ADR 0014 console state bits
    std::atomic<std::uint32_t> width{0}, height{0};
    // Video packets still waiting in the transport (pacer / congestion window). The capture thread does not start a
    // new frame while a backlog exists: one frame in flight end to end, so the network never queues stale frames.
    std::atomic<std::uint64_t> netBacklog{0};
    std::mutex shapeMu;
    std::optional<CursorImage> shape;
    std::atomic<bool> shapeDirty{false};
    Waker captureWake;
};

void say(const SenderOptions& o, const std::string& s) {
    if (o.log)
        o.log(s);
}

void captureLoop(const SenderOptions& o, CaptureSource& cap, Shared& sh, Mailbox& mb, const std::atomic<bool>& stop,
                 std::atomic<bool>& done) {
    EncoderConfig ec = o.enc;
    ec.width = cap.width();
    ec.height = cap.height();
    sh.width = ec.width;
    sh.height = ec.height;
    std::unique_ptr<Encoder> enc;
    std::uint32_t nextId = 1;  // mirrors SenderSession's frame ids (every encoded frame is submitted, in order)
    std::uint64_t frames = 0, bytes = 0, encNs = 0, statNs = nowNs();
    const std::uint64_t minIntervalNs = 1'000'000'000ull / std::max<std::uint32_t>(1, o.maxFps);
    // Frame budget: a token bucket of 3 frames refilled at max-fps. Bursts of small frames (cursor sprite damage
    // immediately followed by the application's own paint) go out back to back; sustained motion is capped.
    double frameTokens = 3;
    std::uint64_t tokenNs = nowNs();
    auto makeEnc = [&] {
        auto e = makeEncoder(ec);
        if (!e) {
            say(o, "encoder: " + e.error().message);
            sh.encoderFailed = true;
            enc.reset();
            return;
        }
        enc = std::move(*e);
        say(o, "encoder " + enc->describe());
        sh.keyRequested = true;
    };
    makeEnc();
    std::int32_t px = -1, py = -1;
    while (!stop && !done) {
        if (cap.geometryChanged() && (cap.width() != ec.width || cap.height() != ec.height)) {
            ec.width = cap.width();
            ec.height = cap.height();
            sh.width = ec.width;
            sh.height = ec.height;
            makeEnc();
            cap.markAllDamaged();
        }
        if (sh.configChanged.exchange(false)) {
            std::lock_guard lk(sh.cfgMu);
            if (sh.cfg.codec != Codec::None)
                ec.codec = sh.cfg.codec;
            if (sh.cfg.bitrateKbps)
                ec.bitrateKbps = sh.cfg.bitrateKbps;
            makeEnc();
            cap.markAllDamaged();
        }
        if (!enc)
            return;
        cap.pump();
        if (auto s = cap.takeCursorShape()) {
            std::lock_guard lk(sh.shapeMu);
            sh.shape = std::move(*s);
            sh.shapeDirty = true;
            mb.waker.wake();
        }
        std::int32_t x, y;
        if (cap.pointer(x, y) && (x != px || y != py)) {
            px = x;
            py = y;
            sh.curX = x;
            sh.curY = y;
        }
        sh.curVisible = cap.cursorVisible();
        sh.console = cap.consoleFlags();
        const bool key = sh.keyRequested.load();
        std::vector<std::uint32_t> lost;
        {
            std::lock_guard lk(sh.lostMu);
            lost.swap(sh.lost);
        }
        if (!lost.empty())
            enc->resync(lost);
        if (key)
            cap.markAllDamaged();
        const std::uint64_t now = nowNs();
        frameTokens =
            std::min(3.0, frameTokens + static_cast<double>(now - tokenNs) / static_cast<double>(minIntervalNs));
        tokenNs = now;
        if (cap.damagePending() || !lost.empty()) {
            if (sh.netBacklog.load() > kBacklogPackets) {
                cap.wait(200'000, sh.captureWake);
                sh.captureWake.drain();
                continue;
            }
            if (frameTokens < 1.0) {
                // Frame-rate cap: sleep only until the next token (damage keeps accumulating meanwhile).
                const auto wait = static_cast<std::uint64_t>((1.0 - frameTokens) * static_cast<double>(minIntervalNs));
                cap.wait(std::min<std::uint64_t>(wait, 999'999'999), sh.captureWake);
                sh.captureWake.drain();
                continue;
            }
            frameTokens -= 1.0;
            FrameEnvelope env;
            env.damageNs = cap.firstDamageNs();
            env.inputSeq = sh.inputSeq.load();
            env.inputInjectNs = sh.inputNs.load();
            bool full = false;
            auto rects = cap.capture(full);
            env.captureNs = nowNs();
            const bool forceKey = sh.keyRequested.exchange(false);
            auto e = enc->encode(RawFrame{cap.frame(), cap.stride(), cap.width(), cap.height(), rects, full}, forceKey);
            if (!e) {
                say(o, "encode: " + e.error().message);
                continue;
            }
            if (e->payload.empty() || (isTileCodec(ec.codec) && e->tiles == 0 && !forceKey))
                continue;  // nothing changed
            env.codec = ec.codec;
            env.flags = e->keyframe ? kVideoFlagKeyframe : 0;
            env.width = cap.width();
            env.height = cap.height();
            env.encodeDoneNs = e->encodeDoneNs;
            std::vector<std::uint8_t> bytesOut;
            bytesOut.reserve(kEnvelopeBytes + e->payload.size());
            writeEnvelope(bytesOut, env);
            bytesOut.insert(bytesOut.end(), e->payload.begin(), e->payload.end());
            enc->assignedFrameId(nextId++);
            ++frames;
            bytes += bytesOut.size();
            encNs += e->encodeDoneNs - e->encodeStartNs;
            {
                std::lock_guard lk(mb.m);
                mb.frames.push_back({ec.codec, e->keyframe, std::move(bytesOut)});
            }
            mb.waker.wake();
            continue;
        }
        if (o.verbose && now - statNs > 5'000'000'000ull) {
            char line[160];
            std::snprintf(line, sizeof line, "%llu frames, %.1f MB, encode avg %.2f ms",
                          static_cast<unsigned long long>(frames), static_cast<double>(bytes) / 1e6,
                          frames ? static_cast<double>(encNs) / 1e6 / static_cast<double>(frames) : 0.0);
            say(o, line);
            statNs = now;
        }
        // Idle: wait for OS events (damage/cursor), a wake from the network thread, or the pointer poll tick.
        cap.wait(8'000'000, sh.captureWake);
        sh.captureWake.drain();
    }
}

}  // namespace

// ------------------------------------------------------------------------------------------------------ Waker ----
#ifdef _WIN32
Waker::Waker() {
    // A connected pair of loopback UDP sockets: WSAPoll can wait on the receiving one.
    SOCKET r = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP), w = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (r == INVALID_SOCKET || w == INVALID_SOCKET)
        return;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof a;
    if (::bind(r, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
        ::getsockname(r, reinterpret_cast<sockaddr*>(&a), &len) != 0 ||
        ::connect(w, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        ::closesocket(r);
        ::closesocket(w);
        return;
    }
    // Only our own writer may wake us: connect the reader back to the writer's address.
    sockaddr_in wa{};
    len = sizeof wa;
    ::getsockname(w, reinterpret_cast<sockaddr*>(&wa), &len);
    ::connect(r, reinterpret_cast<sockaddr*>(&wa), sizeof wa);
    u_long nb = 1;
    ::ioctlsocket(r, FIONBIO, &nb);
    ::ioctlsocket(w, FIONBIO, &nb);
    rfd_ = static_cast<int>(r);
    wfd_ = static_cast<int>(w);
}
Waker::~Waker() {
    if (rfd_ >= 0)
        ::closesocket(static_cast<SOCKET>(rfd_));
    if (wfd_ >= 0)
        ::closesocket(static_cast<SOCKET>(wfd_));
}
void Waker::wake() const {
    const char one = 1;
    if (wfd_ >= 0)
        ::send(static_cast<SOCKET>(wfd_), &one, 1, 0);
}
void Waker::drain() const {
    char buf[64];
    if (rfd_ >= 0)
        while (::recv(static_cast<SOCKET>(rfd_), buf, sizeof buf, 0) > 0) {
        }
}
#else
Waker::Waker() {
    rfd_ = wfd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
}
Waker::~Waker() {
    if (rfd_ >= 0)
        ::close(rfd_);
}
void Waker::wake() const {
    std::uint64_t one = 1;
    (void)!::write(wfd_, &one, 8);
}
void Waker::drain() const {
    std::uint64_t v;
    (void)!::read(rfd_, &v, 8);
}
#endif

const char* toString(SenderExit e) noexcept {
    switch (e) {
        case SenderExit::Stopped:
            return "stopped";
        case SenderExit::TransportFailed:
            return "transport failed";
        case SenderExit::PeerGone:
            return "client gone";
        case SenderExit::NoPeer:
            return "no client arrived";
        case SenderExit::EncoderFailed:
            return "encoder failed";
    }
    return "?";
}

// ------------------------------------------------------------------------------------------------- network ----
SenderExit runSender(Transport& t, CaptureSource& cap, std::function<void(const InputEvent&)> inject,
                     const SenderOptions& o, const std::atomic<bool>& stop) {
    Shared sh;
    Mailbox mb;
    SenderCallbacks cb;
    cb.inject = [&](const InputEvent& e) {
        if (inject)
            inject(e);
        sh.inputSeq = e.seq;
        sh.inputNs = nowNs();
    };
    cb.keyframeRequested = [&] {
        sh.keyRequested = true;
        sh.captureWake.wake();
    };
    cb.resync = [&](std::span<const std::uint32_t> ids) {
        std::lock_guard lk(sh.lostMu);
        sh.lost.insert(sh.lost.end(), ids.begin(), ids.end());
        sh.captureWake.wake();
    };
    cb.configChanged = [&](const Config& c) {
        std::lock_guard lk(sh.cfgMu);
        const bool differs =
            (c.codec != Codec::None && c.codec != o.enc.codec) || (c.bitrateKbps && c.bitrateKbps != o.enc.bitrateKbps);
        sh.cfg = c;
        if (differs) {
            sh.configChanged = true;
            sh.captureWake.wake();
        }
    };
    SenderSession session(t, cb);
    session.setGeometry(cap.width(), cap.height());
    sh.console = cap.consoleFlags();
    session.setConsoleFlags(sh.console);
    t.setHandler([&](std::span<const std::uint8_t> m) { session.onMessage(m); });

    std::atomic<bool> done{false};
    std::thread capThread([&] { captureLoop(o, cap, sh, mb, stop, done); });
    SenderExit exit = SenderExit::Stopped;
    bool wasEstablished = false;
    const std::uint64_t startNs = nowNs();
    std::uint64_t statNs = startNs;
    while (!stop) {
        if (sh.encoderFailed) {
            exit = SenderExit::EncoderFailed;
            break;
        }
        const std::uint64_t now = nowNs();
        std::uint64_t next = std::min(t.nextTimeoutNs(), session.nextTimeoutNs());
        next = std::min(next, now + 10'000'000);
        PollFd p[2] = {};
        p[0].fd = static_cast<decltype(p[0].fd)>(t.fd());
        p[0].events = POLLIN;
        p[1].fd = static_cast<decltype(p[1].fd)>(mb.waker.fd());
        p[1].events = POLLIN;
        // ns-resolution wait on Linux: the pacer needs sub-millisecond wake-ups.
        pollFor(p, 2, next > now ? next - now : 0);
        if (p[0].revents & POLLIN)
            t.onReadable();
        if (t.nextTimeoutNs() <= nowNs())
            t.onTimeout();
        if (t.failed()) {
            say(o, "transport failed: " + t.failure());
            exit = SenderExit::TransportFailed;
            break;
        }
        if (t.established() && !wasEstablished) {
            wasEstablished = true;
            sh.keyRequested = true;
            sh.captureWake.wake();
            say(o, "session established (" + t.describe() + ")");
        }
        if (o.sessionMode) {
            const std::uint64_t n = nowNs();
            if (!wasEstablished && n - startNs > o.firstPeerTimeoutNs) {
                exit = SenderExit::NoPeer;
                break;
            }
            const std::uint64_t last = std::max(session.lastPeerMessageNs(), startNs);
            if (wasEstablished && n > last && n - last > o.peerSilenceNs) {
                exit = SenderExit::PeerGone;
                break;
            }
        }
        if (p[1].revents & POLLIN)
            mb.waker.drain();
        std::deque<Mailbox::Item> items;
        {
            std::lock_guard lk(mb.m);
            items.swap(mb.frames);
        }
        if (sh.width != 0)
            session.setGeometry(sh.width, sh.height);
        for (auto& it : items) {
            if (t.established())
                (void)session.submit(it.codec, it.key, std::move(it.bytes));
            else
                (void)session.submit(it.codec, it.key, {});  // keep ids aligned; nothing goes out before the handshake
        }
        if (sh.shapeDirty.exchange(false)) {
            std::lock_guard lk(sh.shapeMu);
            if (sh.shape)
                session.setCursorShape(sh.shape->width, sh.shape->height, sh.shape->hotX, sh.shape->hotY,
                                       sh.shape->bgra);
        }
        session.setCursorPosition(sh.curX, sh.curY, sh.curVisible);
        session.setConsoleFlags(sh.console);
        session.tick(nowNs());
        t.flush();
        {
            const std::uint64_t backlog = t.stats().queuedVideo;
            if (sh.netBacklog.exchange(backlog) > kBacklogPackets && backlog <= kBacklogPackets)
                sh.captureWake.wake();
        }
        if (o.verbose && nowNs() - statNs > 5'000'000'000ull) {
            const auto& s = session.stats();
            const auto ts = t.stats();
            char line[256];
            std::snprintf(
                line, sizeof line,
                "sent %llu frames %.1f MB, repair %llu, nacks %llu, keyreq %llu, loss %.2f%%, rtt %.2f ms, cwnd %llu",
                static_cast<unsigned long long>(s.framesSent), static_cast<double>(s.bytesSent) / 1e6,
                static_cast<unsigned long long>(s.repairShards), static_cast<unsigned long long>(s.nacks),
                static_cast<unsigned long long>(s.keyRequests), s.lossPpm / 1e4, static_cast<double>(s.rttNs) / 1e6,
                static_cast<unsigned long long>(ts.cwndBytes));
            say(o, line);
            statNs = nowNs();
        }
    }
    done = true;
    sh.captureWake.wake();
    capThread.join();
    if (inject) {
        InputEvent rel;
        rel.kind = InputKind::ReleaseAll;
        inject(rel);  // never leave a key or button held on the endpoint
    }
    return exit;
}

}  // namespace remotewm::stream
