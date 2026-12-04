#include "capture.h"

#include <sys/ipc.h>
#include <sys/shm.h>
#include <xcb/composite.h>
#include <xcb/shm.h>
#include <xcb/xfixes.h>

#include <bit>
#include <cstdio>

using namespace rws::seamless;

namespace rws::agent {

namespace {
static_assert(std::endian::native == std::endian::little, "pixel conversion assumes a little-endian host");
constexpr std::size_t kBandPixels = 256 * 1024;        // pixels read from the X server per request (1 MiB)
constexpr std::size_t kMessageTarget = 2u << 20;       // start a new binary message beyond this payload size
constexpr std::size_t kMaxRegionRects = 24;            // more damage rects than this collapse to their extents
constexpr std::size_t kShmBytes = kBandPixels * 4 + 64 * 1024;
}  // namespace

Capture::Capture(X& x) : x_(x) {
    xcb_connection_t* c = x_.c;
    const auto* comp = xcb_get_extension_data(c, &xcb_composite_id);
    const auto* dmg = xcb_get_extension_data(c, &xcb_damage_id);
    const auto* fix = xcb_get_extension_data(c, &xcb_xfixes_id);
    if (!comp || !comp->present) { reason_ = "X server has no Composite extension"; return; }
    if (!dmg || !dmg->present) { reason_ = "X server has no Damage extension"; return; }
    if (!fix || !fix->present) { reason_ = "X server has no XFixes extension"; return; }
    auto cv = own(xcb_composite_query_version_reply(c, xcb_composite_query_version(c, 0, 4), nullptr));
    if (!cv || (cv->major_version == 0 && cv->minor_version < 2)) { reason_ = "Composite >= 0.2 required"; return; }
    auto dv = own(xcb_damage_query_version_reply(c, xcb_damage_query_version(c, 1, 1), nullptr));
    if (!dv) { reason_ = "Damage version query failed"; return; }
    auto fv = own(xcb_xfixes_query_version_reply(c, xcb_xfixes_query_version(c, 5, 0), nullptr));
    if (!fv || fv->major_version < 2) { reason_ = "XFixes >= 2 required"; return; }
    damageEvent_ = dmg->first_event;
    xfixesEvent_ = fix->first_event;
    const xcb_setup_t* setup = xcb_get_setup(c);
    if (setup->image_byte_order != XCB_IMAGE_ORDER_LSB_FIRST) { reason_ = "unsupported X server byte order"; return; }
    bool bpp24 = false;
    for (auto it = xcb_setup_pixmap_formats_iterator(setup); it.rem; xcb_format_next(&it))
        if (it.data->depth == 24 && it.data->bits_per_pixel == 32) bpp24 = true;
    if (!bpp24) { reason_ = "X server does not use 32 bits per pixel for depth 24"; return; }
    const auto* shm = xcb_get_extension_data(c, &xcb_shm_id);
    if (shm && shm->present) {
        auto sv = own(xcb_shm_query_version_reply(c, xcb_shm_query_version(c), nullptr));
        shm_ = sv != nullptr;
    }
    available_ = true;
}

Capture::~Capture() {
    if (shmAddr_) shmdt(shmAddr_);
}

bool Capture::ensureShm() {
    if (!shm_) return false;
    if (shmAddr_) return true;
    shm_ = false;  // until proven working
    const int id = shmget(IPC_PRIVATE, kShmBytes, IPC_CREAT | 0600);
    if (id < 0) return false;
    void* addr = shmat(id, nullptr, 0);
    if (addr == reinterpret_cast<void*>(-1)) { shmctl(id, IPC_RMID, nullptr); return false; }
    const std::uint32_t seg = xcb_generate_id(x_.c);
    auto err = own(xcb_request_check(x_.c, xcb_shm_attach_checked(x_.c, seg, static_cast<std::uint32_t>(id), 0)));
    shmctl(id, IPC_RMID, nullptr);  // freed once both sides detach
    if (err) {  // e.g. X server in another IPC namespace or running as another user
        shmdt(addr);
        std::fputs("rws-seamless-agent: MIT-SHM attach refused; reading window pixels with GetImage\n", stderr);
        return false;
    }
    shmSeg_ = seg;
    shmAddr_ = static_cast<std::uint8_t*>(addr);
    shmSize_ = kShmBytes;
    shm_ = true;
    return true;
}

void Capture::start(PixelEncoding encoding) {
    if (!available_) return;
    encoder_.setEncoding(encoding);
    active_ = true;
    cursorDirty_ = true;
    xcb_xfixes_select_cursor_input(x_.c, x_.root, XCB_XFIXES_CURSOR_NOTIFY_MASK_DISPLAY_CURSOR);
    ensureShm();
}

void Capture::release(Win& w, bool windowGone) {
    if (w.pixmap) xcb_free_pixmap(x_.c, w.pixmap);
    w.pixmap = 0;
    if (w.damage) xcb_damage_destroy(x_.c, w.damage);  // already gone with the window: the error is ignored
    w.damage = 0;
    if (w.redirected && !windowGone) xcb_composite_unredirect_window(x_.c, w.id, XCB_COMPOSITE_REDIRECT_AUTOMATIC);
    w.redirected = false;
}

void Capture::stop() {
    if (!active_) return;
    for (auto& [_, w] : wins_) release(w, false);
    wins_.clear();
    xcb_xfixes_select_cursor_input(x_.c, x_.root, 0);
    xcb_flush(x_.c);
    active_ = false;
}

void Capture::nameWindow(Win& w, const RemoteWindow& model) {
    xcb_connection_t* c = x_.c;
    if (w.pixmap) xcb_free_pixmap(c, w.pixmap);
    w.pixmap = 0;
    const xcb_pixmap_t pix = xcb_generate_id(c);
    if (auto err = own(xcb_request_check(c, xcb_composite_name_window_pixmap_checked(c, w.id, pix)))) return;  // not viewable (yet)
    auto pg = own(xcb_get_geometry_reply(c, xcb_get_geometry(c, pix), nullptr));
    auto wg = own(xcb_get_geometry_reply(c, xcb_get_geometry(c, w.id), nullptr));
    if (!pg || !wg) { xcb_free_pixmap(c, pix); return; }
    if (pg->depth != 24 && pg->depth != 32) {
        std::fprintf(stderr, "rws-seamless-agent: window 0x%x has depth %u; not streamed (desktop crop is used)\n",
                     static_cast<unsigned>(w.id), static_cast<unsigned>(pg->depth));
        w.unsupported = true;
        xcb_free_pixmap(c, pix);
        return;
    }
    const std::uint32_t border = wg->border_width;
    if (pg->width <= 2 * border || pg->height <= 2 * border) { xcb_free_pixmap(c, pix); return; }
    const std::uint32_t width = pg->width - 2 * border, height = pg->height - 2 * border;
    if (width > limits_.maxWindowDimension || height > limits_.maxWindowDimension ||
        static_cast<std::uint64_t>(width) * height > limits_.maxWindowPixels) {
        xcb_free_pixmap(c, pix);
        return;
    }
    w.pixmap = pix;
    w.width = width;
    w.height = height;
    w.border = border;
    w.depth = pg->depth;
    w.modelW = model.rect.w;
    w.modelH = model.rect.h;
    ++w.generation;  // new backing storage: the controller gets a new buffer and a keyframe
    w.full = true;
}

void Capture::sync(const std::map<RemoteWindowId, RemoteWindow>& known) {
    if (!active_) return;
    xcb_connection_t* c = x_.c;
    for (const auto& [id, m] : known) {
        const bool capturable = m.state.mapped && !m.state.minimised && m.type != WindowType::Dock &&
                                m.type != WindowType::Desktop && m.rect.w > 0 && m.rect.h > 0;
        auto it = wins_.find(static_cast<xcb_window_t>(id));
        if (!capturable) {
            if (it != wins_.end() && it->second.pixmap) {  // unmapped / minimised: the stream pauses, last frame stays
                xcb_free_pixmap(c, it->second.pixmap);
                it->second.pixmap = 0;
                it->second.modelW = it->second.modelH = -1;
            }
            continue;
        }
        if (it == wins_.end()) {
            Win w;
            w.id = static_cast<xcb_window_t>(id);
            it = wins_.emplace(w.id, w).first;
        }
        Win& w = it->second;
        if (!w.redirected) {
            xcb_composite_redirect_window(c, w.id, XCB_COMPOSITE_REDIRECT_AUTOMATIC);
            w.damage = xcb_generate_id(c);
            xcb_damage_create(c, w.damage, w.id, XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);
            w.redirected = true;
        }
        w.focusedOrPopup = m.state.focused || m.state.overrideRedirect;
        if (!w.unsupported && (w.pixmap == 0 || m.rect.w != w.modelW || m.rect.h != w.modelH)) nameWindow(w, m);
    }
    for (auto it = wins_.begin(); it != wins_.end();) {
        if (known.contains(it->first)) { ++it; continue; }
        release(it->second, true);
        it = wins_.erase(it);
    }
    xcb_flush(c);
}

bool Capture::handleEvent(const xcb_generic_event_t* ev) {
    if (!available_) return false;
    const std::uint8_t type = ev->response_type & 0x7f;
    if (type == damageEvent_ + XCB_DAMAGE_NOTIFY) {
        const auto* d = reinterpret_cast<const xcb_damage_notify_event_t*>(ev);
        if (auto it = wins_.find(d->drawable); it != wins_.end()) it->second.dirty = true;
        return true;
    }
    if (type == xfixesEvent_ + XCB_XFIXES_CURSOR_NOTIFY) {
        cursorDirty_ = true;
        return true;
    }
    return false;
}

bool Capture::setTier(RemoteWindowId id, StreamTier tier) {
    auto it = wins_.find(static_cast<xcb_window_t>(id));
    if (it == wins_.end()) return false;
    it->second.tier = tier;
    return true;
}

bool Capture::refresh(RemoteWindowId id) {
    auto it = wins_.find(static_cast<xcb_window_t>(id));
    if (it == wins_.end()) return false;
    it->second.full = true;
    return true;
}

bool Capture::due(const Win& w, std::uint64_t now, std::uint64_t* at) const {
    if (!(w.full || w.dirty) || w.pixmap == 0 || w.unsupported) return false;
    const std::uint32_t fps = maxFramesPerSecond(w.tier, w.focusedOrPopup);
    if (fps == 0) return false;
    const std::uint64_t when = w.lastSent == 0 ? now : w.lastSent + 1000 / fps;
    if (at) *at = when;
    return true;
}

int Capture::timeoutMs(std::uint64_t now) const {
    if (!active_) return -1;
    if (cursorDirty_) return 0;
    std::uint64_t best = UINT64_MAX;
    for (const auto& [_, w] : wins_) {
        std::uint64_t at = 0;
        if (due(w, now, &at)) best = std::min(best, at);
    }
    if (best == UINT64_MAX) return -1;
    return best <= now ? 0 : static_cast<int>(std::min<std::uint64_t>(best - now, 1000));
}

const std::uint8_t* Capture::readBand(const Win& w, std::uint32_t x, std::uint32_t y, std::uint32_t bw, std::uint32_t bh) {
    xcb_connection_t* c = x_.c;
    const std::size_t bytes = static_cast<std::size_t>(bw) * bh * 4;
    const auto px = static_cast<std::int16_t>(x + w.border), py = static_cast<std::int16_t>(y + w.border);
    std::uint8_t* data = nullptr;
    if (shm_ && shmAddr_ && bytes <= shmSize_) {
        auto r = own(xcb_shm_get_image_reply(
            c, xcb_shm_get_image(c, w.pixmap, px, py, static_cast<std::uint16_t>(bw), static_cast<std::uint16_t>(bh), ~0u,
                                 XCB_IMAGE_FORMAT_Z_PIXMAP, shmSeg_, 0), nullptr));
        if (!r || r->size < bytes) return nullptr;
        data = shmAddr_;
    } else {
        image_ = own(xcb_get_image_reply(
            c, xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP, w.pixmap, px, py, static_cast<std::uint16_t>(bw),
                             static_cast<std::uint16_t>(bh), ~0u), nullptr));
        if (!image_ || static_cast<std::size_t>(xcb_get_image_data_length(image_.get())) < bytes) return nullptr;
        data = xcb_get_image_data(image_.get());
    }
    if (w.depth == 24)  // the X byte of a depth-24 pixel is undefined: the wire format promises opaque alpha
        for (std::size_t i = 3; i < bytes; i += 4) data[i] = 0xff;
    return data;
}

