#include "x11_capture.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <sys/ipc.h>
#include <sys/shm.h>

#include <algorithm>
#include <cstring>
#include <set>

#include "remotewm/stream/packetizer.h"  // before Xlib: X11 #defines None/Status

namespace remotewm::streamhost {

struct X11Capture::Impl {
    Display* dpy = nullptr;
    Window root = 0;
    Damage damage = 0;
    int damageEvent = 0, fixesEvent = 0;
    XserverRegion region = 0;
    XShmSegmentInfo shm{};
    XImage* full = nullptr;  // full-screen shm image; sub-rect reads use temporary XImages into the same segment
    ~Impl() {
        if (full) {
            XShmDetach(dpy, &shm);
            XDestroyImage(full);
            shmdt(shm.shmaddr);
        }
        if (region)
            XFixesDestroyRegion(dpy, region);
        if (damage)
            XDamageDestroy(dpy, damage);
        if (dpy)
            XCloseDisplay(dpy);
    }
};

X11Capture::~X11Capture() = default;

Result<std::unique_ptr<X11Capture>> X11Capture::open(const std::string& display) {
    std::unique_ptr<X11Capture> c(new X11Capture());
    c->impl_ = std::make_unique<Impl>();
    auto& im = *c->impl_;
    im.dpy = XOpenDisplay(display.c_str());
    if (!im.dpy)
        return fail(ErrorCode::Unavailable, "cannot open X display " + display);
    im.root = DefaultRootWindow(im.dpy);
    XWindowAttributes a;
    XGetWindowAttributes(im.dpy, im.root, &a);
    c->w_ = static_cast<std::uint32_t>(a.width) & ~1u;  // video codecs want even sizes
    c->h_ = static_cast<std::uint32_t>(a.height) & ~1u;
    if (a.depth != 24 && a.depth != 32)
        return fail(ErrorCode::Unsupported, "X depth must be 24/32");
    int err = 0;
    if (!XDamageQueryExtension(im.dpy, &im.damageEvent, &err))
        return fail(ErrorCode::Unsupported, "no XDamage");
    if (!XFixesQueryExtension(im.dpy, &im.fixesEvent, &err))
        return fail(ErrorCode::Unsupported, "no XFixes");
    if (!XShmQueryExtension(im.dpy))
        return fail(ErrorCode::Unsupported, "no MIT-SHM");
    // NonEmpty: one notification when the region becomes non-empty; we subtract it at capture time.
    im.damage = XDamageCreate(im.dpy, im.root, XDamageReportNonEmpty);
    im.region = XFixesCreateRegion(im.dpy, nullptr, 0);
    XFixesSelectCursorInput(im.dpy, im.root, XFixesDisplayCursorNotifyMask);
    im.full =
        XShmCreateImage(im.dpy, DefaultVisual(im.dpy, DefaultScreen(im.dpy)), static_cast<unsigned>(a.depth), ZPixmap,
                        nullptr, &im.shm, static_cast<unsigned>(a.width), static_cast<unsigned>(a.height));
    if (!im.full)
        return fail(ErrorCode::Internal, "XShmCreateImage");
    im.shm.shmid =
        shmget(IPC_PRIVATE, static_cast<std::size_t>(im.full->bytes_per_line) * im.full->height, IPC_CREAT | 0600);
    if (im.shm.shmid < 0)
        return fail(ErrorCode::ResourceExhausted, "shmget");
    im.shm.shmaddr = im.full->data = static_cast<char*>(shmat(im.shm.shmid, nullptr, 0));
    im.shm.readOnly = False;
    XShmAttach(im.dpy, &im.shm);
    XSync(im.dpy, False);
    shmctl(im.shm.shmid, IPC_RMID, nullptr);  // freed when both sides detach
    c->frame_.assign(std::size_t{c->w_} * c->h_ * 4, 0);
    c->allDamaged_ = true;
    c->damaged_ = true;
    c->firstDamageNs_ = stream::nowNs();
    return c;
}

int X11Capture::fd() const noexcept {
    return ConnectionNumber(impl_->dpy);
}

std::string X11Capture::describe() const {
    return "X11 " + std::string(DisplayString(impl_->dpy)) + " " + std::to_string(w_) + "x" + std::to_string(h_) +
           " XDamage+XShm+XFixes";
}

bool X11Capture::pump() {
    auto& im = *impl_;
    while (XPending(im.dpy)) {
        XEvent ev;
        XNextEvent(im.dpy, &ev);
        if (ev.type == im.damageEvent + XDamageNotify) {
            if (!damaged_)
                firstDamageNs_ = stream::nowNs();
            damaged_ = true;
        } else if (ev.type == im.fixesEvent + XFixesCursorNotify) {
            cursorChanged_ = true;
        }
    }
    return damaged_;
}

void X11Capture::markAllDamaged() {
    if (!damaged_)
        firstDamageNs_ = stream::nowNs();
    allDamaged_ = damaged_ = true;
}

std::vector<stream::Rect> X11Capture::capture(bool& full) {
    auto& im = *impl_;
    std::vector<stream::Rect> rects;
    XDamageSubtract(im.dpy, im.damage, None, im.region);
    int n = 0;
    XRectangle* xr = XFixesFetchRegion(im.dpy, im.region, &n);
    std::uint64_t area = 0;
    for (int i = 0; i < n; ++i) {
        stream::Rect r{static_cast<std::uint32_t>(std::max<short>(0, xr[i].x)),
                       static_cast<std::uint32_t>(std::max<short>(0, xr[i].y)), xr[i].width, xr[i].height};
        if (r.x >= w_ || r.y >= h_)
            continue;
        r.w = std::min(r.w, w_ - r.x);
        r.h = std::min(r.h, h_ - r.y);
        if (r.w && r.h) {
            rects.push_back(r);
            area += std::uint64_t{r.w} * r.h;
        }
    }
    if (xr)
        XFree(xr);
    full = allDamaged_ || rects.size() > 64 || area * 2 > std::uint64_t{w_} * h_;
    if (full) {
        XShmGetImage(im.dpy, im.root, im.full, 0, 0, AllPlanes);
        const auto bpl = static_cast<std::size_t>(im.full->bytes_per_line);
        for (std::uint32_t y = 0; y < h_; ++y)
            std::memcpy(frame_.data() + std::size_t{y} * w_ * 4, im.full->data + y * bpl, std::size_t{w_} * 4);
        rects.clear();
    } else {
        // Each rectangle is read into the start of the shm segment as a packed w*4 image, then copied into place.
        for (const auto& r : rects) {
            XImage* sub =
                XShmCreateImage(im.dpy, DefaultVisual(im.dpy, DefaultScreen(im.dpy)),
                                static_cast<unsigned>(im.full->depth), ZPixmap, im.shm.shmaddr, &im.shm, r.w, r.h);
            if (!sub)
                continue;
            XShmGetImage(im.dpy, im.root, sub, static_cast<int>(r.x), static_cast<int>(r.y), AllPlanes);
            const auto bpl = static_cast<std::size_t>(sub->bytes_per_line);
            for (std::uint32_t y = 0; y < r.h; ++y)
                std::memcpy(frame_.data() + (std::size_t{r.y + y} * w_ + r.x) * 4, sub->data + y * bpl,
                            std::size_t{r.w} * 4);
            sub->data = nullptr;
            XDestroyImage(sub);
        }
    }
    allDamaged_ = false;
    damaged_ = false;
    return rects;
}

std::optional<CursorImage> X11Capture::takeCursorShape() {
    if (!cursorChanged_)
        return std::nullopt;
    cursorChanged_ = false;
    XFixesCursorImage* ci = XFixesGetCursorImage(impl_->dpy);
    if (!ci)
        return std::nullopt;
    CursorImage c;
    c.width = static_cast<std::uint16_t>(std::min<unsigned>(ci->width, 128));
    c.height = static_cast<std::uint16_t>(std::min<unsigned>(ci->height, 128));
    c.hotX = static_cast<std::uint16_t>(std::min<unsigned>(ci->xhot, c.width ? c.width - 1u : 0u));
    c.hotY = static_cast<std::uint16_t>(std::min<unsigned>(ci->yhot, c.height ? c.height - 1u : 0u));
    c.serial = static_cast<std::uint32_t>(ci->cursor_serial);
    c.bgra.resize(std::size_t{c.width} * c.height * 4);
    for (std::uint32_t y = 0; y < c.height; ++y)
        for (std::uint32_t x = 0; x < c.width; ++x) {
            const auto v = static_cast<std::uint32_t>(ci->pixels[y * ci->width + x]);  // ARGB premultiplied, in a long
            std::memcpy(&c.bgra[(std::size_t{y} * c.width + x) * 4], &v, 4);
        }
    XFree(ci);
    if (!c.width || !c.height)
        return std::nullopt;
    return c;
}

bool X11Capture::pointer(std::int32_t& x, std::int32_t& y) {
    Window r, ch;
    int rx, ry, wx, wy;
    unsigned mask;
    if (!XQueryPointer(impl_->dpy, impl_->root, &r, &ch, &rx, &ry, &wx, &wy, &mask))
        return false;
    x = rx;
    y = ry;
    return true;
}

// ---- injection ---------------------------------------------------------------------------------------------------
struct X11Injector::Impl {
    Display* dpy = nullptr;
    std::uint32_t buttons = 0;
    std::set<unsigned> heldKeys;
    ~Impl() {
        if (dpy)
            XCloseDisplay(dpy);
    }
};

X11Injector::~X11Injector() = default;

Result<std::unique_ptr<X11Injector>> X11Injector::open(const std::string& display) {
    std::unique_ptr<X11Injector> j(new X11Injector());
    j->impl_ = std::make_unique<Impl>();
    j->impl_->dpy = XOpenDisplay(display.c_str());
    if (!j->impl_->dpy)
        return fail(ErrorCode::Unavailable, "cannot open X display " + display);
    int ev, er, maj, min;
    if (!XTestQueryExtension(j->impl_->dpy, &ev, &er, &maj, &min))
        return fail(ErrorCode::Unsupported, "no XTEST");
    return j;
}

void X11Injector::key(std::uint32_t keysym, std::uint32_t keycode, bool pressed) {
    auto& im = *impl_;
    unsigned kc = keysym ? XKeysymToKeycode(im.dpy, keysym) : 0;
    if (!kc && keycode >= 8 && keycode < 256)
        kc = keycode;
    if (!kc)
        return;
    XTestFakeKeyEvent(im.dpy, kc, pressed ? True : False, CurrentTime);
    if (pressed)
        im.heldKeys.insert(kc);
    else
        im.heldKeys.erase(kc);
}

void X11Injector::pointer(std::int32_t x, std::int32_t y, std::uint32_t buttons) {
    auto& im = *impl_;
    XTestFakeMotionEvent(im.dpy, -1, x, y, CurrentTime);
    // remotewm::v1::PointerButtonMask: 1 left, 2 right, 4 middle, 8 back, 16 forward -> X buttons 1, 3, 2, 8, 9
    static constexpr std::pair<std::uint32_t, unsigned> map[] = {{1, 1}, {2, 3}, {4, 2}, {8, 8}, {16, 9}};
    for (auto [bit, xb] : map)
        if ((buttons ^ im.buttons) & bit)
            XTestFakeButtonEvent(im.dpy, xb, (buttons & bit) ? True : False, CurrentTime);
    im.buttons = buttons;
}

void X11Injector::wheel(std::int32_t dx, std::int32_t dy) {
    auto clicks = [&](std::int32_t d, unsigned pos, unsigned neg) {
        const int n = std::clamp((std::abs(d) + 119) / 120, 0, 16);
        for (int i = 0; i < n; ++i) {
            XTestFakeButtonEvent(impl_->dpy, d > 0 ? pos : neg, True, CurrentTime);
            XTestFakeButtonEvent(impl_->dpy, d > 0 ? pos : neg, False, CurrentTime);
        }
    };
    clicks(dy, 4, 5);  // positive = away from the user = scroll up (button 4), as the VNC worker maps it
    clicks(dx, 6, 7);
}

void X11Injector::releaseAll() {
    auto& im = *impl_;
    for (unsigned kc : im.heldKeys)
        XTestFakeKeyEvent(im.dpy, kc, False, CurrentTime);
    im.heldKeys.clear();
    static constexpr std::pair<std::uint32_t, unsigned> map[] = {{1, 1}, {2, 3}, {4, 2}, {8, 8}, {16, 9}};
    for (auto [bit, xb] : map)
        if (im.buttons & bit)
            XTestFakeButtonEvent(im.dpy, xb, False, CurrentTime);
    im.buttons = 0;
}

void X11Injector::flush() {
    XFlush(impl_->dpy);
}

}  // namespace remotewm::streamhost
