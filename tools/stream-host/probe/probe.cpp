// remotewm-stream-probe: on-screen latency probe for the stream prototype and for RDP/VNC (same X server, same app).
// A full-screen override-redirect window that reacts to input and stamps machine-readable state into the top-left
// corner, so a client that only sees pixels can tell exactly which input a frame reflects and when it was painted.
//
// Strips (32 cells of 16x16 px each, white = 1, LSB first, rows at y = 0, 16, 32, 48, 64):
//   row 0  key presses received          row 1  paint time (CLOCK_MONOTONIC, microseconds, low 32 bits)
//   row 2  pointer motions received       row 3  animation frame counter        row 4  page (full-screen toggles)
// Keys: 'f' repaints the whole screen with the other of two text-like pages (full-screen change; the 64x64 square
// in the bottom-right corner is red on page 0, blue on page 1); 'm' toggles a 60 fps full-screen scroll animation;
// any other key draws one glyph-sized box at the text cursor (typing). Pointer motion draws a 24x24 square.
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <poll.h>
#include <time.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

namespace {

std::uint64_t nowUs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000ull + static_cast<std::uint64_t>(ts.tv_nsec) / 1000;
}

struct Probe {
    Display* dpy = nullptr;
    Window win = 0;
    GC gc = nullptr;
    int w = 0, h = 0;
    Pixmap page[2] = {0, 0};
    Pixmap scroll = 0;  // 2h tall
    unsigned long black = 0, white = 0;
    std::uint32_t keys = 0, motions = 0, anim = 0, pageNo = 0;
    bool animating = false;
    int textX = 40, textY = 120;
    int sqX = -1, sqY = -1;

    unsigned long rgb(int r, int g, int b) {
        XColor c;
        c.red = static_cast<unsigned short>(r * 257);
        c.green = static_cast<unsigned short>(g * 257);
        c.blue = static_cast<unsigned short>(b * 257);
        c.flags = DoRed | DoGreen | DoBlue;
        XAllocColor(dpy, DefaultColormap(dpy, DefaultScreen(dpy)), &c);
        return c.pixel;
    }

    // Text-like content: lines of word-sized dark boxes on a light background (realistic for screen codecs).
    void renderText(Drawable d, int height, unsigned long bg, unsigned long fg, unsigned seed) {
        XSetForeground(dpy, gc, bg);
        XFillRectangle(dpy, d, gc, 0, 0, static_cast<unsigned>(w), static_cast<unsigned>(height));
        std::mt19937 rng(seed);
        XSetForeground(dpy, gc, fg);
        for (int y = 100; y + 14 < height; y += 18)
            for (int x = 20; x < w - 40;) {
                const int word = 6 + static_cast<int>(rng() % 60);
                for (int c = 0; c < word; c += 7)
                    XFillRectangle(dpy, d, gc, x + c, y + static_cast<int>(rng() % 3), 5, 10 + rng() % 4);
                x += word + 8;
            }
    }

    void strip(int row, std::uint32_t v) {
        for (int i = 0; i < 32; ++i) {
            XSetForeground(dpy, gc, (v >> i) & 1 ? white : black);
            XFillRectangle(dpy, win, gc, i * 16, row * 16, 16, 16);
        }
    }
    void stamp() {
        strip(0, keys);
        strip(1, static_cast<std::uint32_t>(nowUs()));
        strip(2, motions);
        strip(3, anim);
        strip(4, pageNo);
        XFlush(dpy);
    }
    void showPage() {
        XCopyArea(dpy, page[pageNo & 1], win, gc, 0, 0, static_cast<unsigned>(w), static_cast<unsigned>(h), 0, 0);
        sqX = -1;
    }
};

}  // namespace

