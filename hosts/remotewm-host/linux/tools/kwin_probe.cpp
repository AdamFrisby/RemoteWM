// remotewm-kwin-probe: checks what a KWin session gives RemoteWM (ADR 0015) and writes evidence. Verification tool,
// never shipped. Needs a desktop file granting zkde_screencast_unstable_v1 / org_kde_kwin_fake_input to its path.
//
//   remotewm-kwin-probe globals
//   remotewm-kwin-probe window UUID OUT.png [--frames N]   stream_window: first (or N-th) frame to PNG
//   remotewm-kwin-probe output NAME OUT.png                 stream_output (cursor as metadata)
//   remotewm-kwin-probe region X Y W H OUT.png              stream_region (logical coordinates)
//   remotewm-kwin-probe virtual W H SECONDS OUT.png         stream_virtual_output for SECONDS, last frame to PNG
//   remotewm-kwin-probe keysyms TEXT                        fake_input keyboard_keysym per character (v6)
//   remotewm-kwin-probe keysyms-stdin                      one line from stdin (a password), then Return
//   remotewm-kwin-probe latency-output NAME N | latency-window UUID N   key -> captured frame latency
//   remotewm-kwin-probe click X Y                           absolute pointer + left click (compositor coordinates)
#include <linux/input-event-codes.h>
#include <poll.h>
#include <time.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "remotewm/host/image.h"
#include "remotewm/kwin/pipewire_capture.h"
#include "remotewm/kwin/wayland_client.h"

using namespace remotewm;

namespace {
std::uint64_t nowMs() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000 + static_cast<std::uint64_t>(ts.tv_nsec) / 1000000;
}

// Runs both loops until `done` or the deadline.
template <typename F>
bool pumpUntil(kwin::WaylandClient& wl, kwin::PipeWireLoop* pw, int timeoutMs, F done) {
    const std::uint64_t until = nowMs() + static_cast<std::uint64_t>(timeoutMs);
    while (!done()) {
        if (nowMs() >= until)
            return false;
        if (!wl.prepare())
            return false;
        pollfd fds[2] = {{wl.fd(), POLLIN, 0}, {pw ? pw->fd() : -1, POLLIN, 0}};
        ::poll(fds, pw ? 2 : 1, 20);
        if (fds[0].revents & POLLIN)
            wl.readAndDispatch();
        if (pw)
            pw->iterate();
    }
    return true;
}

bool writePng(const kwin::PipeWireStream& s, const std::string& path) {
    host::Image img;
    img.width = s.width();
    img.height = s.height();
    img.bgra = s.pixels();
    const auto png = host::encodePng(img, s.hasAlpha());
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    return static_cast<bool>(f);
}

