// rws-stream-host: Linux sender prototype of the RemoteWM native stream (ADR 0013). Will be folded into rws-host.
//
//   rws-stream-host --display :1 [--listen 0.0.0.0:47700] [--transport udp|quic] [--codec tiles-lz4|tiles-zstd|h264|hevc|av1]
//                   [--sw] [--bitrate-kbps N] [--vbv-frames N] [--rc VBR|CBR|CQP] [--max-fps N] [--threads N]
//                   udp:  --psk-file F            quic: --cert F --key F --peer-fingerprint HEX [--cc cubic|bbr|reno]
//                         [--pace-mbps N]               [--video-streams] [--input-datagrams]
//
// Threads (and why):
//   capture/encode thread  waits on X damage, reads back only damaged pixels, encodes. ONE frame in flight: while a
//                          frame is being encoded, new damage accumulates and is folded into the next capture, so
//                          the pipeline never queues stale frames (latest wins).
//   network thread         owns the transport and the session; injects input with XTest the moment it arrives (no
//                          hop to another thread) and acks it immediately.
// Frames cross threads through a mailbox (mutex + eventfd), never a queue deeper than what one encode produced.
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "rws/stream/codec.h"
#include "rws/stream/packetizer.h"
#include "rws/stream/session.h"
#include "rws/stream/transport_factory.h"
#include "x11_capture.h"

using namespace rws;
using namespace rws::stream;
using rws::streamhost::X11Capture;
using rws::streamhost::X11Injector;