bool Capture::captureWindow(Win& w, std::string& out) {
    xcb_connection_t* c = x_.c;
    const bool key = w.full;
    std::vector<Rect> rects;
    const Rect bounds{0, 0, static_cast<std::int32_t>(w.width), static_cast<std::int32_t>(w.height)};
    // Clear the damage BEFORE reading pixels: anything drawn while we read is reported again.
    if (key) {
        xcb_damage_subtract(c, w.damage, XCB_NONE, XCB_NONE);
        rects.push_back(bounds);
    } else {
        const xcb_xfixes_region_t region = xcb_generate_id(c);
        xcb_xfixes_create_region(c, region, 0, nullptr);
        xcb_damage_subtract(c, w.damage, XCB_NONE, region);
        auto r = own(xcb_xfixes_fetch_region_reply(c, xcb_xfixes_fetch_region(c, region), nullptr));
        xcb_xfixes_destroy_region(c, region);
        if (r) {
            const xcb_rectangle_t* rs = xcb_xfixes_fetch_region_rectangles(r.get());
            const auto n = static_cast<std::size_t>(xcb_xfixes_fetch_region_rectangles_length(r.get()));
            auto add = [&](const xcb_rectangle_t& q) {
                const Rect clipped = intersect(Rect{q.x, q.y, q.width, q.height}, bounds);
                if (!clipped.empty()) rects.push_back(clipped);
            };
            if (n > kMaxRegionRects) add(r->extents);
            else for (std::size_t i = 0; i < n; ++i) add(rs[i]);
        }
    }
    w.dirty = false;
    w.full = false;
    if (rects.empty()) return false;

    std::string frame;
    const auto flags = static_cast<std::uint16_t>((w.depth == 32 ? kFramePremultipliedAlpha : 0) | (key ? kFrameKeyframe : 0));
    encoder_.begin(w.id, w.generation, w.width, w.height, flags);
    bool ok = true;
    for (const Rect& r : rects) {
        const auto rw = static_cast<std::uint32_t>(r.w), rh = static_cast<std::uint32_t>(r.h);
        const std::uint32_t bandRows = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(kBandPixels / rw));
        for (std::uint32_t off = 0; off < rh && ok; off += bandRows) {
            const std::uint32_t bh = std::min(bandRows, rh - off);
            const std::uint8_t* data = readBand(w, static_cast<std::uint32_t>(r.x), static_cast<std::uint32_t>(r.y) + off, rw, bh);
            if (!data) { ok = false; break; }
            if (encoder_.rectCount() >= 128 || encoder_.payloadBytes() > kMessageTarget) {
                frame += encoder_.finish(false);
                encoder_.begin(w.id, w.generation, w.width, w.height, flags);
            }
            ok = encoder_.addRect(Rect{r.x, r.y + static_cast<std::int32_t>(off), r.w, static_cast<std::int32_t>(bh)},
                                  reinterpret_cast<const std::byte*>(data), static_cast<std::size_t>(rw) * 4).has_value();
        }
        if (!ok) break;
    }
    if (!ok) {
        // The pixmap is gone or changed under us (resize / unmap race). Drop the partial frame, forget the
        // pixmap and let the next model refresh name a fresh one (new generation + keyframe).
        (void)encoder_.finish(false);
        xcb_free_pixmap(c, w.pixmap);
        w.pixmap = 0;
        w.modelW = w.modelH = -1;
        resync_ = true;
        return false;
    }
    frame += encoder_.finish(true);
    out += frame;
    return true;
}

