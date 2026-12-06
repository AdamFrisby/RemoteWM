// remotewm-rdp-dump: diagnostic client for the RDP engine (design M0.1).
//   remotewm-rdp-dump <host> <port> <user> [--domain D] [--seconds N] [--out file.ppm]
//                [--security nla|any|tls] [--pin SHA256HEX | --tofu] [--size WxH]
//                [--type TEXT] [--click X,Y] [--verbose] [--h264 auto|off]
// The password is read from stdin (no echo on a TTY). It is never accepted on argv or env.
#include <termios.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

#include "remotewm/base/log.h"
#include "remotewm/rdp/engine.h"
#include "remotewm/rdp/logic.h"

using namespace remotewm;
using namespace remotewm::rdp;

static SecureString readPassword() {
    termios old{};
    const bool tty = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &old) == 0;
    if (tty) {
        termios t = old;
        t.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        tcsetattr(STDIN_FILENO, TCSANOW, &t);
        std::fputs("Password: ", stderr);
    }
    std::string line;
    std::getline(std::cin, line);
    if (tty) {
        tcsetattr(STDIN_FILENO, TCSANOW, &old);
        std::fputc('\n', stderr);
    }
    SecureString s(line);
    volatile char* v = line.data();
    for (std::size_t i = 0; i < line.size(); ++i)
        v[i] = 0;
    return s;
}

static bool writePpm(const std::string& path, const MemoryFrameSink::Snapshot& s) {
    std::ofstream f(path, std::ios::binary);
    if (!f)
        return false;
    f << "P6\n" << s.width << " " << s.height << "\n255\n";
    std::string row(static_cast<std::size_t>(s.width) * 3, '\0');
    for (std::uint32_t y = 0; y < s.height; ++y) {
        const std::uint8_t* p = s.bgrx.data() + static_cast<std::size_t>(y) * s.width * 4;
        for (std::uint32_t x = 0; x < s.width; ++x) {
            row[x * 3 + 0] = static_cast<char>(p[x * 4 + 2]);
            row[x * 3 + 1] = static_cast<char>(p[x * 4 + 1]);
            row[x * 3 + 2] = static_cast<char>(p[x * 4 + 0]);
        }
        f.write(row.data(), static_cast<std::streamsize>(row.size()));
    }
    return static_cast<bool>(f);
}

