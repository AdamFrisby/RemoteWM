#include "remotewm/rdp/rail.h"

#include <algorithm>
#include <cctype>
#include <limits>

namespace remotewm::rdp {

namespace {
constexpr std::uint32_t kNoZ = std::numeric_limits<std::uint32_t>::max();

bool coordOk(std::int64_t v) {
    return v >= -kRailCoordLimit && v <= kRailCoordLimit;
}
bool sizeOk(std::int64_t v) {
    return v >= 0 && v <= kRailCoordLimit;
}

Rect bounds(const std::vector<Rect>& rects, std::int32_t ox, std::int32_t oy) {
    std::int64_t l = std::numeric_limits<std::int64_t>::max(), t = l, r = std::numeric_limits<std::int64_t>::min(),
                 b = r;
    for (const Rect& x : rects) {
        if (x.w <= 0 || x.h <= 0)
            continue;
        l = std::min<std::int64_t>(l, std::int64_t{ox} + x.x);
        t = std::min<std::int64_t>(t, std::int64_t{oy} + x.y);
        r = std::max<std::int64_t>(r, std::int64_t{ox} + x.x + x.w);
        b = std::max<std::int64_t>(b, std::int64_t{oy} + x.y + x.h);
    }
    if (r <= l || b <= t)
        return {};
    return {static_cast<std::int32_t>(l), static_cast<std::int32_t>(t), static_cast<std::int32_t>(r - l),
            static_cast<std::int32_t>(b - t)};
}

Rect intersect(const Rect& a, const Rect& b) {
    const std::int64_t l = std::max(a.x, b.x), t = std::max(a.y, b.y);
    const std::int64_t r = std::min<std::int64_t>(std::int64_t{a.x} + a.w, std::int64_t{b.x} + b.w);
    const std::int64_t bo = std::min<std::int64_t>(std::int64_t{a.y} + a.h, std::int64_t{b.y} + b.h);
    if (r <= l || bo <= t)
        return {};
    return {static_cast<std::int32_t>(l), static_cast<std::int32_t>(t), static_cast<std::int32_t>(r - l),
            static_cast<std::int32_t>(bo - t)};
}

// UTF-8 truncation that never splits a sequence; control characters become spaces.
std::string cleanTitle(std::string_view in) {
    std::string out;
    out.reserve(std::min(in.size(), kMaxRailTitleBytes));
    for (std::size_t i = 0; i < in.size();) {
        const auto c = static_cast<unsigned char>(in[i]);
        std::size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (n == 0 || i + n > in.size()) {  // invalid lead byte / truncated sequence
            ++i;
            continue;
        }
        bool ok = true;
        for (std::size_t k = 1; k < n; ++k)
            if ((static_cast<unsigned char>(in[i + k]) & 0xC0) != 0x80)
                ok = false;
        if (!ok) {
            ++i;
            continue;
        }
        if (out.size() + n > kMaxRailTitleBytes)
            break;
        if (n == 1 && (c < 0x20 || c == 0x7F))
            out.push_back(' ');
        else
            out.append(in.substr(i, n));
        i += n;
    }
    return out;
}

bool hasControl(std::string_view s) {
    for (unsigned char c : s)
        if (c < 0x20 || c == 0x7F)
            return true;
    return false;
}

// Number of UTF-16 code units the UTF-8 string becomes (the wire limit is in characters).
std::size_t utf16Units(std::string_view s) {
    std::size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) == 0x80)
            continue;
        n += (c >> 3) == 0x1E ? 2 : 1;
    }
    return n;
}
}  // namespace

std::optional<RailMode> parseRailMode(std::string_view o) {
    if (o.empty() || o == "off" || o == "false" || o == "no")
        return RailMode::Off;
    if (o == "rail" || o == "remoteapp" || o == "on")
        return RailMode::Rail;
    if (o == "auto")
        return RailMode::Auto;
    return std::nullopt;
}

const char* toString(RailMode m) noexcept {
    switch (m) {
        case RailMode::Off:
            return "off";
        case RailMode::Rail:
            return "rail";
        case RailMode::Auto:
            return "auto";
    }
    return "off";
}

const char* toString(RailState s) noexcept {
    switch (s) {
        case RailState::Off:
            return "off";
        case RailState::Negotiating:
            return "negotiating";
        case RailState::Active:
            return "active";
        case RailState::Refused:
            return "refused";
    }
    return "off";
}