int captureStream(kwin::WaylandClient& wl, std::unique_ptr<kwin::ScreencastStream> sc, const std::string& out,
                  int frames, int holdMs) {
    if (!sc) {
        std::fprintf(stderr, "screencast global missing\n");
        return 2;
    }
    if (!pumpUntil(wl, nullptr, 5000, [&] { return sc->state() != kwin::ScreencastStream::State::Pending; }) ||
        sc->state() != kwin::ScreencastStream::State::Ready) {
        std::fprintf(stderr, "stream not created: %s\n", sc->error().c_str());
        return 3;
    }
    std::printf("node %u\n", sc->node());
    std::string err;
    auto pw = kwin::PipeWireLoop::create(err);
    if (!pw) {
        std::fprintf(stderr, "pipewire: %s\n", err.c_str());
        return 4;
    }
    auto st = kwin::PipeWireStream::connect(*pw, sc->node(), "remotewm-kwin-probe", err);
    if (!st) {
        std::fprintf(stderr, "pipewire stream: %s\n", err.c_str());
        return 4;
    }
    const std::uint64_t t0 = nowMs();
    if (!pumpUntil(wl, pw.get(), 8000,
                   [&] { return st->failed() || st->frameSerial() >= static_cast<std::uint64_t>(frames); })) {
        std::fprintf(stderr, "no frame (streaming=%d failed=%d %s)\n", st->streaming(), st->failed(),
                     st->error().c_str());
        return 5;
    }
    if (st->failed()) {
        std::fprintf(stderr, "stream failed: %s\n", st->error().c_str());
        return 5;
    }
    std::printf("first frame after %llu ms: %dx%d alpha=%d\n", static_cast<unsigned long long>(nowMs() - t0),
                st->width(), st->height(), st->hasAlpha());
    if (holdMs > 0)
        pumpUntil(wl, pw.get(), holdMs, [] { return false; });
    std::printf("frames %llu cursor present=%d visible=%d at %d,%d shape %dx%d\n",
                static_cast<unsigned long long>(st->frameSerial()), st->cursor().present, st->cursor().visible,
                st->cursor().x, st->cursor().y, st->cursor().width, st->cursor().height);
    return writePng(*st, out) ? 0 : 6;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: see the header of tools/kwin_probe.cpp\n");
        return 1;
    }
    std::string err;
    auto wl = kwin::WaylandClient::connect("", err);
    if (!wl) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 2;
    }
    const std::string cmd = argv[1];
    if (cmd == "globals") {
        std::printf("screencast v%u fake_input v%u keymap %zu bytes\n", wl->screencastVersion(), wl->fakeInputVersion(),
                    wl->keymap().size());
        for (const auto& o : wl->outputs())
            std::printf("output %s at %d,%d mode %dx%d scale %d\n", o->name.c_str(), o->x, o->y, o->modeWidth,
                        o->modeHeight, o->scale);
        return 0;
    }
    if (cmd == "window" && argc >= 4) {
        const int frames = argc >= 6 && std::string(argv[4]) == "--frames" ? std::atoi(argv[5]) : 1;
        return captureStream(*wl, wl->streamWindow(argv[2], kwin::PointerMode::Hidden), argv[3], frames, 0);
    }
    if (cmd == "output" && argc >= 4) {
        const auto* o = wl->outputByName(argv[2]);
        if (!o) {
            std::fprintf(stderr, "no output %s\n", argv[2]);
            return 2;
        }
        return captureStream(*wl, wl->streamOutput(*o, kwin::PointerMode::Metadata), argv[3], 1, 500);
    }
    if (cmd == "region" && argc >= 7) {
        return captureStream(*wl,
                             wl->streamRegion(std::atoi(argv[2]), std::atoi(argv[3]), std::atoi(argv[4]),
                                              std::atoi(argv[5]), 1.0, kwin::PointerMode::Hidden),
                             argv[6], 1, 0);
    }
    if (cmd == "virtual" && argc >= 6) {
        return captureStream(*wl,
                             wl->streamVirtualOutput("RemoteWM-probe", "RemoteWM probe", std::atoi(argv[2]),
                                                     std::atoi(argv[3]), 1.0, kwin::PointerMode::Metadata),
                             argv[5], 1, std::atoi(argv[4]) * 1000);
    }
    if (cmd == "keysyms" && argc >= 3) {
        wl->authenticate("RemoteWM probe", "verification");
        for (const char* p = argv[2]; *p; ++p) {
            const auto sym = static_cast<std::uint32_t>(static_cast<unsigned char>(*p));
            wl->keysym(sym == '\n' ? 0xff0d : sym, true);
            wl->keysym(sym == '\n' ? 0xff0d : sym, false);
            wl->roundtrip();
        }
        return 0;
    }
    if ((cmd == "latency-output" || cmd == "latency-window") && argc >= 4) {
        // Input-to-capture latency of KWin's screencast: a key typed (fake_input) into the focused text field, then the
        // time until PipeWire delivers the first frame after it; the character is deleted again with BackSpace.
        // latency-output NAME N | latency-window UUID N
        const int n = std::atoi(argv[3]);
        std::unique_ptr<kwin::ScreencastStream> sc;
        if (cmd == "latency-output") {
            const auto* o = wl->outputByName(argv[2]);
            if (!o)
                return 2;
            sc = wl->streamOutput(*o, kwin::PointerMode::Hidden);
        } else {
            sc = wl->streamWindow(argv[2], kwin::PointerMode::Hidden);
        }
        if (!sc ||
            !pumpUntil(*wl, nullptr, 5000, [&] { return sc->state() != kwin::ScreencastStream::State::Pending; }) ||
            sc->state() != kwin::ScreencastStream::State::Ready)
            return 3;
        std::string why;
        auto pw = kwin::PipeWireLoop::create(why);
        auto st = pw ? kwin::PipeWireStream::connect(*pw, sc->node(), "remotewm-kwin-latency", why) : nullptr;
        if (!st || !pumpUntil(*wl, pw.get(), 5000, [&] { return st->hasFrame(); }))
            return 4;
        wl->authenticate("RemoteWM probe", "latency");
        std::vector<double> ms;
        auto oneKey = [&](std::uint32_t sym) -> double {
            pumpUntil(*wl, pw.get(), 150, [] { return false; });  // let the previous change settle
            const std::uint64_t before = st->frameSerial();
            timespec t0{};
            ::clock_gettime(CLOCK_MONOTONIC, &t0);
            wl->keysym(sym, true);
            wl->keysym(sym, false);
            wl->flush();
            if (!pumpUntil(*wl, pw.get(), 1000, [&] { return st->frameSerial() > before; }))
                return -1;
            const double t1 = static_cast<double>(st->lastFrameNs());
            return (t1 - (static_cast<double>(t0.tv_sec) * 1e9 + static_cast<double>(t0.tv_nsec))) / 1e6;
        };
        for (int k = 0; k < n; ++k) {
            const double a = oneKey('x');
            if (a >= 0)
                ms.push_back(a);
            oneKey(0xff08);  // BackSpace
        }
        std::sort(ms.begin(), ms.end());
        if (ms.empty())
            return 5;
        auto pct = [&](double q) {
            return ms[std::min(ms.size() - 1, static_cast<std::size_t>(q * static_cast<double>(ms.size())))];
        };
        std::printf("%s: %zu samples, key -> captured frame p50 %.2f ms, p95 %.2f ms, min %.2f, max %.2f\n",
                    cmd.c_str(), ms.size(), pct(0.5), pct(0.95), ms.front(), ms.back());
        return 0;
    }
    if (cmd == "keysyms-stdin") {  // a secret: never on argv; typed followed by Return
        wl->authenticate("RemoteWM probe", "verification");
        std::string line;
        for (int ch; (ch = std::getchar()) != EOF && ch != '\n';)
            line.push_back(static_cast<char>(ch));
        for (unsigned char ch : line) {
            wl->keysym(ch, true);
            wl->keysym(ch, false);
            wl->roundtrip();
        }
        wl->keysym(0xff0d, true);
        wl->keysym(0xff0d, false);
        wl->roundtrip();
        std::fill(line.begin(), line.end(), '\0');
        return 0;
    }
    if (cmd == "click" && argc >= 4) {
        wl->authenticate("RemoteWM probe", "verification");
        wl->pointerMotionAbsolute(std::atof(argv[2]), std::atof(argv[3]));
        wl->roundtrip();
        wl->button(BTN_LEFT, true);
        wl->button(BTN_LEFT, false);
        wl->roundtrip();
        return 0;
    }
    std::fprintf(stderr, "unknown command\n");
    return 1;
}
