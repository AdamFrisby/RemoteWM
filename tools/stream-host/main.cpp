// remotewm-stream-host: Linux X11 sender of the RemoteWM native stream (ADR 0013). remotewm-companion launches one per
// stream session (scope `stream`, apps/companion/server/stream_service.cpp); the lab runs it by hand.
//
//   remotewm-stream-host --display :1|wayland [--listen 0.0.0.0:47700] [--transport udp|quic] [--codec
//   tiles-lz4|tiles-zstd|h264|hevc|av1]
//                   [--sw] [--bitrate-kbps N] [--vbv-frames N] [--rc VBR|CBR|CQP] [--max-fps N] [--threads N]
//                   udp:  --psk-file F | --psk-fd N   quic: --cert F --key F --peer-fingerprint HEX [--cc
//                   cubic|bbr|reno]
//                         [--pace-mbps N]               [--video-streams] [--input-datagrams]
//                   [--ready-fd N]   write "READY <udp-port> <width> <height> <codec> <capture>\n" once listening
//                   [--session]      serve one client, exit when it is gone (or never arrives)
//                   [--console-policy show|withhold|handoff] [--greeter] [--run-as USER]   (ADR 0014, below)
//
// --display wayland (or wayland-N, or a Wayland socket path): KDE Plasma's KWin through its privileged screencast and
// fake_input (ADR 0015, kwin_capture.h); needs the desktop file that grants them (remotewm-wayland-agent install).
//
// Console state (ADR 0014): the sender reports what seat0 shows (logind; console_state.h) in the stream's Status flags.
//   withhold  the controller lacks scope `unlock`: while the session is locked or seat0 shows a greeter / another
//             session, a neutral placeholder is sent instead of pixels and all input is dropped (flag Withheld);
//   show      (`unlock`, no greeter helper) an in-session locker on our display is shown and operable; when seat0
//             shows a greeter on another display, the placeholder is sent and input dropped;
//   handoff   (`unlock`, remotewm-greeter-helper available) as show, but when seat0 switches to a greeter the session
//             ends, so the controller re-arms and the companion asks the helper for the greeter's display. At start,
//             "INACTIVE <view>" is written to the ready fd (exit 75) when seat0 does not show our display.
//   --greeter the helper's sender on the greeter's display: ends (exit 75) once seat0 shows something else (signed in).
//   --run-as  drop to this user after the X connections are open (the helper starts us as root to read the greeter's
//             X authority; nothing network-facing runs as root).
//
// Secrets: the 32-byte session secret comes from a key file (0600, lab) or an inherited pipe (--psk-fd, the
// companion), never from argv or the environment. Threads and policies: libs/stream/include/remotewm/stream/sender.h.
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>

#include "console_state.h"
#include "remotewm/stream/codec.h"
#include "remotewm/stream/sender.h"
#include "remotewm/stream/session.h"
#include "remotewm/stream/transport_factory.h"
#include "remotewm/stream/wire.h"
#include "x11_capture.h"
#ifdef REMOTEWM_STREAMHOST_KWIN
#include "kwin_capture.h"
#endif

using namespace remotewm;
using namespace remotewm::stream;
using remotewm::streamhost::ConsoleDecision;
using remotewm::streamhost::ConsoleProbe;
using remotewm::streamhost::ConsoleView;
using remotewm::streamhost::X11Capture;
using remotewm::streamhost::X11Injector;
#ifdef REMOTEWM_STREAMHOST_KWIN
using remotewm::streamhost::KWinCapture;
using remotewm::streamhost::KWinInjector;
#endif