const char* toString(RailRole r) noexcept {
    switch (r) {
        case RailRole::TopLevel:
            return "top_level";
        case RailRole::Dialog:
            return "dialog";
        case RailRole::Popup:
            return "popup";
        case RailRole::Hidden:
            return "hidden";
    }
    return "hidden";
}

// ---------------- tracker ----------------

void RailWindowTracker::recompute(RailWindow& w) {
    Rect vis;
    if (!w.visibilityRects.empty())
        vis = bounds(w.visibilityRects, w.visibleOffsetX, w.visibleOffsetY);
    else if (!w.windowRects.empty())
        vis = bounds(w.windowRects, w.window.x, w.window.y);
    w.visible = vis.w > 0 && vis.h > 0 ? intersect(vis, w.window) : w.window;
    if (w.visible.w <= 0 || w.visible.h <= 0)
        w.visible = w.window;
}

RailRole RailWindowTracker::roleOf(const RailWindow& w, const RailWindow* owner) {
    using namespace rail;
    if (w.style & WS_CHILD_)
        return RailRole::Hidden;
    if (w.showState == kShowHide)
        return RailRole::Hidden;
    if (w.window.w <= 0 || w.window.h <= 0 || w.visible.w <= 0 || w.visible.h <= 0)
        return RailRole::Hidden;
    const bool caption = (w.style & WS_CAPTION_) == WS_CAPTION_;
    const bool appWindow = (w.exStyle & WS_EX_APPWINDOW_) != 0;
    // Menus, tooltips and drop-downs are tool windows (often unowned); an owned captionless popup is one too. An
    // unowned captionless WS_POPUP without the tool-window style is an application frame (UWP apps such as
    // Calculator draw their own title bar): top-level.
    if (!caption && !appWindow && ((w.exStyle & WS_EX_TOOLWINDOW_) || ((w.style & WS_POPUP_) && owner)))
        return RailRole::Popup;
    if (owner && caption && !appWindow)
        return RailRole::Dialog;
    return RailRole::TopLevel;
}

RailWindowView RailWindowTracker::makeView(const RailWindow& w) const {
    using namespace rail;
    const RailWindow* owner = nullptr;
    if (w.owner != 0 && w.owner != w.id)
        if (auto it = windows_.find(w.owner); it != windows_.end())
            owner = &it->second;
    RailWindowView v;
    v.id = w.id;
    v.role = roleOf(w, owner);
    if (v.role == RailRole::Hidden)
        return v;
    v.title = w.title;
    v.rect = w.visible;
    if (v.role == RailRole::Popup)
        v.parent = owner ? owner->id : 0;
    if (v.role == RailRole::Dialog) {
        v.transientFor = owner->id;
        v.modal = (owner->style & WS_DISABLED_) != 0;
    }
    v.focused = active_ == w.id;
    v.minimized = w.showState == kShowMinimized || (w.style & WS_MINIMIZE_) != 0;
    v.maximized = !v.minimized && (w.showState == kShowMaximized || (w.style & WS_MAXIMIZE_) != 0);
    v.resizable = (w.style & WS_THICKFRAME_) != 0;
    v.topmost = (w.exStyle & WS_EX_TOPMOST_) != 0;
    v.z = kNoZ;
    for (std::size_t i = 0; i < zorder_.size(); ++i)
        if (zorder_[i] == w.id) {
            v.z = static_cast<std::uint32_t>(i);
            break;
        }
    if (v.z == kNoZ)
        v.z = static_cast<std::uint32_t>(std::min<std::size_t>(zorder_.size(), 65535));
    // Track sizes are window sizes; report what the visible part may be.
    const std::int32_t bw = std::max(0, w.window.w - w.visible.w), bh = std::max(0, w.window.h - w.visible.h);
    if (w.minTrackW > 0)
        v.minW = std::max(1, w.minTrackW - bw);
    if (w.minTrackH > 0)
        v.minH = std::max(1, w.minTrackH - bh);
    if (w.maxTrackW > 0)
        v.maxW = std::max(1, w.maxTrackW - bw);
    if (w.maxTrackH > 0)
        v.maxH = std::max(1, w.maxTrackH - bh);
    v.iconSerial = w.iconSerial;
    v.appId = w.appId;
    return v;
}

std::map<std::uint32_t, std::optional<RailWindowView>> RailWindowTracker::snapshot() const {
    std::map<std::uint32_t, std::optional<RailWindowView>> out;
    for (const auto& [id, w] : windows_) {
        RailWindowView v = makeView(w);
        if (v.role == RailRole::Hidden)
            out.emplace(id, std::nullopt);
        else
            out.emplace(id, std::move(v));
    }
    return out;
}

