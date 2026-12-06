// remotewm-stream-host: Linux X11 sender of the RemoteWM native stream (ADR 0013). remotewm-companion launches one per
// stream session (scope `stream`, apps/companion/server/stream_service.cpp); the lab runs it by hand.
//
//   remotewm-stream-host --display :1 [--listen 0.0.0.0:47700] [--transport udp|quic] [--codec
//   tiles-lz4|tiles-zstd|h264|hevc|av1]
//                   [--sw] [--bitrate-kbps N] [--vbv-frames N] [--rc VBR|CBR|CQP] [--max-fps N] [--threads N]
//                   udp:  --psk-file F | --psk-fd N   quic: --cert F --key F --peer-fingerprint HEX [--cc
//                   cubic|bbr|reno]
//                         [--pace-mbps N]               [--video-streams] [--input-datagrams]
//                   [--ready-fd N]   write "READY <udp-port> <width> <height> <codec> <capture>\n" once listening
//                   [--session]      serve one client, exit when it is gone (or never arrives)
//
// Secrets: the 32-byte session secret comes from a key file (0600, lab) or an inherited pipe (--psk-fd, the
// companion), never from argv or the environment. Threads and policies: libs/stream/include/remotewm/stream/sender.h.
#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "remotewm/stream/codec.h"
#include "remotewm/stream/sender.h"
#include "remotewm/stream/session.h"
#include "remotewm/stream/transport_factory.h"
#include "x11_capture.h"

using namespace remotewm;
using namespace remotewm::stream;
using remotewm::streamhost::X11Capture;
using remotewm::streamhost::X11Injector;

namespace {

std::atomic<bool> gStop{false};

struct Options {
    std::string display = ":0";
    TransportSpec net;
    SenderOptions send;
    std::string pskFile;
    int pskFd = -1, readyFd = -1;
};

bool parseHostPort(const std::string& s, std::string& host, std::uint16_t& port) {
    const auto c = s.rfind(':');
    if (c == std::string::npos)
        return false;
    host = s.substr(0, c);
    port = static_cast<std::uint16_t>(std::stoi(s.substr(c + 1)));
    return true;
}

int usage() {
    std::fputs(
        "usage: remotewm-stream-host --display :1 [--listen host:port] [--transport udp|quic] [--codec C] [--sw] ...\n"
        "       (see the header of tools/stream-host/main.cpp)\n",
        stderr);
    return 2;
}

// Reads exactly 32 bytes (the session secret) from an inherited descriptor and closes it.
Result<std::vector<std::uint8_t>> readSecretFd(int fd) {
    std::vector<std::uint8_t> key(32);
    std::size_t got = 0;
    while (got < key.size()) {
        const ssize_t n = ::read(fd, key.data() + got, key.size() - got);
        if (n <= 0)
            break;
        got += static_cast<std::size_t>(n);
    }
    std::uint8_t extra;
    const bool trailing = got == key.size() && ::read(fd, &extra, 1) > 0;
    ::close(fd);
    if (got != key.size() || trailing) {
        std::fill(key.begin(), key.end(), 0);
        return fail(ErrorCode::InvalidArgument, "the session secret must be exactly 32 bytes");
    }
    return key;
}

// CaptureSource over the X11 XDamage/XShm capture.
class X11Source final : public CaptureSource {
public:
    explicit X11Source(X11Capture& c) : c_(c) {}
    std::uint32_t width() const override { return c_.width(); }
    std::uint32_t height() const override { return c_.height(); }
    bool pump() override { return c_.pump(); }
    bool damagePending() const override { return c_.damagePending(); }
    std::uint64_t firstDamageNs() const override { return c_.firstDamageNs(); }
    void markAllDamaged() override { c_.markAllDamaged(); }
    std::vector<Rect> capture(bool& full) override { return c_.capture(full); }
    const std::uint8_t* frame() const override { return c_.frame(); }
    std::uint32_t stride() const override { return c_.stride(); }
    std::optional<CursorImage> takeCursorShape() override { return c_.takeCursorShape(); }
    bool pointer(std::int32_t& x, std::int32_t& y) override { return c_.pointer(x, y); }
    void wait(std::uint64_t ns, const Waker& w) override {
        pollfd p[2] = {{c_.fd(), POLLIN, 0}, {w.fd(), POLLIN, 0}};
        const timespec ts{static_cast<time_t>(ns / 1'000'000'000ull), static_cast<long>(ns % 1'000'000'000ull)};
        ::ppoll(p, 2, &ts, nullptr);
    }
    std::string describe() const override { return c_.describe(); }

private:
    X11Capture& c_;
};

}  // namespace