namespace {

std::atomic<bool> gStop{false};

struct Options {
    std::string display = ":0";
    TransportSpec net;
    SenderOptions send;
    std::string pskFile;
    int pskFd = -1, readyFd = -1;
    std::string consolePolicy = "show";  // show | withhold | handoff (ADR 0014)
    bool greeter = false;
    std::string runAs;
};
constexpr int kExitConsoleMoved = 75;
std::atomic<bool> gConsoleMoved{false};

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

// ADR 0014: console state + policy around the X11 capture (see the header). Runs on the capture thread; inputOk is
// read by the network thread's injector.
class ConsoleSource final : public CaptureSource {
public:
    ConsoleSource(CaptureSource& in, const Options& o, std::atomic<bool>& inputOk)
        : in_(in), policy_(o.consolePolicy), greeter_(o.greeter), display_(o.display), inputOk_(inputOk) {
        poll(true);
    }
    std::uint32_t width() const override { return in_.width(); }
    std::uint32_t height() const override { return in_.height(); }
    bool pump() override {
        poll(false);
        const bool inner = in_.pump();  // always drained: X events must not pile up while the placeholder shows
        return placeholder_ ? phDirty_ : inner;
    }
    bool damagePending() const override { return placeholder_ ? phDirty_ : in_.damagePending(); }
    std::uint64_t firstDamageNs() const override { return placeholder_ ? phNs_ : in_.firstDamageNs(); }
    void markAllDamaged() override {
        in_.markAllDamaged();
        phDirty_ = true;
        phNs_ = nowNs();
    }
    std::vector<Rect> capture(bool& full) override {
        if (!placeholder_)
            return in_.capture(full);
        full = true;
        phDirty_ = false;
        phNs_ = 0;
        paintPlaceholder();
        return {};
    }
    const std::uint8_t* frame() const override { return placeholder_ ? ph_.data() : in_.frame(); }
    std::uint32_t stride() const override { return placeholder_ ? width() * 4 : in_.stride(); }
    std::optional<CursorImage> takeCursorShape() override {
        return placeholder_ ? std::nullopt : in_.takeCursorShape();
    }
    bool pointer(std::int32_t& x, std::int32_t& y) override { return in_.pointer(x, y); }
    bool cursorVisible() const override { return !placeholder_ && in_.cursorVisible(); }
    void wait(std::uint64_t ns, const Waker& w) override { in_.wait(std::min<std::uint64_t>(ns, 250'000'000ull), w); }
    std::string describe() const override { return in_.describe(); }
    bool geometryChanged() override { return in_.geometryChanged(); }
    std::uint8_t consoleFlags() const override { return flags_; }
    ConsoleDecision decision() const { return last_; }

private:
    void poll(bool force) {
        const std::uint64_t now = nowNs();
        if (!force && now - lastPollNs_ < 250'000'000ull)
            return;
        lastPollNs_ = now;
        last_ = streamhost::decideConsole(probe_.read(!greeter_), ::getuid(), display_, greeter_);
        const bool notOurScreen = greeter_ ? last_.view != ConsoleView::Greeter
                                           : (last_.view == ConsoleView::Greeter || last_.view == ConsoleView::Other);
        bool placeholder = false;
        std::uint8_t flags = last_.flags;
        if (policy_ == "withhold" && (last_.flags & kStatusSecureDesktop)) {
            placeholder = true;
            flags |= kStatusWithheld;
        } else if (notOurScreen && last_.view != ConsoleView::Unknown) {
            placeholder = true;
            // handoff / greeter: the controller re-arms and lands on the display seat0 shows now.
            if (!force && (greeter_ || (policy_ == "handoff" && last_.view == ConsoleView::Greeter))) {
                gConsoleMoved = true;
                gStop = true;
            }
        }
        if (placeholder != placeholder_) {
            placeholder_ = placeholder;
            markAllDamaged();
        }
        inputOk_ = !placeholder;
        flags_ = flags;
    }
    // Neutral, content-free frame: dark background and a padlock drawn from rectangles (no fonts on the sender).
    void paintPlaceholder() {
        const std::uint32_t w = width(), h = height();
        ph_.assign(std::size_t{w} * h * 4, 0);
        for (std::size_t i = 0; i < ph_.size(); i += 4) {
            ph_[i] = 0x2a;
            ph_[i + 1] = 0x24;
            ph_[i + 2] = 0x20;
            ph_[i + 3] = 0xff;
        }
        auto rect = [&](std::int64_t x0, std::int64_t y0, std::int64_t x1, std::int64_t y1) {
            for (std::int64_t y = std::max<std::int64_t>(0, y0); y < std::min<std::int64_t>(h, y1); ++y)
                for (std::int64_t x = std::max<std::int64_t>(0, x0); x < std::min<std::int64_t>(w, x1); ++x) {
                    auto* p = &ph_[(static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)) * 4];
                    p[0] = p[1] = p[2] = 0x90;
                }
        };
        const std::int64_t cx = w / 2, cy = h / 2, u = std::max<std::int64_t>(4, std::min(w, h) / 40);
        rect(cx - 4 * u, cy - u, cx + 4 * u, cy + 5 * u);      // body
        rect(cx - 3 * u, cy - 5 * u, cx - 2 * u, cy - u);      // shackle left
        rect(cx + 2 * u, cy - 5 * u, cx + 3 * u, cy - u);      // shackle right
        rect(cx - 3 * u, cy - 6 * u, cx + 3 * u, cy - 5 * u);  // shackle top
    }

    CaptureSource& in_;
    std::string policy_;
    bool greeter_;
    std::string display_;
    std::atomic<bool>& inputOk_;
    ConsoleProbe probe_;
    ConsoleDecision last_;
    std::uint64_t lastPollNs_ = 0, phNs_ = 0;
    bool placeholder_ = false, phDirty_ = true;
    std::uint8_t flags_ = 0;
    std::vector<std::uint8_t> ph_;
};

