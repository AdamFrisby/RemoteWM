#include "meta.h"

#include "image.h"

using namespace remotewm::seamless;

namespace remotewm::agent {

void readWindowMeta(X& x, xcb_window_t win, RemoteWindow& w) {
    const Limits lim;
    const std::string cls = x.propBytes(win, XCB_ATOM_WM_CLASS, 512);  // "instance\0class\0"
    if (const auto nul = cls.find('\0'); nul != std::string::npos) {
        w.wmInstance = cls.substr(0, nul);
        w.wmClass = cls.substr(nul + 1);
        if (const auto end = w.wmClass.find('\0'); end != std::string::npos)
            w.wmClass.resize(end);
    }
    w.role = x.propBytes(win, x.atom("WM_WINDOW_ROLE"), 256);
    if (const auto end = w.role.find('\0'); end != std::string::npos)
        w.role.resize(end);
    if (auto tf = x.prop32(win, XCB_ATOM_WM_TRANSIENT_FOR, 1);
        !tf.empty() && tf[0] != 0 && tf[0] != x.root && tf[0] != win)
        w.transientFor = tf[0];
    // WM_SIZE_HINTS: flags, 4 obsolete fields, min w/h, max w/h, inc w/h, 2 aspect pairs, base w/h, gravity.
    if (const auto h = x.prop32(win, XCB_ATOM_WM_NORMAL_HINTS, 18); h.size() >= 11) {
        auto dim = [&](std::uint32_t v) {  // absurd values (INT_MAX "no limit", negatives) mean "not set"
            return v > static_cast<std::uint32_t>(lim.maxDimension) ? 0 : static_cast<std::int32_t>(v);
        };
        const std::uint32_t flags = h[0];
        if (flags & 16u)
            w.hints.min = Size{dim(h[5]), dim(h[6])};
        if (flags & 32u)
            w.hints.max = Size{dim(h[7]), dim(h[8])};
        if (flags & 64u)
            w.hints.inc = Size{dim(h[9]), dim(h[10])};
        if ((flags & 256u) && h.size() >= 17)
            w.hints.base = Size{dim(h[15]), dim(h[16])};
        if (w.hints.inc.w <= 1)
            w.hints.inc.w = 0;  // an increment of one pixel is no constraint
        if (w.hints.inc.h <= 1)
            w.hints.inc.h = 0;
    }
    if (const auto wh = x.prop32(win, XCB_ATOM_WM_HINTS, 9); !wh.empty() && (wh[0] & 256u))
        w.state.urgent = true;  // UrgencyHint
    for (auto a : x.prop32(win, x.atom("_NET_WM_STATE"), 32))
        if (a == x.atom("_NET_WM_STATE_DEMANDS_ATTENTION"))
            w.state.urgent = true;
}

std::uint32_t Icons::serial(X& x, xcb_window_t win) {
    if (auto it = state_.find(win); it != state_.end())
        return it->second;
    // Zero-length read: tells whether the property exists without transferring the pixels.
    auto r = own(xcb_get_property_reply(
        x.c, xcb_get_property(x.c, 0, win, x.atom("_NET_WM_ICON"), XCB_ATOM_CARDINAL, 0, 0), nullptr));
    const bool has = r && r->type == XCB_ATOM_CARDINAL && r->format == 32 && r->bytes_after >= 12;
    if (state_.size() > 4096)
        state_.clear();
    if (has && ++next_ == 0)
        next_ = 1;
    return state_[win] = has ? next_ : 0;
}

void Icons::forget(const std::map<RemoteWindowId, RemoteWindow>& known) {
    for (auto it = state_.begin(); it != state_.end();)
        it = known.contains(it->first) ? std::next(it) : state_.erase(it);
}

std::optional<WindowIcon> Icons::fetch(X& x, xcb_window_t win) {
    constexpr std::uint32_t kMaxItems = 2u << 20;  // 8 MiB of CARDINALs: several sizes up to 512x512 and more
    constexpr std::uint32_t kMaxSide = 1024;
    auto r = own(xcb_get_property_reply(
        x.c, xcb_get_property(x.c, 0, win, x.atom("_NET_WM_ICON"), XCB_ATOM_CARDINAL, 0, kMaxItems), nullptr));
    if (!r || r->format != 32)
        return std::nullopt;
    const auto* d = static_cast<const std::uint32_t*>(xcb_get_property_value(r.get()));
    const std::size_t n = static_cast<std::size_t>(xcb_get_property_value_length(r.get())) / 4;
    // Entries: width, height, width*height ARGB pixels; repeated.
    const std::uint32_t* best = nullptr;
    std::uint32_t bestW = 0, bestH = 0;
    for (std::size_t off = 0; off + 2 <= n;) {
        const std::uint32_t w = d[off], h = d[off + 1];
        if (w == 0 || h == 0 || w > kMaxSide || h > kMaxSide)
            break;  // malformed: stop, keep what we have
        const std::size_t pixels = static_cast<std::size_t>(w) * h;
        if (pixels > n - off - 2)
            break;
        const std::uint32_t side = std::max(w, h), bestSide = std::max(bestW, bestH);
        // Nearest to 48: the smallest icon that is at least 48, otherwise the largest one.
        const bool better = !best || (bestSide < 48 ? side > bestSide : (side >= 48 && side < bestSide));
        if (better) {
            best = d + off + 2;
            bestW = w;
            bestH = h;
        }
        off += 2 + pixels;
    }
    if (!best)
        return std::nullopt;
    Image img;
    img.width = static_cast<std::int32_t>(bestW);
    img.height = static_cast<std::int32_t>(bestH);
    img.bgra.resize(static_cast<std::size_t>(bestW) * bestH * 4);
    for (std::size_t i = 0; i < static_cast<std::size_t>(bestW) * bestH; ++i) {
        const std::uint32_t p = best[i];  // 0xAARRGGBB
        img.bgra[i * 4] = static_cast<std::uint8_t>(p);
        img.bgra[i * 4 + 1] = static_cast<std::uint8_t>(p >> 8);
        img.bgra[i * 4 + 2] = static_cast<std::uint8_t>(p >> 16);
        img.bgra[i * 4 + 3] = static_cast<std::uint8_t>(p >> 24);
    }
    Image small = fitWithin(img, Limits{}.maxIconExtent);
    if (small.bgra.empty())
        return std::nullopt;
    WindowIcon icon;
    icon.id = win;
    icon.serial = serial(x, win);
    icon.width = small.width;
    icon.height = small.height;
    icon.argb = std::move(small.bgra);
    return icon;
}

Rect workArea(X& x, int desktopW, int desktopH) {
    Rect all{0, 0, desktopW, desktopH};
    const auto wa = x.prop32(x.root, x.atom("_NET_WORKAREA"), 4);
    if (wa.size() < 4)
        return all;
    const Rect r{static_cast<std::int32_t>(wa[0]), static_cast<std::int32_t>(wa[1]), static_cast<std::int32_t>(wa[2]),
                 static_cast<std::int32_t>(wa[3])};
    const Rect clipped = intersect(r, all);
    return clipped.w < 64 || clipped.h < 64 ? all : clipped;
}

bool wmMaximises(X& x) {
    return x.supports("_NET_WM_STATE") && x.supports("_NET_WM_STATE_MAXIMIZED_VERT") &&
           x.supports("_NET_WM_STATE_MAXIMIZED_HORZ");
}

void setWmState(X& x, xcb_window_t win, bool add, const char* state1, const char* state2) {
    x.clientMessage(win, x.atom("_NET_WM_STATE"), add ? 1 : 0, x.atom(state1), state2 ? x.atom(state2) : 0,
                    2 /*pager*/);
}

void resizeWindow(X& x, const RemoteWindow& w, Size size, std::optional<Point> position) {
    const auto win = static_cast<xcb_window_t>(w.id);
    if (x.supports("_NET_MOVERESIZE_WINDOW")) {
        // NorthWestGravity: x,y address the frame's outer corner (see move_resize in main.cpp).
        std::uint32_t flags = 1u | (1u << 10) | (1u << 11) | (2u << 12);
        if (position)
            flags |= (1u << 8) | (1u << 9);
        x.clientMessage(win, x.atom("_NET_MOVERESIZE_WINDOW"), flags,
                        static_cast<std::uint32_t>(position ? position->x - w.frame.left : 0),
                        static_cast<std::uint32_t>(position ? position->y - w.frame.top : 0),
                        static_cast<std::uint32_t>(size.w), static_cast<std::uint32_t>(size.h));
    } else {
        std::uint32_t v[4];
        std::uint16_t mask = 0;
        int n = 0;
        if (position) {
            v[n++] = static_cast<std::uint32_t>(position->x);
            v[n++] = static_cast<std::uint32_t>(position->y);
            mask |= XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y;
        }
        v[n++] = static_cast<std::uint32_t>(size.w);
        v[n++] = static_cast<std::uint32_t>(size.h);
        mask |= XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT;
        xcb_configure_window(x.c, win, mask, v);
    }
}

}  // namespace remotewm::agent
