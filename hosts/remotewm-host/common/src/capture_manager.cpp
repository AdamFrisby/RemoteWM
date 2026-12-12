#include "remotewm/host/capture_manager.h"

#include <algorithm>
#include <cstring>
#include <chrono>

using namespace remotewm::seamless;

namespace remotewm::host {

namespace {
constexpr std::size_t kMessageTarget = 2u << 20;  // start a new binary message beyond this payload size
constexpr std::size_t kMaxRects = 96;             // more changed regions than this collapse per tile row
constexpr std::uint64_t kCursorCheckMs = 50;
}  // namespace

CaptureManager::CaptureManager(HostBackend& backend) : backend_(backend) {
    const auto caps = backend_.capabilities();
    available_ = caps.capture;
    cursor_ = caps.cursor;
}

void CaptureManager::addConsumer(ConsumerId id, PixelEncoding encoding) {
    if (!available_) return;
    consumers_.erase(id);
    consumers_.try_emplace(id, encoding);
    for (auto& [_, w] : wins_) {
        View v;  // a consumer that just joined has seen nothing: keyframe
        v.dirty.assign(static_cast<std::size_t>(w.tilesX) * static_cast<std::size_t>(w.tilesY), 0);
        w.views[id] = std::move(v);
    }
}

void CaptureManager::removeConsumer(ConsumerId id) {
    if (consumers_.erase(id) == 0) return;
    for (auto& [_, w] : wins_) w.views.erase(id);
    if (consumers_.empty()) {
        backend_.stopWindowCapture();
        wins_.clear();
    }
}

void CaptureManager::stop() { while (!consumers_.empty()) removeConsumer(consumers_.begin()->first); }

void CaptureManager::sync(const std::map<RemoteWindowId, RemoteWindow>& known) {
    if (!active()) return;
    for (const auto& [id, m] : known) {
        const bool streamable = m.state.mapped && !m.state.minimised && m.type != WindowType::Dock &&
                                m.type != WindowType::Desktop && m.rect.w > 0 && m.rect.h > 0;
        auto it = wins_.find(id);
        if (it == wins_.end()) {
            Win w;
            it = wins_.emplace(id, std::move(w)).first;
        }
        Win& w = it->second;
        if (streamable && !w.streamable) {
            // (Re)appears: whatever the controllers kept is stale; new buffer, keyframe for everybody.
            w.pixels.clear();
            w.width = w.height = 0;
        }
        w.streamable = streamable;
        w.model = m;
        w.focusedOrPopup = m.state.focused || m.state.overrideRedirect;
        for (auto& [cid, consumer] : consumers_) {
            if (w.views.contains(cid)) continue;
            View v;
            if (auto t = consumer.tiers.find(id); t != consumer.tiers.end()) v.tier = t->second;
            w.views.emplace(cid, std::move(v));
        }
    }
    std::erase_if(wins_, [&](const auto& e) { return !known.contains(e.first); });
    for (auto& [_, c] : consumers_) std::erase_if(c.tiers, [&](const auto& t) { return !known.contains(t.first); });
}

bool CaptureManager::setTier(ConsumerId id, RemoteWindowId window, StreamTier tier) {
    auto c = consumers_.find(id);
    if (c == consumers_.end()) return false;
    c->second.tiers[window] = tier;
    auto it = wins_.find(window);
    if (it == wins_.end()) return true;  // applied when it gets a stream
    auto v = it->second.views.find(id);
    if (v == it->second.views.end()) return true;
    const bool focused = it->second.focusedOrPopup;
    if (maxFramesPerSecond(v->second.tier, focused) == 0 && maxFramesPerSecond(tier, focused) != 0) {
        v->second.full = true;     // raised from Paused: resend everything
        v->second.lastPoll = 0;
    }
    if (v->second.tier != tier)
        v->second.quietPolls = 0;
    v->second.tier = tier;
    return true;
}

bool CaptureManager::refresh(ConsumerId id, RemoteWindowId window) {
    auto it = wins_.find(window);
    if (it == wins_.end() || !it->second.streamable) return false;
    auto v = it->second.views.find(id);
    if (v == it->second.views.end()) return false;
    v->second.full = true;
    v->second.lastPoll = 0;
    return true;
}

std::uint32_t CaptureManager::intervalMs(const Win& w, const View& v) const {
    const std::uint32_t fps = maxFramesPerSecond(v.tier, w.focusedOrPopup);
    if (fps == 0) return 0;
    const auto base = std::max<std::uint32_t>(1, 1000 / fps);
    // Back off only idle background windows. A focus change or refresh immediately restores normal pacing.
    if (v.full || w.focusedOrPopup || v.tier == StreamTier::Interactive || v.quietPolls < 8)
        return base;
    return std::max(base, v.quietPolls >= 16 ? 250u : 125u);
}

bool CaptureManager::due(const Win& w, const View& v, std::uint64_t now, std::uint64_t* at) const {
    if (!w.streamable) return false;
    const std::uint32_t interval = intervalMs(w, v);
    if (interval == 0) return false;
    const std::uint64_t when = v.lastPoll == 0 ? now : v.lastPoll + interval;
    if (at) *at = when;
    return true;
}

int CaptureManager::timeoutMs(ConsumerId id, std::uint64_t now) const {
    auto c = consumers_.find(id);
    if (c == consumers_.end()) return -1;
    std::uint64_t best = UINT64_MAX;
    if (cursor_) best = c->second.cursorCheckedAt + kCursorCheckMs;
    for (const auto& [_, w] : wins_) {
        auto v = w.views.find(id);
        std::uint64_t at = 0;
        if (v != w.views.end() && due(w, v->second, now, &at)) best = std::min(best, at);
    }
    if (best == UINT64_MAX) return -1;
    return best <= now ? 0 : static_cast<int>(std::min<std::uint64_t>(best - now, 1000));
}

bool CaptureManager::poll(Win& w, std::uint64_t now, std::uint64_t maxAgeMs) {
    if (!w.pixels.empty() && now < w.capturedAt + maxAgeMs) return true;  // fresh enough: shared between consumers
    auto cap = backend_.captureWindow(w.model);
    ++captures_;
    if (!cap || cap->width <= 0 || cap->height <= 0 || static_cast<std::uint32_t>(cap->width) > FrameLimits{}.maxWindowDimension ||
        static_cast<std::uint32_t>(cap->height) > FrameLimits{}.maxWindowDimension ||
        cap->bgra.size() != static_cast<std::size_t>(cap->width) * static_cast<std::size_t>(cap->height) * 4)
        return false;
    if (!cap->premultipliedAlpha)
        for (std::size_t i = 3; i < cap->bgra.size(); i += 4) cap->bgra[i] = 0xff;
    w.capturedAt = now;
    const bool sizeChanged = cap->width != w.width || cap->height != w.height || w.pixels.empty() ||
                             cap->premultipliedAlpha != w.premultiplied;
    if (sizeChanged) {
        // New backing storage: new generation, everybody gets a keyframe.
        ++w.generation;
        w.width = cap->width;
        w.height = cap->height;
        w.premultiplied = cap->premultipliedAlpha;
        w.tilesX = (w.width + kTile - 1) / kTile;
        w.tilesY = (w.height + kTile - 1) / kTile;
        w.pixels = std::move(cap->bgra);
        for (auto& [_, v] : w.views) {
            v.full = true;
            v.dirty.assign(static_cast<std::size_t>(w.tilesX) * static_cast<std::size_t>(w.tilesY), 0);
        }
        return true;
    }
    const std::size_t stride = static_cast<std::size_t>(w.width) * 4;
    auto mark = [&](std::int32_t tx, std::int32_t ty) {
        const std::size_t i = static_cast<std::size_t>(ty) * static_cast<std::size_t>(w.tilesX) + static_cast<std::size_t>(tx);
        for (auto& [_, v] : w.views)
            if (i < v.dirty.size()) v.dirty[i] = 1;
    };
    if (cap->damage) {
        for (const Rect& r0 : *cap->damage) {
            const Rect r = intersect(r0, Rect{0, 0, w.width, w.height});
            if (r.empty()) continue;
            for (std::int32_t ty = r.y / kTile; ty <= (r.y + r.h - 1) / kTile; ++ty)
                for (std::int32_t tx = r.x / kTile; tx <= (r.x + r.w - 1) / kTile; ++tx) mark(tx, ty);
        }
    } else {
        for (std::int32_t ty = 0; ty < w.tilesY; ++ty) {
            const std::int32_t y0 = ty * kTile, y1 = std::min(w.height, y0 + kTile);
            for (std::int32_t tx = 0; tx < w.tilesX; ++tx) {
                const std::int32_t x0 = tx * kTile, x1 = std::min(w.width, x0 + kTile);
                const std::size_t off = static_cast<std::size_t>(x0) * 4, len = static_cast<std::size_t>(x1 - x0) * 4;
                for (std::int32_t y = y0; y < y1; ++y) {
                    const std::size_t row = static_cast<std::size_t>(y) * stride + off;
                    if (std::memcmp(w.pixels.data() + row, cap->bgra.data() + row, len) != 0) {
                        mark(tx, ty);
                        break;
                    }
                }
            }
        }
    }
    w.pixels = std::move(cap->bgra);
    return true;
}

void CaptureManager::send(Win& w, View& v, Consumer& consumer, std::string& out) {
    FrameEncoder& enc = consumer.encoder;
    const bool key = v.full;
    std::vector<Rect> rects;
    if (key) {
        rects.push_back(Rect{0, 0, w.width, w.height});
    } else {
        // Changed tiles -> rects: horizontal runs per tile row, merged downwards while the run is identical.
        struct Run { std::int32_t x0, x1, y0, y1; };
        std::vector<Run> open, done;
        for (std::int32_t ty = 0; ty < w.tilesY; ++ty) {
            std::vector<Run> row;
            for (std::int32_t tx = 0; tx < w.tilesX;) {
                if (!v.dirty[static_cast<std::size_t>(ty) * static_cast<std::size_t>(w.tilesX) + static_cast<std::size_t>(tx)]) { ++tx; continue; }
                std::int32_t end = tx;
                while (end < w.tilesX && v.dirty[static_cast<std::size_t>(ty) * static_cast<std::size_t>(w.tilesX) + static_cast<std::size_t>(end)]) ++end;
                row.push_back({tx, end, ty, ty + 1});
                tx = end;
            }
            std::vector<Run> next;
            for (Run r : row) {
                auto m = std::find_if(open.begin(), open.end(), [&](const Run& o) { return o.x0 == r.x0 && o.x1 == r.x1 && o.y1 == ty; });
                if (m != open.end()) { r.y0 = m->y0; open.erase(m); }
                next.push_back(r);
            }
            done.insert(done.end(), open.begin(), open.end());
            open = std::move(next);
        }
        done.insert(done.end(), open.begin(), open.end());
        if (done.size() > kMaxRects) {  // pathological pattern: one bounding rect
            Run b = done.front();
            for (const Run& r : done) { b.x0 = std::min(b.x0, r.x0); b.x1 = std::max(b.x1, r.x1); b.y0 = std::min(b.y0, r.y0); b.y1 = std::max(b.y1, r.y1); }
            done = {b};
        }
        for (const Run& r : done) {
            const Rect px{r.x0 * kTile, r.y0 * kTile, std::min(w.width, r.x1 * kTile) - r.x0 * kTile,
                          std::min(w.height, r.y1 * kTile) - r.y0 * kTile};
            if (!px.empty()) rects.push_back(px);
        }
    }
    v.full = false;
    std::fill(v.dirty.begin(), v.dirty.end(), 0);
    if (rects.empty()) return;
    const auto flags = static_cast<std::uint16_t>((w.premultiplied ? kFramePremultipliedAlpha : 0) | (key ? kFrameKeyframe : 0));
    const std::size_t stride = static_cast<std::size_t>(w.width) * 4;
    // Bands of at most ~1 MiB of pixels per rect so a keyframe of a large window is split over messages.
    const std::int32_t bandRowsMax = std::max<std::int32_t>(1, static_cast<std::int32_t>((256u * 1024u) / static_cast<std::uint32_t>(std::max(1, w.width))));
    enc.begin(w.model.id, w.generation, static_cast<std::uint32_t>(w.width), static_cast<std::uint32_t>(w.height), flags);
    for (const Rect& r : rects) {
        for (std::int32_t off = 0; off < r.h; off += bandRowsMax) {
            const std::int32_t bh = std::min(bandRowsMax, r.h - off);
            if (enc.rectCount() >= 128 || enc.payloadBytes() > kMessageTarget) {
                out += enc.finish(false);
                enc.begin(w.model.id, w.generation, static_cast<std::uint32_t>(w.width), static_cast<std::uint32_t>(w.height), flags);
            }
            const Rect band{r.x, r.y + off, r.w, bh};
            const std::byte* src = reinterpret_cast<const std::byte*>(w.pixels.data()) + static_cast<std::size_t>(band.y) * stride +
                                   static_cast<std::size_t>(band.x) * 4;
            if (!enc.addRect(band, src, stride)) {  // cannot happen with in-bounds rects; drop the frame, resend later
                (void)enc.finish(false);
                v.full = true;
                return;
            }
        }
    }
    out += enc.finish(true);
    ++framesSent_;
}

void CaptureManager::pump(ConsumerId id, std::uint64_t now, std::string& out, std::size_t budget) {
    auto c = consumers_.find(id);
    if (c == consumers_.end()) return;
    Consumer& consumer = c->second;
    if (cursor_ && now >= consumer.cursorCheckedAt + kCursorCheckMs) {
        consumer.cursorCheckedAt = now;
        if (auto cur = backend_.cursorImage(consumer.cursorSerial)) {
            consumer.cursorSerial = cur->serial;
            out += encodeCursor(*cur, consumer.encoder.encoding());  // empty when over the caps: not sent
        }
    }
    std::vector<std::pair<Win*, View*>> ready;
    for (auto& [_, w] : wins_) {
        auto v = w.views.find(id);
        std::uint64_t at = 0;
        if (v != w.views.end() && due(w, v->second, now, &at) && at <= now) ready.emplace_back(&w, &v->second);
    }
    // Longest-waiting first, so a byte budget never starves the same windows.
    std::sort(ready.begin(), ready.end(), [](const auto& a, const auto& b) { return a.second->lastPoll < b.second->lastPoll; });
    // Return to the engine to drain pending input between expensive captures. Unserved
    // windows keep their old deadline and remain first in line on the next iteration.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
    bool attempted = false;
    for (auto& [w, v] : ready) {
        if (attempted && std::chrono::steady_clock::now() >= deadline) break;
        attempted = true;
        if (out.size() >= budget) break;
        v->lastPoll = now;
        // Another consumer's capture from the last few ms is as good as a new one.
        if (!poll(*w, now, std::max<std::uint32_t>(5, intervalMs(*w, *v) / 2))) continue;
        if (v->dirty.size() != static_cast<std::size_t>(w->tilesX) * static_cast<std::size_t>(w->tilesY)) {
            v->dirty.assign(static_cast<std::size_t>(w->tilesX) * static_cast<std::size_t>(w->tilesY), 0);
            v->full = true;
        }
        const bool anything = v->full || std::find(v->dirty.begin(), v->dirty.end(), 1) != v->dirty.end();
        v->quietPolls = anything ? 0u : std::min(v->quietPolls + 1, 16u);
        if (anything) send(*w, *v, consumer, out);
    }
}

}  // namespace remotewm::host