std::vector<RailChange> RailWindowTracker::diff(
    const std::map<std::uint32_t, std::optional<RailWindowView>>& before) const {
    std::vector<RailChange> out;
    const auto after = snapshot();
    for (const auto& [id, was] : before) {
        const auto it = after.find(id);
        const bool nowShown = it != after.end() && it->second.has_value();
        if (was && !nowShown) {
            RailChange c;
            c.kind = RailChangeKind::Removed;
            c.view.id = id;
            out.push_back(std::move(c));
        }
    }
    for (const auto& [id, now] : after) {
        if (!now)
            continue;
        const auto it = before.find(id);
        const bool wasShown = it != before.end() && it->second.has_value();
        if (!wasShown)
            out.push_back({RailChangeKind::Added, *now});
        else if (!(*it->second == *now))
            out.push_back({RailChangeKind::Changed, *now});
    }
    // Added in z-order bottom-up is not needed: core keeps z per window. Owners before owned windows is: a dialog
    // or popup names its owner, which a consumer may want to know first.
    std::stable_sort(out.begin(), out.end(), [](const RailChange& a, const RailChange& b) {
        const bool aOwned = a.view.parent != 0 || a.view.transientFor != 0;
        const bool bOwned = b.view.parent != 0 || b.view.transientFor != 0;
        return a.kind == RailChangeKind::Removed && b.kind != RailChangeKind::Removed   ? true
               : a.kind != RailChangeKind::Removed && b.kind == RailChangeKind::Removed ? false
                                                                                        : (!aOwned && bOwned);
    });
    return out;
}

std::vector<RailChange> RailWindowTracker::apply(const RailWindowOrder& o) {
    using namespace rail;
    auto it = windows_.find(o.windowId);
    if (it == windows_.end()) {
        if (windows_.size() >= kMaxRailWindows) {
            ++dropped_;
            return {};
        }
    }
    // Validate everything before touching state: a malformed order changes nothing.
    if ((o.fieldFlags & kFieldWndOffset) && (!coordOk(o.windowOffsetX) || !coordOk(o.windowOffsetY))) {
        ++dropped_;
        return {};
    }
    if ((o.fieldFlags & kFieldWndSize) && (!sizeOk(o.windowWidth) || !sizeOk(o.windowHeight))) {
        ++dropped_;
        return {};
    }
    if ((o.fieldFlags & kFieldVisOffset) && (!coordOk(o.visibleOffsetX) || !coordOk(o.visibleOffsetY))) {
        ++dropped_;
        return {};
    }
    if ((o.fieldFlags & kFieldClientAreaOffset) && (!coordOk(o.clientOffsetX) || !coordOk(o.clientOffsetY))) {
        ++dropped_;
        return {};
    }
    if ((o.fieldFlags & kFieldClientAreaSize) && (!sizeOk(o.clientAreaWidth) || !sizeOk(o.clientAreaHeight))) {
        ++dropped_;
        return {};
    }
    const auto rectsOk = [](const std::vector<Rect>& rs) {
        if (rs.size() > kMaxRailRects)
            return false;
        for (const Rect& r : rs)
            if (!coordOk(r.x) || !coordOk(r.y) || !sizeOk(r.w) || !sizeOk(r.h))
                return false;
        return true;
    };
    if (((o.fieldFlags & kFieldWndRects) && !rectsOk(o.windowRects)) ||
        ((o.fieldFlags & kFieldVisibility) && !rectsOk(o.visibilityRects))) {
        ++dropped_;
        return {};
    }
    const auto before = snapshot();
    RailWindow& w = windows_[o.windowId];
    w.id = o.windowId;
    if (o.fieldFlags & kFieldOwner)
        w.owner = o.ownerWindowId == o.windowId ? 0 : o.ownerWindowId;
    if (o.fieldFlags & kFieldStyle) {
        w.style = o.style;
        w.exStyle = o.extendedStyle;
    }
    if (o.fieldFlags & kFieldShow)
        w.showState = o.showState;
    if (o.fieldFlags & kFieldTitle)
        w.title = cleanTitle(o.title);
    if (o.fieldFlags & kFieldClientAreaOffset) {
        w.client.x = o.clientOffsetX;
        w.client.y = o.clientOffsetY;
    }
    if (o.fieldFlags & kFieldClientAreaSize) {
        w.client.w = static_cast<std::int32_t>(o.clientAreaWidth);
        w.client.h = static_cast<std::int32_t>(o.clientAreaHeight);
    }
    if (o.fieldFlags & kFieldWndOffset) {
        // The visibility region moves with the window unless this very order says where it is now.
        const std::int32_t dx = o.windowOffsetX - w.window.x, dy = o.windowOffsetY - w.window.y;
        w.window.x = o.windowOffsetX;
        w.window.y = o.windowOffsetY;
        if (!(o.fieldFlags & kFieldVisOffset) && !o.isNew) {
            w.visibleOffsetX += dx;
            w.visibleOffsetY += dy;
        }
    }
    if (o.fieldFlags & kFieldWndSize) {
        w.window.w = static_cast<std::int32_t>(o.windowWidth);
        w.window.h = static_cast<std::int32_t>(o.windowHeight);
    }
    if (o.fieldFlags & kFieldWndRects)
        w.windowRects = o.windowRects;
    if (o.fieldFlags & kFieldVisOffset) {
        w.visibleOffsetX = o.visibleOffsetX;
        w.visibleOffsetY = o.visibleOffsetY;
    }
    if (o.fieldFlags & kFieldVisibility)
        w.visibilityRects = o.visibilityRects;
    // A window resized without new region information: its old region no longer describes it.
    if ((o.fieldFlags & kFieldWndSize) && !(o.fieldFlags & kFieldVisibility))
        w.visibilityRects.clear();
    if ((o.fieldFlags & kFieldWndSize) && !(o.fieldFlags & kFieldWndRects))
        w.windowRects.clear();
    recompute(w);
    if (w.showState != kShowHide)
        w.seenVisible = true;
    return diff(before);
}