int main(int argc, char** argv) {
    Options o;
    o.net.port = 47700;
    o.send.maxFps = 240;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--display")
            o.display = next();
        else if (a == "--listen") {
            if (!parseHostPort(next(), o.net.host, o.net.port))
                return usage();
        } else if (a == "--transport")
            o.net.kind = next();
        else if (a == "--codec") {
            auto c = parseCodecName(next());
            if (!c)
                return usage();
            o.send.enc.codec = *c;
        } else if (a == "--sw")
            o.send.enc.hardware = false;
        else if (a == "--bitrate-kbps")
            o.send.enc.bitrateKbps = static_cast<std::uint32_t>(std::stoul(next()));
        else if (a == "--vbv-frames")
            o.send.enc.vbvFrames = static_cast<std::uint32_t>(std::stoul(next()));
        else if (a == "--rc")
            o.send.enc.rateControl = next();
        else if (a == "--qp")
            o.send.enc.qp = static_cast<std::uint32_t>(std::stoul(next()));
        else if (a == "--max-fps")
            o.send.maxFps = static_cast<std::uint32_t>(std::stoul(next()));
        else if (a == "--threads")
            o.send.enc.threads = static_cast<std::uint32_t>(std::stoul(next()));
        else if (a == "--psk-file")
            o.pskFile = next();
        else if (a == "--psk-fd")
            o.pskFd = std::stoi(next());
        else if (a == "--ready-fd")
            o.readyFd = std::stoi(next());
        else if (a == "--session")
            o.send.sessionMode = true;
        else if (a == "--pace-mbps")
            o.net.udp.pacing.rateBitsPerSec = std::stoull(next()) * 1'000'000ull;
        else if (a == "--cert")
            o.net.quic.certFile = next();
        else if (a == "--key")
            o.net.quic.keyFile = next();
        else if (a == "--peer-fingerprint")
            o.net.quic.peerFingerprintSha256 = next();
        else if (a == "--cc")
            o.net.quic.cc = next();
        else if (a == "--video-streams")
            o.net.quic.videoStreams = true;
        else if (a == "--input-datagrams")
            o.net.quic.inputDatagrams = true;
        else if (a == "--verbose")
            o.send.verbose = true;
        else
            return usage();
    }
    o.send.enc.fps = std::min<std::uint32_t>(o.send.maxFps, 60);  // rate-control frame budget assumes the display rate
    if (o.net.kind == "udp") {
        if (o.pskFd >= 0) {
            auto k = readSecretFd(o.pskFd);
            if (!k) {
                std::fprintf(stderr, "remotewm-stream-host: %s\n", k.error().message.c_str());
                return 2;
            }
            o.net.psk = std::move(*k);
        } else if (!o.pskFile.empty()) {
            auto k = readKeyFile(o.pskFile);
            if (!k) {
                std::fprintf(stderr, "remotewm-stream-host: %s\n", k.error().message.c_str());
                return 2;
            }
            o.net.psk = std::move(*k);
        } else {
            return usage();
        }
    }
    signal(SIGINT, [](int) { gStop = true; });
    signal(SIGTERM, [](int) { gStop = true; });
    signal(SIGPIPE, SIG_IGN);
    o.send.log = [](const std::string& s) { std::fprintf(stderr, "remotewm-stream-host: %s\n", s.c_str()); };

    auto cap = X11Capture::open(o.display);
    if (!cap) {
        std::fprintf(stderr, "remotewm-stream-host: %s\n", cap.error().message.c_str());
        return 3;
    }
    auto inj = X11Injector::open(o.display);
    if (!inj) {
        std::fprintf(stderr, "remotewm-stream-host: %s\n", inj.error().message.c_str());
        return 3;
    }
    std::unique_ptr<Transport> tr;
    std::uint16_t boundPort = o.net.port;
    if (o.net.kind == "udp") {
        auto u = UdpTransport::listen(o.net.host, o.net.port, o.net.psk, o.net.udp);
        std::fill(o.net.psk.begin(), o.net.psk.end(), 0);
        if (!u) {
            std::fprintf(stderr, "remotewm-stream-host: %s\n", u.error().message.c_str());
            return 3;
        }
        boundPort = (*u)->localPort();
        tr = std::move(*u);
    } else {
        auto t = makeServerTransport(o.net);
        if (!t) {
            std::fprintf(stderr, "remotewm-stream-host: %s\n", t.error().message.c_str());
            return 3;
        }
        tr = std::move(*t);
    }
    Transport& t = *tr;
    std::fprintf(stderr, "remotewm-stream-host: %s, listening %s:%u (%s)\n", (*cap)->describe().c_str(),
                 o.net.host.c_str(), boundPort, t.describe().c_str());
    if (o.readyFd >= 0) {
        char line[160];
        const int n = std::snprintf(line, sizeof line, "READY %u %u %u %s x11-xdamage-xshm\n", boundPort,
                                    (*cap)->width(), (*cap)->height(), codecName(o.send.enc.codec));
        (void)!::write(o.readyFd, line, static_cast<std::size_t>(n));
        ::close(o.readyFd);
    }

    X11Source source(**cap);
    X11Injector& injector = **inj;
    const auto exit = runSender(
        t, source,
        [&](const InputEvent& e) {
            switch (e.kind) {
                case InputKind::Key:
                    injector.key(static_cast<std::uint32_t>(e.a), static_cast<std::uint32_t>(e.b), e.pressed);
                    break;
                case InputKind::PointerAbs:
                    injector.pointer(e.a, e.b, e.c);
                    break;
                case InputKind::Wheel:
                    injector.wheel(e.a, e.b);
                    break;
                case InputKind::ReleaseAll:
                    injector.releaseAll();
                    break;
            }
            injector.flush();
        },
        o.send, gStop);
    std::fprintf(stderr, "remotewm-stream-host: ended (%s)\n", toString(exit));
    return exit == SenderExit::Stopped || exit == SenderExit::PeerGone ? 0 : 1;
}