namespace {

std::atomic<bool> gStop{false};
constexpr std::uint64_t kBacklogPackets = 16;  // ~18 KB: less than one large frame

struct Options {
    std::string display = ":0";
    TransportSpec net;
    EncoderConfig enc;
    std::uint32_t maxFps = 240;
    std::string pskFile;
    bool verbose = false;
};

struct Mailbox {
    std::mutex m;
    struct Item { Codec codec; bool key; std::vector<std::uint8_t> bytes; };
    std::deque<Item> frames;
    int efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    void wake() const { std::uint64_t one = 1; (void)!::write(efd, &one, 8); }
    void drain() const { std::uint64_t v; (void)!::read(efd, &v, 8); }
};

struct Shared {
    std::atomic<bool> keyRequested{true};
    std::atomic<bool> configChanged{false};
    std::mutex lostMu;
    std::vector<std::uint32_t> lost;
    std::mutex cfgMu;
    Config cfg;
    std::atomic<std::uint64_t> inputSeq{0}, inputNs{0};
    std::atomic<std::int32_t> curX{0}, curY{0};
    // Video packets still waiting in the transport (pacer / congestion window). The capture thread does not start a
    // new frame while a backlog exists: one frame in flight end to end, so the network never queues stale frames;
    // damage keeps accumulating and the next capture is the freshest picture.
    std::atomic<std::uint64_t> netBacklog{0};
    std::mutex shapeMu;
    std::optional<streamhost::CursorImage> shape;
    std::atomic<bool> shapeDirty{false};
    int captureWake = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    void wakeCapture() const { std::uint64_t one = 1; (void)!::write(captureWake, &one, 8); }
};

bool parseHostPort(const std::string& s, std::string& host, std::uint16_t& port) {
    const auto c = s.rfind(':');
    if (c == std::string::npos) return false;
    host = s.substr(0, c);
    port = static_cast<std::uint16_t>(std::stoi(s.substr(c + 1)));
    return true;
}

int usage() {
    std::fputs("usage: rws-stream-host --display :1 [--listen host:port] [--transport udp|quic] [--codec C] [--sw] ...\n"
               "       (see the header of tools/stream-host/main.cpp)\n",
               stderr);
    return 2;
}

void captureLoop(const Options& o, X11Capture& cap, Shared& sh, Mailbox& mb) {
    EncoderConfig ec = o.enc;
    ec.width = cap.width();
    ec.height = cap.height();
    std::unique_ptr<Encoder> enc;
    std::uint32_t nextId = 1;  // mirrors SenderSession's frame ids (every encoded frame is submitted, in order)
    std::uint64_t lastCaptureNs = 0, frames = 0, bytes = 0, encNs = 0, statNs = nowNs();
    const std::uint64_t minIntervalNs = 1'000'000'000ull / std::max<std::uint32_t>(1, o.maxFps);
    // Frame budget: a token bucket of 3 frames refilled at max-fps. Bursts of small frames (cursor sprite damage
    // immediately followed by the application's own paint) go out back to back; sustained motion is capped.
    double frameTokens = 3;
    std::uint64_t tokenNs = nowNs();
    auto makeEnc = [&] {
        auto e = makeEncoder(ec);
        if (!e) {
            std::fprintf(stderr, "rws-stream-host: encoder: %s\n", e.error().message.c_str());
            gStop = true;
            return;
        }
        enc = std::move(*e);
        std::fprintf(stderr, "rws-stream-host: encoder %s\n", enc->describe().c_str());
        sh.keyRequested = true;
    };
    makeEnc();
    std::int32_t px = -1, py = -1;
    while (!gStop) {
        if (sh.configChanged.exchange(false)) {
            std::lock_guard lk(sh.cfgMu);
            if (sh.cfg.codec != Codec::None) ec.codec = sh.cfg.codec;
            if (sh.cfg.bitrateKbps) ec.bitrateKbps = sh.cfg.bitrateKbps;
            makeEnc();
            cap.markAllDamaged();
        }
        if (!enc) return;
        cap.pump();
        if (auto s = cap.takeCursorShape()) {
            std::lock_guard lk(sh.shapeMu);
            sh.shape = std::move(*s);
            sh.shapeDirty = true;
            mb.wake();
        }
        std::int32_t x, y;
        if (cap.pointer(x, y) && (x != px || y != py)) {
            px = x;
            py = y;
            sh.curX = x;
            sh.curY = y;
        }
        const bool key = sh.keyRequested.load();
        std::vector<std::uint32_t> lost;
        {
            std::lock_guard lk(sh.lostMu);
            lost.swap(sh.lost);
        }
        if (!lost.empty()) enc->resync(lost);
        if (key) cap.markAllDamaged();
        const std::uint64_t now = nowNs();
        frameTokens = std::min(3.0, frameTokens + static_cast<double>(now - tokenNs) / static_cast<double>(minIntervalNs));
        tokenNs = now;
        if (cap.damagePending() || !lost.empty()) {
            if (sh.netBacklog.load() > kBacklogPackets) {
                pollfd p[1] = {{sh.captureWake, POLLIN, 0}};
                const timespec ts{0, 200'000};
                if (::ppoll(p, 1, &ts, nullptr) > 0) { std::uint64_t v; (void)!::read(sh.captureWake, &v, 8); }
                continue;
            }
            if (frameTokens < 1.0) {
                // Frame-rate cap: sleep only until the next token (damage keeps accumulating meanwhile).
                const auto wait = static_cast<std::uint64_t>((1.0 - frameTokens) * static_cast<double>(minIntervalNs));
                pollfd p[2] = {{cap.fd(), POLLIN, 0}, {sh.captureWake, POLLIN, 0}};
                const timespec ts{0, static_cast<long>(std::min<std::uint64_t>(wait, 999'999'999))};
                ::ppoll(p, 2, &ts, nullptr);
                if (p[1].revents & POLLIN) { std::uint64_t v; (void)!::read(sh.captureWake, &v, 8); }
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
            lastCaptureNs = env.captureNs;
            const bool forceKey = sh.keyRequested.exchange(false);
            auto e = enc->encode(RawFrame{cap.frame(), cap.stride(), cap.width(), cap.height(), rects, full}, forceKey);
            if (!e) {
                std::fprintf(stderr, "rws-stream-host: encode: %s\n", e.error().message.c_str());
                continue;
            }
            if (e->payload.empty() || (isTileCodec(ec.codec) && e->tiles == 0 && !forceKey)) continue;  // nothing changed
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
            mb.wake();
            continue;
        }
        if (o.verbose && now - statNs > 5'000'000'000ull) {
            std::fprintf(stderr, "rws-stream-host: %llu frames, %.1f MB, encode avg %.2f ms\n", static_cast<unsigned long long>(frames), bytes / 1e6,
                         frames ? encNs / 1e6 / static_cast<double>(frames) : 0.0);
            statNs = now;
        }
        // Idle: wait for X events (damage/cursor), a wake from the network thread, or the pointer poll tick.
        pollfd p[2] = {{cap.fd(), POLLIN, 0}, {sh.captureWake, POLLIN, 0}};
        ::poll(p, 2, 8);
        if (p[1].revents & POLLIN) {
            std::uint64_t v;
            (void)!::read(sh.captureWake, &v, 8);
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    o.net.port = 47700;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--display") o.display = next();
        else if (a == "--listen") { if (!parseHostPort(next(), o.net.host, o.net.port)) return usage(); }
        else if (a == "--transport") o.net.kind = next();
        else if (a == "--codec") { auto c = parseCodecName(next()); if (!c) return usage(); o.enc.codec = *c; }
        else if (a == "--sw") o.enc.hardware = false;
        else if (a == "--bitrate-kbps") o.enc.bitrateKbps = static_cast<std::uint32_t>(std::stoul(next()));
        else if (a == "--vbv-frames") o.enc.vbvFrames = static_cast<std::uint32_t>(std::stoul(next()));
        else if (a == "--rc") o.enc.rateControl = next();
        else if (a == "--qp") o.enc.qp = static_cast<std::uint32_t>(std::stoul(next()));
        else if (a == "--max-fps") o.maxFps = static_cast<std::uint32_t>(std::stoul(next()));
        else if (a == "--threads") o.enc.threads = static_cast<std::uint32_t>(std::stoul(next()));
        else if (a == "--psk-file") o.pskFile = next();
        else if (a == "--pace-mbps") o.net.udp.pacing.rateBitsPerSec = std::stoull(next()) * 1'000'000ull;
        else if (a == "--cert") o.net.quic.certFile = next();
        else if (a == "--key") o.net.quic.keyFile = next();
        else if (a == "--peer-fingerprint") o.net.quic.peerFingerprintSha256 = next();
        else if (a == "--cc") o.net.quic.cc = next();
        else if (a == "--video-streams") o.net.quic.videoStreams = true;
        else if (a == "--input-datagrams") o.net.quic.inputDatagrams = true;
        else if (a == "--verbose") o.verbose = true;
        else return usage();
    }
    o.enc.fps = std::min<std::uint32_t>(o.maxFps, 60);  // rate-control frame budget assumes the display rate
    if (o.net.kind == "udp") {
        if (o.pskFile.empty()) return usage();
        auto k = readKeyFile(o.pskFile);
        if (!k) { std::fprintf(stderr, "rws-stream-host: %s\n", k.error().message.c_str()); return 2; }
        o.net.psk = std::move(*k);
    }
    signal(SIGINT, [](int) { gStop = true; });
    signal(SIGTERM, [](int) { gStop = true; });
    signal(SIGPIPE, SIG_IGN);

    auto cap = X11Capture::open(o.display);
    if (!cap) { std::fprintf(stderr, "rws-stream-host: %s\n", cap.error().message.c_str()); return 3; }
    auto inj = X11Injector::open(o.display);
    if (!inj) { std::fprintf(stderr, "rws-stream-host: %s\n", inj.error().message.c_str()); return 3; }
    auto tr = makeServerTransport(o.net);
    if (!tr) { std::fprintf(stderr, "rws-stream-host: %s\n", tr.error().message.c_str()); return 3; }
    Transport& t = **tr;
    std::fprintf(stderr, "rws-stream-host: %s, listening %s:%u (%s)\n", (*cap)->describe().c_str(), o.net.host.c_str(), o.net.port, t.describe().c_str());

    Shared sh;
    Mailbox mb;
    SenderCallbacks cb;
    X11Injector& injector = **inj;
    cb.inject = [&](const InputEvent& e) {
        switch (e.kind) {
            case InputKind::Key: injector.key(static_cast<std::uint32_t>(e.a), static_cast<std::uint32_t>(e.b), e.pressed); break;
            case InputKind::PointerAbs: injector.pointer(e.a, e.b, e.c); break;
            case InputKind::Wheel: injector.wheel(e.a, e.b); break;
            case InputKind::ReleaseAll: injector.releaseAll(); break;
        }
        injector.flush();
        sh.inputSeq = e.seq;
        sh.inputNs = nowNs();
    };
    cb.keyframeRequested = [&] { sh.keyRequested = true; sh.wakeCapture(); };
    cb.resync = [&](std::span<const std::uint32_t> ids) {
        std::lock_guard lk(sh.lostMu);
        sh.lost.insert(sh.lost.end(), ids.begin(), ids.end());
        sh.wakeCapture();
    };
    cb.configChanged = [&](const Config& c) {
        std::lock_guard lk(sh.cfgMu);
        const bool differs = (c.codec != Codec::None && c.codec != o.enc.codec) || (c.bitrateKbps && c.bitrateKbps != o.enc.bitrateKbps);
        sh.cfg = c;
        if (differs) { sh.configChanged = true; sh.wakeCapture(); }
    };
    SenderSession session(t, cb);
    session.setGeometry((*cap)->width(), (*cap)->height());
    t.setHandler([&](std::span<const std::uint8_t> m) { session.onMessage(m); });

    std::thread capThread([&] { captureLoop(o, **cap, sh, mb); });
    bool wasEstablished = false;
    std::uint64_t statNs = nowNs();
    while (!gStop) {
        const std::uint64_t now = nowNs();
        std::uint64_t next = std::min(t.nextTimeoutNs(), session.nextTimeoutNs());
        next = std::min(next, now + 10'000'000);
        pollfd p[2] = {{t.fd(), POLLIN, 0}, {mb.efd, POLLIN, 0}};
        // ns-resolution wait: the pacer and QUIC's pacing timer need sub-millisecond wake-ups (a ms-granular poll
        // caps a paced burst at one bucket per millisecond).
        const std::uint64_t wait = next > now ? next - now : 0;
        const timespec ts{static_cast<time_t>(wait / 1'000'000'000ull), static_cast<long>(wait % 1'000'000'000ull)};
        ::ppoll(p, 2, &ts, nullptr);
        if (p[0].revents & POLLIN) t.onReadable();
        if (t.nextTimeoutNs() <= nowNs()) t.onTimeout();
        if (t.failed()) {
            std::fprintf(stderr, "rws-stream-host: transport failed: %s\n", t.failure().c_str());
            break;
        }
        if (t.established() && !wasEstablished) {
            wasEstablished = true;
            sh.keyRequested = true;
            sh.wakeCapture();
            std::fprintf(stderr, "rws-stream-host: session established (%s)\n", t.describe().c_str());
        }
        if (p[1].revents & POLLIN) mb.drain();
        std::deque<Mailbox::Item> items;
        {
            std::lock_guard lk(mb.m);
            items.swap(mb.frames);
        }
        for (auto& it : items) {
            if (t.established()) (void)session.submit(it.codec, it.key, std::move(it.bytes));
            else (void)session.submit(it.codec, it.key, {});  // keep ids aligned; nothing goes out before the handshake
        }
        if (sh.shapeDirty.exchange(false)) {
            std::lock_guard lk(sh.shapeMu);
            if (sh.shape) session.setCursorShape(sh.shape->width, sh.shape->height, sh.shape->hotX, sh.shape->hotY, sh.shape->bgra);
        }
        session.setCursorPosition(sh.curX, sh.curY, true);
        session.tick(nowNs());
        t.flush();
        {
            const std::uint64_t backlog = t.stats().queuedVideo;
            if (sh.netBacklog.exchange(backlog) > kBacklogPackets && backlog <= kBacklogPackets) sh.wakeCapture();
        }
        if (o.verbose && nowNs() - statNs > 5'000'000'000ull) {
            const auto& s = session.stats();
            const auto ts = t.stats();
            std::fprintf(stderr, "rws-stream-host: sent %llu frames %.1f MB, repair %llu, nacks %llu, keyreq %llu, loss %.2f%%, rtt %.2f ms, cwnd %llu\n",
                         static_cast<unsigned long long>(s.framesSent), s.bytesSent / 1e6, static_cast<unsigned long long>(s.repairShards),
                         static_cast<unsigned long long>(s.nacks), static_cast<unsigned long long>(s.keyRequests), s.lossPpm / 1e4,
                         s.rttNs / 1e6, static_cast<unsigned long long>(ts.cwndBytes));
            statNs = nowNs();
        }
    }
    gStop = true;
    sh.wakeCapture();
    capThread.join();
    injector.releaseAll();
    injector.flush();
    return 0;
}
