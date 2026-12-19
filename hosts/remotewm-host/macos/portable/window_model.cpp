#include "window_model.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

using remotewm::seamless::Rect;
using remotewm::seamless::Size;
using remotewm::seamless::WindowType;

namespace remotewm::host::mac {

namespace {

std::int32_t roundI(double v) {
    if (!std::isfinite(v)) return 0;
    v = std::clamp(v, -1e9, 1e9);
    return static_cast<std::int32_t>(std::lround(v));
}

bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

bool sameFrame(const RectD& a, const RectD& b) {
    return near(a.x, b.x, 1.0) && near(a.y, b.y, 1.0) && near(a.w, b.w, 1.0) && near(a.h, b.h, 1.0);
}

Rect boundingBox(const std::vector<Rect>& rs) {
    std::int32_t x0 = std::numeric_limits<std::int32_t>::max(), y0 = x0, x1 = std::numeric_limits<std::int32_t>::min(), y1 = x1;
    for (const Rect& r : rs) {
        x0 = std::min(x0, r.x);
        y0 = std::min(y0, r.y);
        x1 = std::max(x1, r.x + r.w);
        y1 = std::max(y1, r.y + r.h);
    }
    return rs.empty() ? Rect{} : Rect{x0, y0, x1 - x0, y1 - y0};
}

}  // namespace

// ---- DesktopMapper ----------------------------------------------------------------------------------------------

DesktopMapper::DesktopMapper(const std::vector<RectD>& displays, double scale) {
    scale_ = std::isfinite(scale) ? std::clamp(std::round(scale * 4.0) / 4.0, 1.0, 4.0) : 1.0;
    if (displays.empty()) return;
    double x0 = displays.front().x, y0 = displays.front().y, x1 = x0 + displays.front().w, y1 = y0 + displays.front().h;
    for (const RectD& d : displays) {
        x0 = std::min(x0, d.x);
        y0 = std::min(y0, d.y);
        x1 = std::max(x1, d.x + d.w);
        y1 = std::max(y1, d.y + d.h);
    }
    originX_ = x0;
    originY_ = y0;
    size_ = Size{roundI((x1 - x0) * scale_), roundI((y1 - y0) * scale_)};
}

Rect DesktopMapper::toDesktop(const RectD& g) const noexcept {
    const std::int32_t x0 = roundI((g.x - originX_) * scale_), y0 = roundI((g.y - originY_) * scale_);
    const std::int32_t x1 = roundI((g.x + g.w - originX_) * scale_), y1 = roundI((g.y + g.h - originY_) * scale_);
    return Rect{x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
}

PointD DesktopMapper::toGlobal(seamless::Point p) const noexcept { return toGlobal(p.x, p.y); }

PointD DesktopMapper::toGlobal(double px, double py) const noexcept {
    return PointD{originX_ + px / scale_, originY_ + py / scale_};
}

// ---- classification ---------------------------------------------------------------------------------------------

bool systemOwner(const std::string& owner) {
    static const char* kSystem[] = {"Window Server", "Dock", "WindowManager", "Control Center", "Notification Center",
                                    "NotificationCenter", "SystemUIServer", "Spotlight", "TextInputMenuAgent", "loginwindow",
                                    "ScreenSaverEngine", "universalAccessAuthWarn", "CursorUIViewService", "AXVisualSupportAgent"};
    for (const char* s : kSystem)
        if (owner == s) return true;
    return false;
}

Classification classify(const CgWindow& w, std::int32_t ownPid, bool ownerHasManaged, std::optional<bool> axMatched) {
    Classification c;
    if (w.pid == ownPid || w.pid <= 0 || systemOwner(w.owner) || w.alpha <= 0.0) return c;
    if (w.bounds.w <= 1 || w.bounds.h <= 1) return c;
    const bool unmatched = axMatched.has_value() && !*axMatched;
    if (w.layer == kLevelNormal) {
        c.cls = WindowClass::Managed;
        return c;
    }
    if ((w.layer == kLevelFloating || w.layer == kLevelModalPanel) && !unmatched) {
        c.cls = WindowClass::Managed;
        c.type = w.layer == kLevelFloating ? WindowType::Utility : WindowType::Dialog;
        return c;
    }
    if (!ownerHasManaged) return c;
    if (w.layer == kLevelPopUpMenu) {
        c.cls = WindowClass::Popup;
        c.type = WindowType::PopupMenu;
        return c;
    }
    // Tooltips, drag images, completion lists and other unmatched windows of an app we list.
    if (w.layer > kLevelNormal && w.layer < kLevelScreenSaver && w.layer != kLevelDock && w.layer != kLevelMainMenu &&
        w.layer != kLevelStatus) {
        c.cls = WindowClass::Popup;
        c.type = WindowType::Unknown;
    }
    return c;
}

std::vector<std::optional<std::size_t>> matchAxToCg(const std::vector<AxWindowInfo>& ax, const std::vector<CgWindow>& cg) {
    std::vector<std::optional<std::size_t>> out(ax.size());
    std::vector<bool> used(cg.size(), false);
    auto pass = [&](auto&& match) {
        for (std::size_t i = 0; i < ax.size(); ++i) {
            if (out[i]) continue;
            for (std::size_t j = 0; j < cg.size(); ++j)
                if (!used[j] && match(ax[i], cg[j])) {
                    out[i] = j;
                    used[j] = true;
                    break;
                }
        }
    };
    pass([](const AxWindowInfo& a, const CgWindow& c) { return sameFrame(a.frame, c.bounds) && !a.title.empty() && a.title == c.name; });
    pass([](const AxWindowInfo& a, const CgWindow& c) { return sameFrame(a.frame, c.bounds); });
    pass([](const AxWindowInfo& a, const CgWindow& c) { return !a.title.empty() && a.title == c.name; });
    return out;
}

std::vector<std::size_t> auxiliaryWindows(const std::vector<CgWindow>& cg, const std::vector<AxWindowInfo>& ax,
                                          const std::vector<std::optional<std::size_t>>& matches, bool complete) {
    // macOS can expose a separate 66 x 20 point surface alongside each standard window.
    // A title-only match is insufficient evidence of a visible parent. Check every AX
    // frame for the small window too, since one-to-one matching can consume duplicates.
    if (!complete || ax.size() != matches.size()) return {};
    std::vector<std::size_t> result;
    for (std::size_t i = 0; i < cg.size(); ++i) {
        const auto& w = cg[i];
        if (w.layer != kLevelNormal || !w.onscreen || w.bounds.w != 66 || w.bounds.h != 20) continue;
        bool hasStandard = false;
        for (std::size_t j = 0; j < ax.size(); ++j) {
            if (matches[j] == i || sameFrame(ax[j].frame, w.bounds)) {
                hasStandard = false;
                break;
            }
            if (!ax[j].standard || ax[j].minimised || !matches[j]) continue;
            const auto& peer = cg[*matches[j]];
            if (peer.pid == w.pid && peer.layer == kLevelNormal && peer.onscreen && peer.alpha > 0 &&
                peer.bounds.w > w.bounds.w && peer.bounds.h > w.bounds.h && sameFrame(ax[j].frame, peer.bounds))
                hasStandard = true;
        }
        if (hasStandard) result.push_back(i);
    }
    return result;
}

bool clickTargetsWindow(const std::vector<CgWindow>& frontToBack, PointD p, std::uint64_t id,
                        std::int32_t pid, RectD expected, AxHit hit,
                        const std::function<bool(const CgWindow&)>& isShellOverlay) {
    if (hit == AxHit::Unverified || !id || pid <= 0) return false;
    for (const auto& w : frontToBack) {
        if (!w.onscreen || w.alpha <= 0) continue;
        const auto& b = w.bounds;
        if (!(p.x >= b.x && p.y >= b.y && p.x < b.x + b.w && p.y < b.y + b.h)) continue;
        if (w.number == id) return w.pid == pid && b == expected;
        // Inspect the entire stack down to the target, including siblings and dialogs.
        if (w.pid == pid || hit != AxHit::Exact || !isShellOverlay(w)) return false;
    }
    return false;
}

bool fillsWorkArea(const Rect& r, const Rect& wa, std::int32_t tol) {
    if (r.empty() || wa.empty()) return false;
    return std::abs(r.x - wa.x) <= tol && std::abs(r.y - wa.y) <= tol && std::abs(r.w - wa.w) <= tol && std::abs(r.h - wa.h) <= tol;
}

// ---- ScreenCaptureKit frames ------------------------------------------------------------------------------------

double frameInfoMultiplier(const RectD& c, double sf, std::int32_t sw, std::int32_t sh) {
    if (!std::isfinite(sf) || sf <= 1.0 || sw <= 0 || sh <= 0 || c.empty()) return 1.0;
    auto miss = [&](double k) {  // how far the content is from spanning the surface in its best axis (relative)
        const double dw = std::fabs(c.w * k - sw) / sw, dh = std::fabs(c.h * k - sh) / sh;
        const bool overflows = (c.x + c.w) * k > sw + 1.0 || (c.y + c.h) * k > sh + 1.0;
        return overflows ? 1e9 : std::min(dw, dh);
    };
    return miss(sf) < miss(1.0) ? sf : 1.0;
}

RectD scaled(const RectD& r, double k) { return RectD{r.x * k, r.y * k, r.w * k, r.h * k}; }

Rect contentPixels(const RectD& c, std::int32_t sw, std::int32_t sh) {
    if (sw <= 0 || sh <= 0 || !std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(c.w) || !std::isfinite(c.h)) return {};
    const std::int32_t x0 = std::clamp(roundI(c.x), 0, sw), y0 = std::clamp(roundI(c.y), 0, sh);
    const std::int32_t x1 = std::clamp(roundI(c.x + c.w), 0, sw), y1 = std::clamp(roundI(c.y + c.h), 0, sh);
    if (x1 <= x0 || y1 <= y0) return {};
    return Rect{x0, y0, x1 - x0, y1 - y0};
}

std::vector<Rect> mapDirtyRects(const std::vector<RectD>& dirty, const Rect& content, std::size_t maxRects) {
    std::vector<Rect> out;
    if (content.empty()) return out;
    for (const RectD& d : dirty) {
        if (!std::isfinite(d.x) || !std::isfinite(d.y) || !std::isfinite(d.w) || !std::isfinite(d.h) || d.w <= 0 || d.h <= 0) continue;
        const double fx0 = std::floor(d.x) - content.x, fy0 = std::floor(d.y) - content.y;
        const double fx1 = std::ceil(d.x + d.w) - content.x, fy1 = std::ceil(d.y + d.h) - content.y;
        const std::int32_t x0 = static_cast<std::int32_t>(std::clamp(fx0, 0.0, static_cast<double>(content.w)));
        const std::int32_t y0 = static_cast<std::int32_t>(std::clamp(fy0, 0.0, static_cast<double>(content.h)));
        const std::int32_t x1 = static_cast<std::int32_t>(std::clamp(fx1, 0.0, static_cast<double>(content.w)));
        const std::int32_t y1 = static_cast<std::int32_t>(std::clamp(fy1, 0.0, static_cast<double>(content.h)));
        if (x1 > x0 && y1 > y0) out.push_back(Rect{x0, y0, x1 - x0, y1 - y0});
    }
    if (out.size() > maxRects) out = {boundingBox(out)};
    return out;
}

void accumulateDamage(std::vector<Rect>& into, const std::vector<Rect>& more, std::size_t maxRects) {
    into.insert(into.end(), more.begin(), more.end());
    if (into.size() > maxRects) into = {boundingBox(into)};
}

bool copyBgra(const std::uint8_t* base, std::size_t bytesPerRow, std::int32_t sw, std::int32_t sh, const Rect& crop,
              std::vector<std::uint8_t>& out) {
    if (!base || crop.empty() || crop.x < 0 || crop.y < 0 || crop.x + crop.w > sw || crop.y + crop.h > sh) return false;
    if (bytesPerRow < static_cast<std::size_t>(sw) * 4) return false;
    const std::size_t row = static_cast<std::size_t>(crop.w) * 4;
    out.resize(row * static_cast<std::size_t>(crop.h));
    for (std::int32_t y = 0; y < crop.h; ++y)
        std::memcpy(out.data() + static_cast<std::size_t>(y) * row,
                    base + static_cast<std::size_t>(crop.y + y) * bytesPerRow + static_cast<std::size_t>(crop.x) * 4, row);
    return true;
}

std::uint32_t fnv1a(std::string_view data, std::uint32_t seed) {
    std::uint32_t h = seed;
    for (const char c : data) {
        h ^= static_cast<std::uint8_t>(c);
        h *= 16777619u;
    }
    return h ? h : 1;
}

}  // namespace remotewm::host::mac