// US-layout scancodes for a small ASCII subset (diagnostics only).
static bool asciiScancode(char c, std::uint8_t& sc, bool& shift) {
    static const char* rows[] = {"1234567890", "qwertyuiop", "asdfghjkl", "zxcvbnm"};
    static const std::uint8_t base[] = {0x02, 0x10, 0x1E, 0x2C};
    shift = false;
    if (c >= 'A' && c <= 'Z') {
        shift = true;
        c = static_cast<char>(c - 'A' + 'a');
    }
    if (c == ' ') {
        sc = 0x39;
        return true;
    }
    if (c == '\n') {
        sc = 0x1C;
        return true;
    }
    for (int r = 0; r < 4; ++r)
        if (const char* p = std::strchr(rows[r], c); p && c) {
            sc = static_cast<std::uint8_t>(base[r] + (p - rows[r]));
            return true;
        }
    return false;
}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(
            stderr,
            "usage: %s <host> <port> <user> [--domain D] [--seconds N] [--out f.ppm] "
            "[--security nla|any|tls] [--pin HEX|--tofu] [--size WxH] [--type TEXT] [--click X,Y] [--verbose]\n"
            "  [--audio] [--monitors WxH+X+Y,...] [--resize WxH] [--drive DIR[:rw]] [--gateway HOST[:PORT]]\n"
            "password is read from stdin\n",
            argv[0]);
        return 2;
    }
    RdpConnectParams p;
    p.host = argv[1];
    p.port = static_cast<std::uint16_t>(std::atoi(argv[2]));
    p.username = argv[3];
    p.width = 1280;
    p.height = 720;
    int seconds = 5;
    std::string out = "rdp-dump.ppm", typeText;
    bool tofu = false, verbose = false;
    int clickX = -1, clickY = -1;
    unsigned resizeW = 0, resizeH = 0;
    GfxH264Option h264 = GfxH264Option::Auto;
    for (int i = 4; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--domain")
            p.domain = next();
        else if (a == "--seconds")
            seconds = std::atoi(next().c_str());
        else if (a == "--out")
            out = next();
        else if (a == "--pin")
            p.pinnedCertSha256 = next();
        else if (a == "--tofu")
            tofu = true;
        else if (a == "--verbose")
            verbose = true;
        else if (a == "--type")
            typeText = next();
        else if (a == "--h264")
            h264 = parseGfxH264Option(next()).value_or(GfxH264Option::Auto);
        else if (a == "--security") {
            const std::string v = next();
            p.security = v == "tls"   ? SecurityPolicy::TlsOnly
                         : v == "any" ? SecurityPolicy::NlaOrTls
                                      : SecurityPolicy::NlaRequired;
        } else if (a == "--size") {
            unsigned w = 0, h = 0;
            if (std::sscanf(next().c_str(), "%ux%u", &w, &h) == 2) {
                p.width = w;
                p.height = h;
            }
        } else if (a == "--audio") {
            p.audioPlayback = true;
        } else if (a == "--resize") {
            std::sscanf(next().c_str(), "%ux%u", &resizeW, &resizeH);
        } else if (a == "--monitors") {
            std::string v = next();
            for (std::size_t pos = 0; pos < v.size();) {
                std::size_t comma = v.find(',', pos);
                if (comma == std::string::npos)
                    comma = v.size();
                int w = 0, h = 0, x = 0, y = 0;
                if (std::sscanf(v.substr(pos, comma - pos).c_str(), "%dx%d%d%d", &w, &h, &x, &y) == 4)
                    p.monitors.push_back(MonitorRequest{Rect{x, y, w, h}, p.monitors.empty(), 100});
                pos = comma + 1;
            }
        } else if (a == "--drive") {
            std::string v = next();
            p.drive.enabled = true;
            if (v.size() > 3 && v.substr(v.size() - 3) == ":rw") {
                p.drive.readOnly = false;
                v.resize(v.size() - 3);
            }
            p.drive.path = v;
        } else if (a == "--gateway") {
            std::string v = next();
            if (const auto c = v.rfind(':'); c != std::string::npos) {
                p.gateway.port = static_cast<std::uint16_t>(std::atoi(v.substr(c + 1).c_str()));
                v.resize(c);
            }
            p.gateway.host = v;
        } else if (a == "--click") {
            std::sscanf(next().c_str(), "%d,%d", &clickX, &clickY);
        } else {
            std::fprintf(stderr, "unknown option %s (passwords are never accepted on the command line)\n", a.c_str());
            return 2;
        }
    }
    log::setProcessName("remotewm-rdp-dump");
    log::setLevel(verbose ? log::Level::Debug : log::Level::Warn);
    p.quietFreeRdpLog = !verbose;

    SecureString password = readPassword();
    MemoryFrameSink sink;
    std::atomic<int> st{0};  // 1 connected, 2 disconnected
    std::optional<RdpError> error;
    RdpCallbacks cb;
    cb.onState = [&](ConnectionState s, const std::optional<RdpError>& e) {
        std::printf("state=%s\n", toString(s));
        if (s == ConnectionState::Connected)
            st = 1;
        if (s == ConnectionState::Disconnected) {
            error = e;
            st = 2;
        }
    };
    cb.onCredentials = [&](const CredentialRequest& r) -> std::optional<Credentials> {
        if (password.empty())
            return std::nullopt;
        Credentials c;
        c.username = r.usernameHint.empty() ? p.username : r.usernameHint;
        c.domain = p.domain;
        c.password = std::move(password);  // single use
        return c;
    };
    cb.onCertificate = [&](const CertificateInfo& c) {
        std::printf("certificate fingerprint_sha256=%s pin=%s subject=\"%s\"\n", c.fingerprintSha256.c_str(),
                    c.pin == PinStatus::Match      ? "match"
                    : c.pin == PinStatus::Mismatch ? "MISMATCH"
                                                   : "none",
                    c.subject.c_str());
        if (c.pin == PinStatus::NoPin && !tofu)
            std::fprintf(stderr, "unknown certificate; re-run with --pin %s (or --tofu to trust once)\n",
                         c.fingerprintSha256.c_str());
        return tofu ? CertDecision::AcceptOnce : CertDecision::Reject;
    };
    cb.onPointerShape = [](const PointerShape& s) {
        std::printf("pointer %ux%u hot=%u,%u\n", s.width, s.height, s.hotX, s.hotY);
    };
    cb.onRemoteClipboardFormats = [](const ClipFormatSet& f) {
        std::printf("remote clipboard formats: text=%d html=%d image=%d\n", f.text, f.html, f.image);
    };
    cb.onMonitorLayout = [](const MonitorLayout& l) {
        std::printf("layout desktop=%ux%u matches_request=%d max_monitors=%u monitors=%zu\n", l.desktopWidth,
                    l.desktopHeight, l.matchesRequest, l.maxMonitors, l.monitors.size());
    };
    cb.onDisplayRequestResult = [](const DisplayRequestResult& r) {
        std::printf("display request applied=%d size=%ux%u %s\n", r.applied, r.width, r.height,
                    r.status ? "" : r.status.error().message.c_str());
    };
    cb.onCapabilities = [](const RdpCapabilities& c) {
        std::printf("caps disp=%d max_monitors=%u multimon=%d clipboard=%d audio=%d drive=%d\n", c.dynamicResolution,
                    c.dispMaxMonitors, c.multiMonitor, c.clipboardText, c.audioPlayback, c.driveRedirection);
    };
    // --audio: PCM is counted and discarded (this tool never opens an audio device).
    struct CountingBackend : IAudioBackend {
        Status open(const AudioFormat& f) override {
            std::printf("audio open %u Hz %u ch\n", f.sampleRate, f.channels);
            return {};
        }
        Status write(std::span<const std::uint8_t> pcm) override {
            total += pcm.size();
            return {};
        }
        void close() override {
            std::printf("audio close, %llu bytes so far\n", static_cast<unsigned long long>(total));
        }
        std::uint64_t total = 0;
    };
    AudioPlayer player(
        [] { return std::make_unique<CountingBackend>(); },
        [](const AudioStatus& a) { std::printf("audio state=%s negotiated=%d\n", toString(a.state), a.negotiated); });
    player.setMuted(false);

    RdpEngine engine(sink, cb, p.audioPlayback ? &player : nullptr);
    {
        const auto d = decideGfxH264(h264, p.gfx, RdpEngine::h264Support());
        p.gfxH264 = d.enable;
        std::printf("h264 advertised=%d (%s)\n", d.enable ? 1 : 0, d.reason.c_str());
    }
    if (auto s = engine.start(p); !s) {
        std::fprintf(stderr, "start failed: %s: %s\n", remotewm::toString(s.error().code), s.error().message.c_str());
        return 2;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (st == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    int rc = 0;
    if (st == 1) {
        const auto c = engine.capabilities();
        std::printf(
            "connected freerdp=%s security=%s desktop=%ux%u gfx=%d disp=%d clipboard=%d suppress=%d audio=%d "
            "relmouse=%d unicode=%d h264=%d\n",
            c.freerdpVersion.c_str(), c.securityProtocol.c_str(), c.desktopWidth, c.desktopHeight, c.gfxPipeline,
            c.dynamicResolution, c.clipboardText, c.suppressOutput, c.audioPlayback, c.relativeMouse, c.unicodeInput,
            c.gfxH264);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (clickX >= 0) {
            const auto x = static_cast<std::uint16_t>(clickX), y = static_cast<std::uint16_t>(clickY);
            (void)engine.sendMouseMove(x, y);
            (void)engine.sendMouseButton(MouseButton::Left, true, x, y);
            (void)engine.sendMouseButton(MouseButton::Left, false, x, y);
        }
        for (char ch : typeText) {
            std::uint8_t sc = 0;
            bool shift = false;
            if (!asciiScancode(ch, sc, shift))
                continue;
            if (shift)
                (void)engine.sendKey(0x2A, false, true);
            (void)engine.sendKey(sc, false, true);
            (void)engine.sendKey(sc, false, false);
            if (shift)
                (void)engine.sendKey(0x2A, false, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        (void)engine.releaseAllKeys();
        if (resizeW) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            auto rs = engine.requestResize(resizeW, resizeH, 100, true);
            std::printf("resize request: %s\n", rs ? "sent" : rs.error().message.c_str());
        }
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
        while (st == 1 && std::chrono::steady_clock::now() < end)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const auto snap = sink.snapshot();
        if (snap.width && writePpm(out, snap))
            std::printf("wrote %s (%ux%u)\n", out.c_str(), snap.width, snap.height);
        else {
            std::fprintf(stderr, "could not write %s\n", out.c_str());
            rc = 1;
        }
    }
    engine.stop();
    const auto m = engine.metrics();
    std::printf("frames=%llu rects=%llu pixels=%llu dropped=%llu bytes_in=%lld bytes_out=%lld rtt_ms=n/a\n",
                static_cast<unsigned long long>(m.frames), static_cast<unsigned long long>(m.damageRects),
                static_cast<unsigned long long>(m.damagePixels), static_cast<unsigned long long>(m.droppedRects),
                m.bytesIn ? static_cast<long long>(*m.bytesIn) : -1LL,
                m.bytesOut ? static_cast<long long>(*m.bytesOut) : -1LL);
    if (error) {
        std::fprintf(stderr, "error: %s kind=%s: %s\n", remotewm::toString(error->error.code), toString(error->kind),
                     error->error.message.c_str());
        switch (error->kind) {
            case RdpErrorKind::Authentication:
                return 10;
            case RdpErrorKind::Identity:
                return 11;
            case RdpErrorKind::Network:
                return 12;
            default:
                return 1;
        }
    }
    return rc;
}