bool dropPrivileges(const std::string& user) {
    const passwd* pw = ::getpwnam(user.c_str());
    if (!pw)
        return false;
    return ::setgroups(0, nullptr) == 0 && ::setgid(pw->pw_gid) == 0 && ::setuid(pw->pw_uid) == 0 && ::setuid(0) != 0;
}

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
        else if (a == "--console-policy") {
            o.consolePolicy = next();
            if (o.consolePolicy != "show" && o.consolePolicy != "withhold" && o.consolePolicy != "handoff")
                return usage();
        } else if (a == "--greeter")
            o.greeter = true;
        else if (a == "--run-as")
            o.runAs = next();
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

    // ADR 0015: "--display wayland" (or wayland-N / a socket path) = KDE Plasma's KWin, else an X display.
    const bool wayland = o.display == "wayland" || o.display.rfind("wayland-", 0) == 0 ||
                         (!o.display.empty() && o.display.front() == '/');
    std::unique_ptr<X11Capture> x11cap;
    std::unique_ptr<X11Injector> x11inj;
    std::unique_ptr<CaptureSource> inner;
    std::function<void(const InputEvent&)> injectRaw;
    std::function<void()> flushRaw = [] {};
    std::string captureName = o.greeter ? "x11-xdamage-xshm-greeter" : "x11-xdamage-xshm";
    if (wayland) {
#ifdef REMOTEWM_STREAMHOST_KWIN
        auto kcap = KWinCapture::open(o.display, &gStop);
        if (!kcap) {
            std::fprintf(stderr, "remotewm-stream-host: %s\n", kcap.error().message.c_str());
            return 3;
        }
        auto kinj = KWinInjector::open(o.display, (*kcap)->geometry());
        if (!kinj) {
            std::fprintf(stderr, "remotewm-stream-host: %s\n", kinj.error().message.c_str());
            return 3;
        }
        std::shared_ptr<KWinInjector> injector(std::move(*kinj));
        injectRaw = [injector](const InputEvent& e) { injector->handle(e); };
        inner = std::move(*kcap);
        captureName = "kwin-screencast";
#else
        std::fprintf(stderr, "remotewm-stream-host: built without KWin (Wayland) capture\n");
        return 3;
#endif
    } else {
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
        x11cap = std::move(*cap);
        x11inj = std::move(*inj);
        inner = std::make_unique<X11Source>(*x11cap);
        X11Injector* xi = x11inj.get();
        injectRaw = [xi](const InputEvent& e) {
            switch (e.kind) {
                case InputKind::Key:
                    xi->key(static_cast<std::uint32_t>(e.a), static_cast<std::uint32_t>(e.b), e.pressed);
                    break;
                case InputKind::PointerAbs:
                    xi->pointer(e.a, e.b, e.c);
                    break;
                case InputKind::Wheel:
                    xi->wheel(e.a, e.b);
                    break;
                case InputKind::ReleaseAll:
                    xi->releaseAll();
                    break;
            }
        };
        flushRaw = [xi] { xi->flush(); };
    }
    if (!o.runAs.empty() && !dropPrivileges(o.runAs)) {
        std::fprintf(stderr, "remotewm-stream-host: cannot drop privileges to %s\n", o.runAs.c_str());
        return 3;
    }
    std::atomic<bool> inputOk{true};
    ConsoleSource source(*inner, o, inputOk);
    {  // ADR 0014: started for a display seat0 does not show (handoff / greeter): say so instead of serving it.
        const auto d = source.decision();
        const bool wrong = o.greeter ? d.view != ConsoleView::Greeter
                                     : (o.consolePolicy == "handoff" && d.view == ConsoleView::Greeter);
        if (wrong) {
            std::fprintf(stderr, "remotewm-stream-host: seat0 does not show %s; not serving it\n", o.display.c_str());
            if (o.readyFd >= 0) {
                const char* line = d.view == ConsoleView::Greeter ? "INACTIVE greeter\n" : "INACTIVE other\n";
                (void)!::write(o.readyFd, line, std::strlen(line));
                ::close(o.readyFd);
            }
            return kExitConsoleMoved;
        }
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
    std::fprintf(stderr, "remotewm-stream-host: %s, listening %s:%u (%s)\n", inner->describe().c_str(),
                 o.net.host.c_str(), boundPort, t.describe().c_str());
    if (o.readyFd >= 0) {
        char line[160];
        const int n = std::snprintf(line, sizeof line, "READY %u %u %u %s %s\n", boundPort, inner->width(),
                                    inner->height(), codecName(o.send.enc.codec), captureName.c_str());
        (void)!::write(o.readyFd, line, static_cast<std::size_t>(n));
        ::close(o.readyFd);
    }

    const auto exit = runSender(
        t, source,
        [&](const InputEvent& e) {
            if (!inputOk && e.kind != InputKind::ReleaseAll)
                return;  // ADR 0014: nothing reaches a screen this controller may not see (or that is not on seat0)
            injectRaw(e);
            flushRaw();
        },
        o.send, gStop);
    std::fprintf(stderr, "remotewm-stream-host: ended (%s%s)\n", toString(exit),
                 gConsoleMoved ? ", the console moved to another display" : "");
    if (gConsoleMoved)
        return kExitConsoleMoved;
    return exit == SenderExit::Stopped || exit == SenderExit::PeerGone ? 0 : 1;
}