void Capture::sendCursor(std::string& out) {
    cursorDirty_ = false;
    auto r = own(xcb_xfixes_get_cursor_image_reply(x_.c, xcb_xfixes_get_cursor_image(x_.c), nullptr));
    if (!r || r->width == 0 || r->height == 0) return;
    const auto n = static_cast<std::size_t>(xcb_xfixes_get_cursor_image_cursor_image_length(r.get()));
    if (n < static_cast<std::size_t>(r->width) * r->height) return;
    CursorImage img;
    img.serial = r->cursor_serial;
    img.width = r->width;
    img.height = r->height;
    img.hotX = std::min<std::uint32_t>(r->xhot, img.width - 1);
    img.hotY = std::min<std::uint32_t>(r->yhot, img.height - 1);
    img.bgra.resize(static_cast<std::size_t>(img.width) * img.height * 4);
    std::memcpy(img.bgra.data(), xcb_xfixes_get_cursor_image_cursor_image(r.get()), img.bgra.size());  // ARGB32 LE = B,G,R,A
    out += encodeCursor(img, encoder_.encoding(), limits_);  // empty when larger than the cap: not sent
}

void Capture::pump(std::uint64_t now, std::string& out, std::size_t budget) {
    if (!active_) return;
    if (cursorDirty_) sendCursor(out);
    std::vector<Win*> ready;
    for (auto& [_, w] : wins_) {
        std::uint64_t at = 0;
        if (due(w, now, &at) && at <= now) ready.push_back(&w);
    }
    std::sort(ready.begin(), ready.end(), [](const Win* a, const Win* b) { return a->lastSent < b->lastSent; });
    for (Win* w : ready) {
        if (out.size() >= budget) break;
        captureWindow(*w, out);
        w->lastSent = now;
    }
}

}  // namespace rws::agent