int main(int argc, char** argv) {
    const char* display = argc > 1 ? argv[1] : nullptr;
    Probe p;
    p.dpy = XOpenDisplay(display);
    if (!p.dpy) {
        std::fprintf(stderr, "remotewm-stream-probe: cannot open display\n");
        return 1;
    }
    const int scr = DefaultScreen(p.dpy);
    p.w = DisplayWidth(p.dpy, scr);
    p.h = DisplayHeight(p.dpy, scr);
    XSetWindowAttributes a{};
    a.override_redirect = True;
    a.background_pixel = BlackPixel(p.dpy, scr);
    a.event_mask = KeyPressMask | PointerMotionMask | ButtonPressMask | ExposureMask;
    p.win =
        XCreateWindow(p.dpy, RootWindow(p.dpy, scr), 0, 0, static_cast<unsigned>(p.w), static_cast<unsigned>(p.h), 0,
                      CopyFromParent, InputOutput, CopyFromParent, CWOverrideRedirect | CWBackPixel | CWEventMask, &a);
    p.gc = XCreateGC(p.dpy, p.win, 0, nullptr);
    p.black = p.rgb(0, 0, 0);
    p.white = p.rgb(255, 255, 255);
    const int depth = DefaultDepth(p.dpy, scr);
    for (int i = 0; i < 2; ++i) {
        p.page[i] = XCreatePixmap(p.dpy, p.win, static_cast<unsigned>(p.w), static_cast<unsigned>(p.h),
                                  static_cast<unsigned>(depth));
        p.renderText(p.page[i], p.h, i ? p.rgb(236, 240, 248) : p.rgb(250, 248, 236),
                     i ? p.rgb(30, 40, 90) : p.rgb(60, 30, 20), 11u + i);
        XSetForeground(p.dpy, p.gc, i ? p.rgb(0, 0, 255) : p.rgb(255, 0, 0));
        XFillRectangle(p.dpy, p.page[i], p.gc, p.w - 64, p.h - 64, 64, 64);
    }
    p.scroll = XCreatePixmap(p.dpy, p.win, static_cast<unsigned>(p.w), static_cast<unsigned>(2 * p.h),
                             static_cast<unsigned>(depth));
    p.renderText(p.scroll, 2 * p.h, p.rgb(245, 245, 245), p.rgb(20, 20, 20), 99u);
    XMapRaised(p.dpy, p.win);
    XSync(p.dpy, False);
    XSetInputFocus(p.dpy, p.win, RevertToParent, CurrentTime);
    p.showPage();
    p.stamp();

    const std::uint64_t periodUs = 16'667;
    std::uint64_t nextTick = 0;
    for (;;) {
        int timeout = -1;
        if (p.animating) {
            const std::uint64_t now = nowUs();
            timeout = nextTick > now ? static_cast<int>((nextTick - now) / 1000) : 0;
        }
        if (!XPending(p.dpy)) {
            pollfd pf{ConnectionNumber(p.dpy), POLLIN, 0};
            ::poll(&pf, 1, timeout);
        }
        while (XPending(p.dpy)) {
            XEvent ev;
            XNextEvent(p.dpy, &ev);
            if (ev.type == Expose && ev.xexpose.count == 0) {
                p.showPage();
                p.stamp();
            } else if (ev.type == KeyPress) {
                ++p.keys;
                const KeySym ks = XLookupKeysym(&ev.xkey, 0);
                if (ks == XK_f) {
                    ++p.pageNo;
                    p.showPage();
                } else if (ks == XK_m) {
                    p.animating = !p.animating;
                    nextTick = nowUs();
                } else if (ks == XK_Escape) {
                    return 0;
                } else {
                    XSetForeground(p.dpy, p.gc, p.black);
                    XFillRectangle(p.dpy, p.win, p.gc, p.textX, p.textY, 9, 16);
                    p.textX += 12;
                    if (p.textX > p.w - 60) {
                        p.textX = 40;
                        p.textY += 22;
                    }
                    if (p.textY > p.h - 100) {
                        p.textY = 120;
                        p.showPage();
                    }
                }
                p.stamp();
            } else if (ev.type == MotionNotify) {
                ++p.motions;
                if (p.sqX >= 0)
                    XCopyArea(p.dpy, p.page[p.pageNo & 1], p.win, p.gc, p.sqX, p.sqY, 24, 24, p.sqX, p.sqY);
                p.sqX = ev.xmotion.x;
                p.sqY = std::max(ev.xmotion.y, 90);
                XSetForeground(p.dpy, p.gc, p.rgb(0, 160, 0));
                XFillRectangle(p.dpy, p.win, p.gc, p.sqX, p.sqY, 24, 24);
                p.stamp();
            }
        }
        if (p.animating && nowUs() >= nextTick) {
            ++p.anim;
            const int off = static_cast<int>((p.anim * 6) % static_cast<std::uint32_t>(p.h));
            XCopyArea(p.dpy, p.scroll, p.win, p.gc, 0, off, static_cast<unsigned>(p.w), static_cast<unsigned>(p.h), 0,
                      0);
            p.stamp();
            nextTick += periodUs;
            if (nowUs() > nextTick + periodUs)
                nextTick = nowUs() + periodUs;  // fell behind: do not burst
        }
    }
}