std::vector<RailChange> RailWindowTracker::remove(std::uint32_t id) {
    if (!windows_.count(id))
        return {};
    const auto before = snapshot();
    windows_.erase(id);
    std::erase(zorder_, id);
    if (active_ == id)
        active_ = 0;
    return diff(before);
}

std::vector<RailChange> RailWindowTracker::setDesktop(std::optional<std::uint32_t> active,
                                                      const std::vector<std::uint32_t>* zorder) {
    const auto before = snapshot();
    if (active)
        active_ = *active;
    if (zorder) {
        zorder_.clear();
        for (std::uint32_t id : *zorder) {
            if (zorder_.size() >= kMaxRailWindows)
                break;
            if (std::find(zorder_.begin(), zorder_.end(), id) == zorder_.end())
                zorder_.push_back(id);
        }
    }
    return diff(before);
}

std::vector<RailChange> RailWindowTracker::setMinMax(std::uint32_t id, std::int32_t minW, std::int32_t minH,
                                                     std::int32_t maxW, std::int32_t maxH) {
    auto it = windows_.find(id);
    if (it == windows_.end())
        return {};
    const auto before = snapshot();
    const auto clampDim = [](std::int32_t v) { return std::clamp(v, 0, kRailCoordLimit); };
    it->second.minTrackW = clampDim(minW);
    it->second.minTrackH = clampDim(minH);
    it->second.maxTrackW = clampDim(maxW);
    it->second.maxTrackH = clampDim(maxH);
    return diff(before);
}

std::vector<RailChange> RailWindowTracker::setIconSerial(std::uint32_t id, std::uint32_t serial) {
    auto it = windows_.find(id);
    if (it == windows_.end())
        return {};
    const auto before = snapshot();
    it->second.iconSerial = serial;
    return diff(before);
}

std::vector<RailChange> RailWindowTracker::setAppId(std::uint32_t id, std::string_view appId) {
    auto it = windows_.find(id);
    if (it == windows_.end())
        return {};
    const auto before = snapshot();
    it->second.appId = cleanTitle(appId.substr(0, 520));
    return diff(before);
}

std::vector<RailChange> RailWindowTracker::clear() {
    const auto before = snapshot();
    windows_.clear();
    zorder_.clear();
    active_ = 0;
    return diff(before);
}

const RailWindow* RailWindowTracker::find(std::uint32_t id) const {
    auto it = windows_.find(id);
    return it == windows_.end() ? nullptr : &it->second;
}

std::optional<RailWindowView> RailWindowTracker::view(std::uint32_t id) const {
    const RailWindow* w = find(id);
    if (!w)
        return std::nullopt;
    RailWindowView v = makeView(*w);
    if (v.role == RailRole::Hidden)
        return std::nullopt;
    return v;
}

std::optional<Rect> RailWindowTracker::windowRectForVisible(std::uint32_t id, const Rect& v) const {
    const RailWindow* w = find(id);
    if (!w || v.w <= 0 || v.h <= 0)
        return std::nullopt;
    const std::int32_t left = w->visible.x - w->window.x, top = w->visible.y - w->window.y;
    const std::int32_t extraW = std::max(0, w->window.w - w->visible.w),
                       extraH = std::max(0, w->window.h - w->visible.h);
    Rect r{v.x - left, v.y - top, v.w + extraW, v.h + extraH};
    r.x = std::clamp(r.x, -kRailCoordLimit, kRailCoordLimit);
    r.y = std::clamp(r.y, -kRailCoordLimit, kRailCoordLimit);
    r.w = std::clamp(r.w, 1, kRailCoordLimit);
    r.h = std::clamp(r.h, 1, kRailCoordLimit);
    return r;
}

// ---------------- execute ----------------

Status validateRailExec(const RailExec& e) {
    if (e.program.empty())
        return fail(ErrorCode::InvalidArgument, "RemoteApp program is empty");
    if (utf16Units(e.program) > kMaxRailProgramChars)
        return fail(ErrorCode::InvalidArgument, "RemoteApp program is too long");
    if (utf16Units(e.workingDir) > kMaxRailProgramChars)
        return fail(ErrorCode::InvalidArgument, "RemoteApp working directory is too long");
    if (utf16Units(e.arguments) > kMaxRailArgumentsChars)
        return fail(ErrorCode::InvalidArgument, "RemoteApp arguments are too long");
    if (hasControl(e.program) || hasControl(e.workingDir) || hasControl(e.arguments))
        return fail(ErrorCode::InvalidArgument, "RemoteApp fields must not contain control characters");
    if (e.program.starts_with("||")) {
        const std::string_view alias = std::string_view(e.program).substr(2);
        if (alias.empty() || alias.size() > 64)
            return fail(ErrorCode::InvalidArgument, "RemoteApp alias must be 1..64 characters");
        for (char c : alias)
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '_' || c == '.' || c == '-'))
                return fail(ErrorCode::InvalidArgument,
                            "RemoteApp alias has characters other than letters, digits, space, _ . -");
    } else if (e.program.find('"') != std::string::npos) {
        return fail(ErrorCode::InvalidArgument, "RemoteApp program must not contain quotes (arguments go in args)");
    }
    return {};
}

std::string windowsCommandLine(std::span<const std::string> args) {
    std::string out;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (i)
            out.push_back(' ');
        if (!a.empty() && a.find_first_of(" \t\n\v\"") == std::string::npos) {
            out += a;
            continue;
        }
        out.push_back('"');
        std::size_t backslashes = 0;
        for (char c : a) {
            if (c == '\\') {
                ++backslashes;
                continue;
            }
            if (c == '"') {
                out.append(backslashes * 2 + 1, '\\');
                out.push_back('"');
            } else {
                out.append(backslashes, '\\');
                out.push_back(c);
            }
            backslashes = 0;
        }
        out.append(backslashes * 2, '\\');  // before the closing quote
        out.push_back('"');
    }
    return out;
}

std::string railAppKey(std::string_view id) {
    std::string_view k = id;
    if (const auto bang = k.find('!'); bang != std::string_view::npos) {  // AppUserModelID: family name before '!'
        k = k.substr(0, bang);
        if (const auto us = k.rfind('_'); us != std::string_view::npos && us > 0)
            k = k.substr(0, us);
    } else {
        if (const auto slash = k.find_last_of("\\/"); slash != std::string_view::npos)
            k = k.substr(slash + 1);
        if (k.size() > 4) {
            std::string tail(k.substr(k.size() - 4));
            for (char& c : tail)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (tail == ".exe")
                k = k.substr(0, k.size() - 4);
        }
    }
    std::string out;
    for (char c : k.substr(0, 128))
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-')
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

std::string railExecResultText(std::uint16_t r, std::uint32_t raw) {
    using namespace rail;
    switch (r) {
        case kExecOk:
            return "started";
        case kExecHookNotLoaded:
            return "the server's RemoteApp shell hook is not loaded (RemoteApp is not available on this host)";
        case kExecDecodeFailed:
            return "the server could not decode the request";
        case kExecNotInAllowList:
            return "not in the host's RemoteApp allow list (client Windows needs the TSAppAllowList policy "
                   "fDisabledAllowList=1 set by an administrator)";
        case kExecFileNotFound:
            return "program not found on the host";
        case kExecFail:
            return "the host failed to start the program (error " + std::to_string(raw) + ")";
        case kExecSessionLocked:
            return "the remote session is locked";
        default:
            return "unknown RemoteApp result " + std::to_string(r) + " (error " + std::to_string(raw) + ")";
    }
}

// ---------------- icons ----------------

Result<std::vector<std::uint8_t>> railIconToBgra(const RailIconBits& ic) {
    const std::uint32_t w = ic.width, h = ic.height, bpp = ic.bpp;
    if (w == 0 || h == 0 || w > kMaxRailIconDim || h > kMaxRailIconDim)
        return fail(ErrorCode::InvalidArgument, "icon size out of range");
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32)
        return fail(ErrorCode::Unsupported, "icon bit depth not supported");
    const std::size_t packed = (static_cast<std::size_t>(w) * bpp + 7) / 8;
    const std::size_t padded = ((static_cast<std::size_t>(w) * bpp + 31) / 32) * 4;
    std::size_t stride = 0;
    if (ic.bitsColor.size() >= padded * h)
        stride = padded;
    else if (ic.bitsColor.size() >= packed * h)
        stride = packed;
    else
        return fail(ErrorCode::ProtocolError, "icon colour data too short");
    const std::size_t paletteEntries = ic.colorTable.size() / 4;
    if (bpp <= 8 && paletteEntries == 0)
        return fail(ErrorCode::ProtocolError, "palette icon without a colour table");
    std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4);
    bool anyAlpha = false;
    for (std::uint32_t y = 0; y < h; ++y) {
        const std::uint8_t* row = ic.bitsColor.data() + stride * (h - 1 - y);  // bottom-up
        for (std::uint32_t x = 0; x < w; ++x) {
            std::uint8_t b = 0, g = 0, r = 0, a = 0xFF;
            switch (bpp) {
                case 32:
                    b = row[x * 4];
                    g = row[x * 4 + 1];
                    r = row[x * 4 + 2];
                    a = row[x * 4 + 3];
                    if (a)
                        anyAlpha = true;
                    break;
                case 24:
                    b = row[x * 3];
                    g = row[x * 3 + 1];
                    r = row[x * 3 + 2];
                    break;
                case 16: {
                    const unsigned v = row[x * 2] | (row[x * 2 + 1] << 8);  // RGB565
                    r = static_cast<std::uint8_t>(((v >> 11) & 0x1F) * 255 / 31);
                    g = static_cast<std::uint8_t>(((v >> 5) & 0x3F) * 255 / 63);
                    b = static_cast<std::uint8_t>((v & 0x1F) * 255 / 31);
                    break;
                }
                default: {
                    const std::size_t bit = static_cast<std::size_t>(x) * bpp;
                    const unsigned byte = row[bit / 8];
                    const unsigned shift = 8 - bpp - (bit % 8);
                    const unsigned idx = (byte >> shift) & ((1u << bpp) - 1);
                    if (idx < paletteEntries) {
                        b = ic.colorTable[idx * 4];
                        g = ic.colorTable[idx * 4 + 1];
                        r = ic.colorTable[idx * 4 + 2];
                    }
                    break;
                }
            }
            std::uint8_t* px = out.data() + (static_cast<std::size_t>(y) * w + x) * 4;
            px[0] = b;
            px[1] = g;
            px[2] = r;
            px[3] = a;
        }
    }
    // 32 bpp icons carry their own alpha; everything else (and 32 bpp with an all-zero alpha channel) takes the
    // AND mask: a set bit is transparent. DIB rows of the mask are padded to 4 bytes.
    if (bpp != 32 || !anyAlpha) {
        const std::size_t mstride = ((static_cast<std::size_t>(w) + 31) / 32) * 4;
        const std::size_t mpacked2 = ((static_cast<std::size_t>(w) + 15) / 16) * 2;
        std::size_t ms = 0;
        if (ic.bitsMask.size() >= mstride * h)
            ms = mstride;
        else if (ic.bitsMask.size() >= mpacked2 * h)
            ms = mpacked2;
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                std::uint8_t a = 0xFF;
                if (ms) {
                    const std::uint8_t m = ic.bitsMask[ms * (h - 1 - y) + x / 8];
                    a = (m & (0x80 >> (x % 8))) ? 0x00 : 0xFF;
                }
                out[(static_cast<std::size_t>(y) * w + x) * 4 + 3] = a;
            }
    }
    return out;
}

}  // namespace remotewm::rdp
