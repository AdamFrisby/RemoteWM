#include "rws/seamless/protocol.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "json_min.h"

namespace rws::seamless {

namespace {
using detail::json;
using detail::quote;
using detail::toValidUtf8;
constexpr std::uint64_t kMaxId = (1ull << 53) - 1;

std::unexpected<Error> bad(std::string m) { return fail(ErrorCode::ProtocolError, std::move(m)); }

// Linear pre-scan so a deeply nested hostile document is rejected before the JSON library sees it.
bool depthOk(std::string_view s, int maxDepth) {
    int depth = 0;
    bool inStr = false, esc = false;
    for (char c : s) {
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') inStr = true;
        else if (c == '{' || c == '[') { if (++depth > maxDepth) return false; }
        else if (c == '}' || c == ']') --depth;
    }
    return true;
}

Result<json> parseObject(std::string_view line, const Limits& lim) {
    if (line.size() > lim.maxMessageBytes) return fail(ErrorCode::ResourceExhausted, "message too large");
    if (!depthOk(line, lim.maxDepth)) return fail(ErrorCode::ResourceExhausted, "message nested too deeply");
    json j = json::parse(line, lim.maxDepth, lim.maxWindows * 64 + 256);
    if (j.is_discarded()) return bad("malformed JSON");
    if (!j.is_object()) return bad("message is not an object");
    return j;
}

const json* member(const json& o, const char* key) {
    return o.find(key);
}

Result<std::int64_t> getInt(const json& o, const char* key, std::int64_t lo, std::int64_t hi,
                            std::optional<std::int64_t> dflt = std::nullopt) {
    const json* v = member(o, key);
    if (!v) {
        if (dflt) return *dflt;
        return bad(std::string("missing field: ") + key);
    }
    std::int64_t n = 0;
    if (v->is_number_unsigned()) {
        const auto u = v->u64();
        if (u > static_cast<std::uint64_t>(hi)) return bad(std::string("out of range: ") + key);
        n = static_cast<std::int64_t>(u);
    } else if (v->is_number_integer()) {
        n = v->i64();
    } else {
        return bad(std::string("not an integer: ") + key);
    }
    if (n < lo || n > hi) return bad(std::string("out of range: ") + key);
    return n;
}

Result<std::string> getString(const json& o, const char* key, std::size_t maxBytes, bool required) {
    const json* v = member(o, key);
    if (!v) {
        if (required) return bad(std::string("missing field: ") + key);
        return std::string{};
    }
    if (!v->is_string()) return bad(std::string("not a string: ") + key);
    const auto& s = v->str();
    if (s.size() > maxBytes) return fail(ErrorCode::ResourceExhausted, std::string("string too long: ") + key);
    return s;
}

Result<bool> getBool(const json& o, const char* key, bool dflt) {
    const json* v = member(o, key);
    if (!v) return dflt;
    if (!v->is_boolean()) return bad(std::string("not a boolean: ") + key);
    return v->boolean();
}

// A finite number in [lo, hi]; integers are accepted.
Result<double> getNumber(const json& v, const char* what, double lo, double hi) {
    if (!v.is_number()) return bad(std::string("not a number: ") + what);
    const double d = v.number();
    if (!std::isfinite(d) || d < lo || d > hi) return bad(std::string("out of range: ") + what);
    return d;
}

// Optional [w,h] pair of non-negative dimensions.
Result<Size> getSize(const json& o, const char* key, std::int32_t maxDim) {
    const json* v = member(o, key);
    if (!v) return Size{};
    if (!v->is_array() || v->size() != 2) return bad(std::string("must be [w,h]: ") + key);
    std::int32_t out[2];
    for (std::size_t i = 0; i < 2; ++i) {
        const json& e = (*v)[i];
        if (!e.is_number_unsigned() || e.u64() > static_cast<std::uint64_t>(maxDim)) return bad(std::string("size out of range: ") + key);
        out[i] = static_cast<std::int32_t>(e.u64());
    }
    return Size{out[0], out[1]};
}

#define RWS_TRY(var, expr)                         \
    auto var##_r = (expr);                         \
    if (!var##_r) return std::unexpected(var##_r.error()); \
    auto& var = *var##_r

Result<RemoteWindow> parseWindow(const json& o, const Limits& lim) {
    if (!o.is_object()) return bad("window is not an object");
    RemoteWindow w;
    RWS_TRY(id, getInt(o, "id", 1, static_cast<std::int64_t>(kMaxId)));
    w.id = static_cast<RemoteWindowId>(id);
    RWS_TRY(title, getString(o, "title", lim.maxTitleBytes, false));
    w.title = sanitizeDisplayText(title);
    RWS_TRY(app, getString(o, "app", lim.maxAppIdBytes, false));
    w.appId = sanitizeDisplayText(app);
    RWS_TRY(pid, getInt(o, "pid", 0, 0xffffffffll, 0));
    w.pid = static_cast<std::uint32_t>(pid);
    RWS_TRY(x, getInt(o, "x", -lim.maxCoordinate, lim.maxCoordinate));
    RWS_TRY(y, getInt(o, "y", -lim.maxCoordinate, lim.maxCoordinate));
    RWS_TRY(ww, getInt(o, "w", 0, lim.maxDimension));
    RWS_TRY(hh, getInt(o, "h", 0, lim.maxDimension));
    w.rect = Rect{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), static_cast<std::int32_t>(ww),
                  static_cast<std::int32_t>(hh)};
    if (const json* f = member(o, "frame")) {
        if (!f->is_array() || f->size() != 4) return bad("frame must be [l,r,t,b]");
        std::int32_t e[4];
        for (std::size_t i = 0; i < 4; ++i) {
            const json& v = (*f)[i];
            if (!v.is_number_integer()) return bad("frame extent not an integer");
            const auto n = v.is_number_unsigned() ? static_cast<std::int64_t>(std::min<std::uint64_t>(
                                                        v.u64(), 1u << 30))
                                                  : v.i64();
            if (n < 0 || n > lim.maxFrameExtent) return bad("frame extent out of range");
            e[i] = static_cast<std::int32_t>(n);
        }
        w.frame = FrameExtents{e[0], e[1], e[2], e[3]};
    }
    w.state = WindowState{};
    w.state.mapped = false;
    if (const json* st = member(o, "state")) {
        if (!st->is_array() || st->size() > 16) return bad("state must be a short array");
        for (const json& v : st->items()) {
            if (!v.is_string()) return bad("state flag not a string");
            const auto& s = v.str();
            if (s == "mapped") w.state.mapped = true;
            else if (s == "minimised") w.state.minimised = true;
            else if (s == "maximised") w.state.maximised = true;
            else if (s == "fullscreen") w.state.fullscreen = true;
            else if (s == "focused") w.state.focused = true;
            else if (s == "modal") w.state.modal = true;
            else if (s == "override_redirect") w.state.overrideRedirect = true;
            else if (s == "occluded") w.state.occluded = true;
            else if (s == "urgent") w.state.urgent = true;
            // unknown flags are ignored (forward compatibility)
        }
    }
    RWS_TRY(stack, getInt(o, "stack", 0, 0xffffff, 0));
    w.stacking = static_cast<std::uint32_t>(stack);
    RWS_TRY(parent, getInt(o, "parent", 0, static_cast<std::int64_t>(kMaxId), 0));
    w.parent = static_cast<RemoteWindowId>(parent);
    if (w.parent == w.id) w.parent = 0;
    RWS_TRY(type, getString(o, "type", 32, false));
    w.type = type.empty() ? WindowType::Normal : windowTypeFromString(type);
    // v3 metadata: every key optional.
    RWS_TRY(cls, getString(o, "class", lim.maxAppIdBytes, false));
    w.wmClass = sanitizeDisplayText(cls);
    RWS_TRY(inst, getString(o, "instance", lim.maxAppIdBytes, false));
    w.wmInstance = sanitizeDisplayText(inst);
    RWS_TRY(role, getString(o, "role", lim.maxRoleBytes, false));
    w.role = sanitizeDisplayText(role);
    RWS_TRY(tf, getInt(o, "transient_for", 0, static_cast<std::int64_t>(kMaxId), 0));
    w.transientFor = static_cast<RemoteWindowId>(tf);
    if (w.transientFor == w.id) w.transientFor = 0;
    RWS_TRY(modal, getBool(o, "modal", false));
    RWS_TRY(urgent, getBool(o, "urgent", false));
    if (modal) w.state.modal = true;
    if (urgent) w.state.urgent = true;
    RWS_TRY(hmin, getSize(o, "min", lim.maxDimension));
    RWS_TRY(hmax, getSize(o, "max", lim.maxDimension));
    RWS_TRY(hinc, getSize(o, "inc", lim.maxDimension));
    RWS_TRY(hbase, getSize(o, "base", lim.maxDimension));
    w.hints = SizeHints{hmin, hmax, hinc, hbase};
    RWS_TRY(icon, getInt(o, "icon", 0, 0xffffffffll, 0));
    w.iconSerial = static_cast<std::uint32_t>(icon);
    RWS_TRY(df, getString(o, "desktop_file", lim.maxDesktopIdBytes, false));
    w.desktopFile = sanitizeDisplayText(df);
    RWS_TRY(fc, getString(o, "focus_client", lim.maxClientIdBytes, false));
    if (!fc.empty() && !validClientId(fc, lim)) return bad("focus_client is not a client id");
    w.focusClient = fc;
    return w;
}

Status parseDesktop(const json& o, const Limits& lim, std::int32_t& w, std::int32_t& h) {
    const json* d = member(o, "desktop");
    if (!d || !d->is_object()) return bad("missing desktop");
    RWS_TRY(dw, getInt(*d, "w", 1, lim.maxDimension));
    RWS_TRY(dh, getInt(*d, "h", 1, lim.maxDimension));
    w = static_cast<std::int32_t>(dw);
    h = static_cast<std::int32_t>(dh);
    return {};
}

std::string clip(std::string_view s, std::size_t max) {
    if (s.size() <= max) return std::string(s);
    std::size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;  // do not split a code point
    return std::string(s.substr(0, n));
}

std::string text(std::string_view s, std::size_t max) { return quote(clip(toValidUtf8(s), max)); }

std::string sizeJson(Size s) { return "[" + std::to_string(s.w) + "," + std::to_string(s.h) + "]"; }

std::string windowJson(const RemoteWindow& w, int version) {
    const Limits lim;
    std::string st;
    auto flag = [&](bool on, const char* name) {
        if (!on) return;
        if (!st.empty()) st += ',';
        st += quote(name);
    };
    flag(w.state.mapped, "mapped");
    flag(w.state.minimised, "minimised");
    flag(w.state.maximised, "maximised");
    flag(w.state.fullscreen, "fullscreen");
    flag(w.state.focused, "focused");
    flag(w.state.modal, "modal");
    flag(w.state.overrideRedirect, "override_redirect");
    flag(w.state.occluded, "occluded");
    if (version >= 3) flag(w.state.urgent, "urgent");
    auto n = [](auto v) { return std::to_string(v); };
    std::string v3;
    if (version >= 3) {
        if (!w.wmClass.empty()) v3 += ",\"class\":" + text(w.wmClass, lim.maxAppIdBytes);
        if (!w.wmInstance.empty()) v3 += ",\"instance\":" + text(w.wmInstance, lim.maxAppIdBytes);
        if (!w.role.empty()) v3 += ",\"role\":" + text(w.role, lim.maxRoleBytes);
        if (w.transientFor != 0 && w.transientFor != w.id) v3 += ",\"transient_for\":" + n(w.transientFor);
        if (w.state.modal) v3 += ",\"modal\":true";
        if (w.state.urgent) v3 += ",\"urgent\":true";
        auto dim = [&](Size s) { return Size{std::clamp(s.w, 0, lim.maxDimension), std::clamp(s.h, 0, lim.maxDimension)}; };
        if (w.hints.min != Size{}) v3 += ",\"min\":" + sizeJson(dim(w.hints.min));
        if (w.hints.max != Size{}) v3 += ",\"max\":" + sizeJson(dim(w.hints.max));
        if (w.hints.inc != Size{}) v3 += ",\"inc\":" + sizeJson(dim(w.hints.inc));
        if (w.hints.base != Size{}) v3 += ",\"base\":" + sizeJson(dim(w.hints.base));
        if (w.iconSerial != 0) v3 += ",\"icon\":" + n(w.iconSerial);
        if (!w.desktopFile.empty()) v3 += ",\"desktop_file\":" + text(w.desktopFile, lim.maxDesktopIdBytes);
        if (validClientId(w.focusClient, lim)) v3 += ",\"focus_client\":" + quote(w.focusClient);
    }
    return "{\"id\":" + n(w.id) + ",\"title\":" + text(w.title, lim.maxTitleBytes) + ",\"app\":" +
           text(w.appId, lim.maxAppIdBytes) + ",\"pid\":" + n(w.pid) + ",\"x\":" + n(w.rect.x) + ",\"y\":" +
           n(w.rect.y) + ",\"w\":" + n(w.rect.w) + ",\"h\":" + n(w.rect.h) + ",\"frame\":[" + n(w.frame.left) + "," +
           n(w.frame.right) + "," + n(w.frame.top) + "," + n(w.frame.bottom) + "],\"state\":[" + st +
           "],\"stack\":" + n(w.stacking) + ",\"parent\":" + n(w.parent) + ",\"type\":" + quote(toString(w.type)) + v3 + "}";
}
}  // namespace

const char* toString(Request::Kind k) noexcept {
    switch (k) {
        case Request::Kind::Focus: return "focus";
        case Request::Kind::Raise: return "raise";
        case Request::Kind::Close: return "close";
        case Request::Kind::MoveResize: return "move_resize";
        case Request::Kind::Minimise: return "minimise";
        case Request::Kind::Snapshot: return "snapshot";
        case Request::Kind::Hello: return "hello";
        case Request::Kind::SetTier: return "set_tier";
        case Request::Kind::Pointer: return "pointer";
        case Request::Kind::Key: return "key";
        case Request::Kind::Refresh: return "refresh";
        case Request::Kind::SyncAck: return "sync_ack";
        case Request::Kind::Maximise: return "maximise";
        case Request::Kind::Restore: return "restore";
        case Request::Kind::Fullscreen: return "fullscreen";
        case Request::Kind::Unfullscreen: return "unfullscreen";
        case Request::Kind::Resize: return "resize";
        case Request::Kind::GetIcon: return "get_icon";
        case Request::Kind::ListApps: return "list_apps";
        case Request::Kind::Launch: return "launch";
        case Request::Kind::SubscribeStats: return "subscribe_stats";
        case Request::Kind::Drop: return "drop";
        case Request::Kind::DragOut: return "drag_out";
        case Request::Kind::DragOutEnd: return "drag_out_end";
    }
    return "?";
}

const char* toString(StreamTier t) noexcept {
    switch (t) {
        case StreamTier::Auto: return "auto";
        case StreamTier::Interactive: return "interactive";
        case StreamTier::Visible: return "visible";
        case StreamTier::Background: return "background";
        case StreamTier::Paused: return "paused";
    }
    return "auto";
}
std::optional<StreamTier> streamTierFromString(std::string_view s) noexcept {
    for (auto t : {StreamTier::Auto, StreamTier::Interactive, StreamTier::Visible, StreamTier::Background, StreamTier::Paused})
        if (s == toString(t)) return t;
    return std::nullopt;
}
std::uint32_t maxFramesPerSecond(StreamTier tier, bool focusedOrPopup) noexcept {
    switch (tier) {
        case StreamTier::Auto: return focusedOrPopup ? 30 : 5;
        case StreamTier::Interactive: return 60;
        case StreamTier::Visible: return 15;
        case StreamTier::Background: return 2;
        case StreamTier::Paused: return 0;
    }
    return 5;
}

namespace {
const char* pointerActionName(PointerInput::Action a) {
    switch (a) {
        case PointerInput::Action::Move: return "move";
        case PointerInput::Action::ButtonDown: return "down";
        case PointerInput::Action::ButtonUp: return "up";
        case PointerInput::Action::Wheel: return "wheel";
    }
    return "move";
}

bool validDesktopIdImpl(std::string_view id, const Limits& lim);

Result<ClientInfo> parseClient(const json& o, const Limits& lim) {
    if (!o.is_object()) return bad("client is not an object");
    ClientInfo c;
    RWS_TRY(id, getString(o, "id", lim.maxClientIdBytes, true));
    if (!validClientId(id, lim)) return bad("invalid client id");
    c.id = id;
    RWS_TRY(name, getString(o, "name", lim.maxClientNameBytes, false));
    c.name = sanitizeDisplayText(name);
    RWS_TRY(color, getString(o, "color", 7, false));
    if (!color.empty() && !validClientColor(color)) return bad("client color must be #rrggbb");
    c.color = color;
    RWS_TRY(input, getBool(o, "input", false));
    RWS_TRY(self, getBool(o, "self", false));
    c.input = input;
    c.self = self;
    return c;
}

std::string clientJson(std::string_view id, std::string_view name, std::string_view color) {
    const Limits lim;
    return "\"id\":" + quote(validClientId(id, lim) ? std::string(id) : std::string("invalid")) + ",\"name\":" +
           text(name, lim.maxClientNameBytes) + ",\"color\":" + quote(validClientColor(color) ? std::string(color) : std::string("#808080"));
}

// Base64 "icon data" member -> bytes of at most maxBytes.
Result<std::vector<std::uint8_t>> getBase64(const json& o, const char* key, std::size_t maxBytes, bool required) {
    const json* v = member(o, key);
    if (!v) {
        if (required) return bad(std::string("missing field: ") + key);
        return std::vector<std::uint8_t>{};
    }
    if (!v->is_string()) return bad(std::string("not a string: ") + key);
    return base64Decode(v->str(), maxBytes);
}

std::string number(double d) {
    if (!std::isfinite(d)) d = 0;
    char buf[40];
    std::snprintf(buf, sizeof buf, "%.2f", d);
    return buf;
}
}  // namespace

namespace {
// A desktop entry id: bounded, printable ASCII without '/', not starting with '.', ending in ".desktop".
bool validDesktopIdImpl(std::string_view id, const Limits& lim) {
    if (id.size() <= 8 || id.size() > lim.maxDesktopIdBytes || id.front() == '.' || !id.ends_with(".desktop")) return false;
    for (const char ch : id) {
        const auto c = static_cast<unsigned char>(ch);
        if (c <= 0x20 || c >= 0x7f || c == '/' || c == '\\' || c == '"') return false;
    }
    return true;
}
}  // namespace
bool validDesktopId(std::string_view id, const Limits& lim) noexcept { return validDesktopIdImpl(id, lim); }

bool validClientId(std::string_view id, const Limits& lim) noexcept {
    if (id.empty() || id.size() > lim.maxClientIdBytes) return false;
    for (const char c : id)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return false;
    return true;
}
bool validClientColor(std::string_view c) noexcept {
    if (c.size() != 7 || c[0] != '#') return false;
    for (std::size_t i = 1; i < 7; ++i)
        if (!((c[i] >= '0' && c[i] <= '9') || (c[i] >= 'a' && c[i] <= 'f') || (c[i] >= 'A' && c[i] <= 'F'))) return false;
    return true;
}

std::string base64Encode(std::span<const std::uint8_t> in) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const std::uint32_t v = (std::uint32_t{in[i]} << 16) | (std::uint32_t{in[i + 1]} << 8) | in[i + 2];
        out += {tbl[v >> 18], tbl[(v >> 12) & 63], tbl[(v >> 6) & 63], tbl[v & 63]};
    }
    if (i + 1 == in.size()) {
        const std::uint32_t v = std::uint32_t{in[i]} << 16;
        out += {tbl[v >> 18], tbl[(v >> 12) & 63], '=', '='};
    } else if (i + 2 == in.size()) {
        const std::uint32_t v = (std::uint32_t{in[i]} << 16) | (std::uint32_t{in[i + 1]} << 8);
        out += {tbl[v >> 18], tbl[(v >> 12) & 63], tbl[(v >> 6) & 63], '='};
    }
    return out;
}

Result<std::vector<std::uint8_t>> base64Decode(std::string_view in, std::size_t maxBytes) {
    if (in.size() % 4 != 0) return bad("base64: length is not a multiple of 4");
    if (in.size() / 4 > maxBytes / 3 + 1) return fail(ErrorCode::ResourceExhausted, "base64: data too large");
    std::size_t pad = 0;
    if (!in.empty() && in.back() == '=') pad = in[in.size() - 2] == '=' ? 2 : 1;
    const std::size_t outSize = in.size() / 4 * 3 - pad;
    if (outSize > maxBytes) return fail(ErrorCode::ResourceExhausted, "base64: data too large");
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::vector<std::uint8_t> out;
    out.reserve(outSize);
    for (std::size_t i = 0; i < in.size(); i += 4) {
        const bool last = i + 4 == in.size();
        int v[4];
        for (std::size_t k = 0; k < 4; ++k) {
            const char c = in[i + k];
            if (c == '=' && last && k >= 4 - pad) { v[k] = 0; continue; }
            v[k] = val(c);
            if (v[k] < 0) return bad("base64: invalid character");
        }
        const std::uint32_t w = (static_cast<std::uint32_t>(v[0]) << 18) | (static_cast<std::uint32_t>(v[1]) << 12) |
                                (static_cast<std::uint32_t>(v[2]) << 6) | static_cast<std::uint32_t>(v[3]);
        const std::size_t n = last ? 3 - pad : 3;
        // Canonical form: the bits that padding discards must be zero.
        if (last && ((pad == 1 && (w & 0xff)) || (pad == 2 && (w & 0xffff)))) return bad("base64: non-canonical padding");
        if (n > 0) out.push_back(static_cast<std::uint8_t>(w >> 16));
        if (n > 1) out.push_back(static_cast<std::uint8_t>(w >> 8));
        if (n > 2) out.push_back(static_cast<std::uint8_t>(w));
    }
    return out;
}

std::optional<Size> pngDimensions(std::span<const std::uint8_t> b) noexcept {
    static constexpr std::uint8_t sig[] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
    if (b.size() < 24 || !std::equal(std::begin(sig), std::end(sig), b.begin())) return std::nullopt;
    auto be = [&](std::size_t o) { return (std::uint32_t{b[o]} << 24) | (std::uint32_t{b[o + 1]} << 16) | (std::uint32_t{b[o + 2]} << 8) | b[o + 3]; };
    const std::uint32_t w = be(16), h = be(20);
    if (w == 0 || h == 0 || w > 0x7fffffff || h > 0x7fffffff) return std::nullopt;
    return Size{static_cast<std::int32_t>(w), static_cast<std::int32_t>(h)};
}

std::string sanitizeDisplayText(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c < 0x20 || c == 0x7f) { out.push_back(' '); continue; }
        if (c == 0xC2 && i + 1 < s.size()) {  // U+0080..U+009F C1 controls
            const auto d = static_cast<unsigned char>(s[i + 1]);
            if (d >= 0x80 && d <= 0x9f) { ++i; continue; }
        }
        if (c == 0xE2 && i + 2 < s.size()) {
            const auto d = static_cast<unsigned char>(s[i + 1]), e = static_cast<unsigned char>(s[i + 2]);
            const bool bidi = (d == 0x80 && ((e >= 0xAA && e <= 0xAE) || e == 0x8E || e == 0x8F)) ||  // LRE..RLO, LRM/RLM
                              (d == 0x81 && e >= 0xA6 && e <= 0xA9);                                 // LRI..PDI
            if (bidi) { i += 2; continue; }
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}

Result<AgentMessage> parseAgentMessage(std::string_view line, const Limits& lim) {
    RWS_TRY(j, parseObject(line, lim));
    RWS_TRY(type, getString(j, "type", 32, true));
    if (type == "hello") {
        Hello h;
        RWS_TRY(ver, getInt(j, "version", 0, 1000000));
        if (ver != kProtocolVersion) return fail(ErrorCode::Unsupported, "unsupported agent protocol version");
        h.version = static_cast<int>(ver);
        RWS_TRY(agent, getString(j, "agent", lim.maxAgentBytes, false));
        h.agent = sanitizeDisplayText(agent);
        RWS_TRY(mode, getString(j, "mode", 32, true));
        h.mode = seamlessModeFromString(mode);
        if (const json* caps = member(j, "caps")) {
            if (!caps->is_array()) return bad("caps must be an array");
            if (caps->size() > lim.maxCaps) return fail(ErrorCode::ResourceExhausted, "too many caps");
            for (const json& c : caps->items()) {
                if (!c.is_string()) return bad("cap not a string");
                const auto& s = c.str();
                if (s.size() > lim.maxCapBytes) return fail(ErrorCode::ResourceExhausted, "cap too long");
                h.caps.push_back(s);
            }
        }
        if (auto st = parseDesktop(j, lim, h.desktopWidth, h.desktopHeight); !st) return std::unexpected(st.error());
        RWS_TRY(maxVer, getInt(j, "max_version", 1, 1000000, kProtocolVersion));
        h.maxVersion = static_cast<int>(maxVer);
        RWS_TRY(error, getString(j, "error", 48, false));
        RWS_TRY(reason, getString(j, "reason", 256, false));
        h.error = sanitizeDisplayText(error);
        h.reason = sanitizeDisplayText(reason);
        return AgentMessage{std::move(h)};
    }
    if (type == "input_owner") {
        InputOwner o;
        RWS_TRY(input, getBool(j, "input", false));
        o.input = input;
        RWS_TRY(reason, getString(j, "reason", 256, false));
        o.reason = sanitizeDisplayText(reason);
        return AgentMessage{std::move(o)};
    }
    if (type == "presence") {
        Presence p;
        const json* cs = member(j, "clients");
        if (!cs || !cs->is_array()) return bad("missing clients");
        if (cs->size() > lim.maxClients) return fail(ErrorCode::ResourceExhausted, "too many clients");
        for (const json& cj : cs->items()) {
            RWS_TRY(c, parseClient(cj, lim));
            p.clients.push_back(std::move(c));
        }
        return AgentMessage{std::move(p)};
    }
    if (type == "focus_owner") {
        FocusOwner f;
        RWS_TRY(id, getInt(j, "id", 0, static_cast<std::int64_t>(kMaxId)));
        f.id = static_cast<RemoteWindowId>(id);
        RWS_TRY(client, getString(j, "client", lim.maxClientIdBytes, false));
        if (!client.empty() && !validClientId(client, lim)) return bad("focus_owner: invalid client id");
        f.client = client;
        return AgentMessage{std::move(f)};
    }
    if (type == "icon") {
        WindowIcon ic;
        RWS_TRY(req, getInt(j, "req", 0, static_cast<std::int64_t>(kMaxId), 0));
        RWS_TRY(id, getInt(j, "id", 1, static_cast<std::int64_t>(kMaxId)));
        RWS_TRY(serial, getInt(j, "serial", 0, 0xffffffffll, 0));
        RWS_TRY(w, getInt(j, "w", 1, lim.maxIconExtent));
        RWS_TRY(h, getInt(j, "h", 1, lim.maxIconExtent));
        RWS_TRY(format, getString(j, "format", 16, true));
        if (format != "argb32") return bad("icon: unknown format");
        const std::size_t bytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4;
        RWS_TRY(data, getBase64(j, "data", bytes, true));
        if (data.size() != bytes) return bad("icon: data does not match w*h*4");
        ic.req = static_cast<std::uint64_t>(req);
        ic.id = static_cast<RemoteWindowId>(id);
        ic.serial = static_cast<std::uint32_t>(serial);
        ic.width = static_cast<std::int32_t>(w);
        ic.height = static_cast<std::int32_t>(h);
        ic.argb = std::move(data);
        return AgentMessage{std::move(ic)};
    }
    if (type == "apps") {
        AppList l;
        RWS_TRY(req, getInt(j, "req", 0, static_cast<std::int64_t>(kMaxId), 0));
        l.req = static_cast<std::uint64_t>(req);
        RWS_TRY(more, getBool(j, "more", false));
        l.more = more;
        const json* as = member(j, "apps");
        if (!as || !as->is_array()) return bad("missing apps");
        if (as->size() > lim.maxAppsPerMessage) return fail(ErrorCode::ResourceExhausted, "too many apps in one message");
        l.apps.reserve(as->size());
        for (const json& aj : as->items()) {
            if (!aj.is_object()) return bad("app is not an object");
            AppEntry a;
            RWS_TRY(id, getString(aj, "id", lim.maxDesktopIdBytes, true));
            if (!validDesktopId(id, lim)) return bad("invalid app id");
            a.id = id;
            RWS_TRY(name, getString(aj, "name", lim.maxAppNameBytes, false));
            RWS_TRY(generic, getString(aj, "generic", lim.maxAppNameBytes, false));
            RWS_TRY(comment, getString(aj, "comment", lim.maxAppCommentBytes, false));
            a.name = sanitizeDisplayText(name);
            a.genericName = sanitizeDisplayText(generic);
            a.comment = sanitizeDisplayText(comment);
            if (const json* cats = member(aj, "categories")) {
                if (!cats->is_array()) return bad("categories must be an array");
                if (cats->size() > lim.maxAppCategories) return fail(ErrorCode::ResourceExhausted, "too many categories");
                for (const json& c : cats->items()) {
                    if (!c.is_string()) return bad("category not a string");
                    if (c.str().size() > lim.maxAppCategoryBytes) return fail(ErrorCode::ResourceExhausted, "category too long");
                    a.categories.push_back(sanitizeDisplayText(c.str()));
                }
            }
            RWS_TRY(format, getString(aj, "icon_format", 16, false));
            if (member(aj, "icon")) {
                RWS_TRY(iw, getInt(aj, "icon_w", 1, lim.maxIconExtent));
                RWS_TRY(ih, getInt(aj, "icon_h", 1, lim.maxIconExtent));
                a.iconWidth = static_cast<std::int32_t>(iw);
                a.iconHeight = static_cast<std::int32_t>(ih);
                if (format == "png") {
                    RWS_TRY(data, getBase64(aj, "icon", lim.maxPngIconBytes, true));
                    const auto dim = pngDimensions(data);
                    if (!dim || dim->w != a.iconWidth || dim->h != a.iconHeight) return bad("app icon: not a PNG of the declared size");
                    a.iconFormat = IconFormat::Png;
                    a.icon = std::move(data);
                } else if (format == "argb32") {
                    const std::size_t bytes = static_cast<std::size_t>(iw) * static_cast<std::size_t>(ih) * 4;
                    RWS_TRY(data, getBase64(aj, "icon", bytes, true));
                    if (data.size() != bytes) return bad("app icon: data does not match icon_w*icon_h*4");
                    a.iconFormat = IconFormat::Argb32;
                    a.icon = std::move(data);
                } else {
                    return bad("app icon: unknown format");
                }
            }
            for (const auto& prev : l.apps)
                if (prev.id == a.id) return bad("duplicate app id");
            l.apps.push_back(std::move(a));
        }
        return AgentMessage{std::move(l)};
    }
    if (type == "stats") {
        HostStats st;
        const json* load = member(j, "load");
        if (!load || !load->is_array() || load->size() != 3) return bad("stats: load must be [1m,5m,15m]");
        double l[3];
        for (std::size_t i = 0; i < 3; ++i) {
            RWS_TRY(v, getNumber((*load)[i], "load", 0, 1e6));
            l[i] = v;
        }
        st.load1 = l[0]; st.load5 = l[1]; st.load15 = l[2];
        RWS_TRY(cpus, getInt(j, "cpus", 0, 65536, 0));
        st.cpus = static_cast<std::uint32_t>(cpus);
        if (const json* pct = member(j, "cpu_pct")) {
            RWS_TRY(v, getNumber(*pct, "cpu_pct", 0, 100));
            st.cpuPercent = v;
        }
        constexpr std::int64_t kMaxBytes = std::int64_t{1} << 53;
        RWS_TRY(mt, getInt(j, "mem_total", 0, kMaxBytes, 0));
        RWS_TRY(ma, getInt(j, "mem_available", 0, kMaxBytes, 0));
        RWS_TRY(sto, getInt(j, "swap_total", 0, kMaxBytes, 0));
        RWS_TRY(sf, getInt(j, "swap_free", 0, kMaxBytes, 0));
        RWS_TRY(up, getInt(j, "uptime_s", 0, kMaxBytes, 0));
        st.memTotal = static_cast<std::uint64_t>(mt);
        st.memAvailable = static_cast<std::uint64_t>(ma);
        st.swapTotal = static_cast<std::uint64_t>(sto);
        st.swapFree = static_cast<std::uint64_t>(sf);
        st.uptimeSeconds = static_cast<std::uint64_t>(up);
        RWS_TRY(host, getString(j, "hostname", lim.maxHostnameBytes, false));
        st.hostname = sanitizeDisplayText(host);
        RWS_TRY(windows, getInt(j, "windows", 0, 0xffffff, 0));
        st.windows = static_cast<std::uint32_t>(windows);
        return AgentMessage{std::move(st)};
    }
    if (type == "sync") {
        RWS_TRY(seq, getInt(j, "seq", 1, static_cast<std::int64_t>(kMaxId)));
        return AgentMessage{Sync{static_cast<std::uint64_t>(seq)}};
    }
    if (type == "hello_ack") {
        HelloAck a;
        RWS_TRY(req, getInt(j, "req", 0, static_cast<std::int64_t>(kMaxId), 0));
        a.req = static_cast<std::uint64_t>(req);
        RWS_TRY(ver, getInt(j, "version", 2, 1000000));
        a.version = static_cast<int>(ver);
        RWS_TRY(frames, getBool(j, "frames", false));
        RWS_TRY(input, getBool(j, "input", false));
        RWS_TRY(cursor, getBool(j, "cursor", false));
        a.frames = frames;
        a.input = input;
        a.cursor = cursor;
        RWS_TRY(transfer, getBool(j, "transfer", false));
        RWS_TRY(lazy, getBool(j, "lazy", false));
        a.transfer = transfer;
        a.lazy = lazy;
        RWS_TRY(enc, getString(j, "encoding", 16, false));
        if (const auto e = pixelEncodingFromString(enc)) a.encoding = *e;
        else if (a.frames) return bad("hello_ack: unknown frame encoding");
        RWS_TRY(reason, getString(j, "reason", 256, false));
        a.reason = sanitizeDisplayText(reason);
        return AgentMessage{std::move(a)};
    }
    if (type == "snapshot") {
        DesktopSnapshot s;
        RWS_TRY(seq, getInt(j, "seq", 0, static_cast<std::int64_t>(kMaxId), 0));
        s.seq = static_cast<std::uint64_t>(seq);
        if (auto st = parseDesktop(j, lim, s.desktopWidth, s.desktopHeight); !st) return std::unexpected(st.error());
        const json* ws = member(j, "windows");
        if (!ws || !ws->is_array()) return bad("missing windows");
        if (ws->size() > lim.maxWindows) return fail(ErrorCode::ResourceExhausted, "too many windows");
        s.windows.reserve(ws->size());
        for (const json& wj : ws->items()) {
            RWS_TRY(w, parseWindow(wj, lim));
            for (const auto& prev : s.windows)
                if (prev.id == w.id) return bad("duplicate window id in snapshot");
            s.windows.push_back(std::move(w));
        }
        return AgentMessage{std::move(s)};
    }
    if (type == "window_added" || type == "window_changed") {
        RWS_TRY(seq, getInt(j, "seq", 0, static_cast<std::int64_t>(kMaxId), 0));
        const json* wj = member(j, "window");
        if (!wj) return bad("missing window");
        RWS_TRY(w, parseWindow(*wj, lim));
        if (type == "window_added") return AgentMessage{WindowAdded{static_cast<std::uint64_t>(seq), std::move(w)}};
        return AgentMessage{WindowChanged{static_cast<std::uint64_t>(seq), std::move(w)}};
    }
    if (type == "window_removed") {
        RWS_TRY(seq, getInt(j, "seq", 0, static_cast<std::int64_t>(kMaxId), 0));
        RWS_TRY(id, getInt(j, "id", 1, static_cast<std::int64_t>(kMaxId)));
        return AgentMessage{WindowRemoved{static_cast<std::uint64_t>(seq), static_cast<RemoteWindowId>(id)}};
    }
    if (type == "drag_source") {
        DragSource d;
        RWS_TRY(req, getInt(j, "req", 1, static_cast<std::int64_t>(kMaxId)));
        d.req = static_cast<std::uint64_t>(req);
        RWS_TRY(transfer, getString(j, "transfer", 32, true));
        if (!validTransferId(transfer)) return bad("drag_source: invalid transfer id");
        d.transfer = transfer;
        RWS_TRY(files, getInt(j, "files", 0, static_cast<std::int64_t>(std::min<std::uint64_t>(lim.maxDragFiles, kMaxId))));
        RWS_TRY(bytes, getInt(j, "bytes", 0, static_cast<std::int64_t>(kMaxId)));
        d.files = static_cast<std::uint64_t>(files);
        d.bytes = static_cast<std::uint64_t>(bytes);
        return AgentMessage{std::move(d)};
    }
    if (type == "result") {
        RequestResult r;
        RWS_TRY(req, getInt(j, "req", 0, static_cast<std::int64_t>(kMaxId)));
        r.req = static_cast<std::uint64_t>(req);
        const json* ok = member(j, "ok");
        if (!ok || !ok->is_boolean()) return bad("missing ok");
        r.ok = ok->boolean();
        RWS_TRY(err, getString(j, "error", 128, false));
        r.error = sanitizeDisplayText(err);
        return AgentMessage{std::move(r)};
    }
    return fail(ErrorCode::Unsupported, "unknown agent message type");
}

Result<Request> parseRequest(std::string_view line, const Limits& lim) {
    RWS_TRY(j, parseObject(line, lim));
    RWS_TRY(type, getString(j, "type", 32, true));
    Request r;
    if (type == "focus") r.kind = Request::Kind::Focus;
    else if (type == "raise") r.kind = Request::Kind::Raise;
    else if (type == "close") r.kind = Request::Kind::Close;
    else if (type == "move_resize") r.kind = Request::Kind::MoveResize;
    else if (type == "minimise") r.kind = Request::Kind::Minimise;
    else if (type == "snapshot") r.kind = Request::Kind::Snapshot;
    else if (type == "hello") r.kind = Request::Kind::Hello;
    else if (type == "set_tier") r.kind = Request::Kind::SetTier;
    else if (type == "pointer") r.kind = Request::Kind::Pointer;
    else if (type == "key") r.kind = Request::Kind::Key;
    else if (type == "refresh") r.kind = Request::Kind::Refresh;
    else if (type == "sync_ack") r.kind = Request::Kind::SyncAck;
    else if (type == "maximise") r.kind = Request::Kind::Maximise;
    else if (type == "restore") r.kind = Request::Kind::Restore;
    else if (type == "fullscreen") r.kind = Request::Kind::Fullscreen;
    else if (type == "unfullscreen") r.kind = Request::Kind::Unfullscreen;
    else if (type == "resize") r.kind = Request::Kind::Resize;
    else if (type == "get_icon") r.kind = Request::Kind::GetIcon;
    else if (type == "list_apps") r.kind = Request::Kind::ListApps;
    else if (type == "launch") r.kind = Request::Kind::Launch;
    else if (type == "subscribe_stats") r.kind = Request::Kind::SubscribeStats;
    else if (type == "drop") r.kind = Request::Kind::Drop;
    else if (type == "drag_out") r.kind = Request::Kind::DragOut;
    else if (type == "drag_out_end") r.kind = Request::Kind::DragOutEnd;
    else return fail(ErrorCode::Unsupported, "unknown request type");
    RWS_TRY(req, getInt(j, "req", 0, static_cast<std::int64_t>(kMaxId), 0));
    r.req = static_cast<std::uint64_t>(req);
    if (r.kind == Request::Kind::Snapshot || r.kind == Request::Kind::ListApps) return r;
    if (r.kind == Request::Kind::Launch) {
        RWS_TRY(app, getString(j, "app", lim.maxDesktopIdBytes, true));
        if (!validDesktopId(app, lim)) return bad("invalid app id");
        r.app = app;
        return r;
    }
    if (r.kind == Request::Kind::SubscribeStats) {
        RWS_TRY(ms, getInt(j, "interval_ms", 0, 0xffffffffll));
        r.intervalMs = ms == 0 ? 0 : static_cast<std::uint32_t>(std::clamp<std::int64_t>(ms, kMinStatsIntervalMs, kMaxStatsIntervalMs));
        return r;
    }
    if (r.kind == Request::Kind::SyncAck) {
        if (r.req == 0) return bad("sync_ack without seq");
        return r;
    }
    if (r.kind == Request::Kind::DragOutEnd) {
        RWS_TRY(transfer, getString(j, "transfer", 32, true));
        if (!validTransferId(transfer)) return bad("drag_out_end: invalid transfer id");
        r.transfer = transfer;
        const json* drop = member(j, "drop");
        if (!drop || !drop->is_boolean()) return bad("drag_out_end: missing drop");
        r.dropped = drop->boolean();
        return r;
    }
    if (r.kind == Request::Kind::Hello) {
        RWS_TRY(ver, getInt(j, "version", 1, 1000000));
        r.hello.version = static_cast<int>(ver);
        RWS_TRY(frames, getBool(j, "frames", false));
        RWS_TRY(input, getBool(j, "input", false));
        r.hello.frames = frames;
        r.hello.input = input;
        if (const json* encs = member(j, "encodings")) {
            if (!encs->is_array() || encs->size() > 8) return bad("encodings must be a short array");
            for (const json& e : encs->items()) {
                if (!e.is_string()) return bad("encoding not a string");
                if (const auto pe = pixelEncodingFromString(e.str())) r.hello.encodings.push_back(*pe);  // unknown: ignored
            }
        }
        if (r.hello.version >= 3) {  // a v3 controller must say who it is
            const json* cj = member(j, "client");
            if (!cj) return bad("hello: version 3 requires client");
            RWS_TRY(c, parseClient(*cj, lim));
            if (c.color.empty()) return bad("hello: client color missing");
            r.hello.client = ClientIdentity{c.id, c.name, c.color};
        }
        if (r.hello.version >= 4) {
            RWS_TRY(transfer, getBool(j, "transfer", false));
            RWS_TRY(role, getString(j, "role", 16, false));
            if (!role.empty() && role != "transfer" && role != "controller") return bad("hello: unknown role");
            r.hello.transferOnly = role == "transfer";
            r.hello.transfer = transfer || r.hello.transferOnly;
        }
        return r;
    }
    RWS_TRY(id, getInt(j, "id", 1, static_cast<std::int64_t>(kMaxId)));
    r.window = static_cast<RemoteWindowId>(id);
    if (r.kind == Request::Kind::SetTier) {
        RWS_TRY(tier, getString(j, "tier", 16, true));
        const auto t = streamTierFromString(tier);
        if (!t) return bad("unknown stream tier");
        r.tier = *t;
    } else if (r.kind == Request::Kind::Pointer) {
        RWS_TRY(action, getString(j, "action", 8, true));
        if (action == "move") r.pointer.action = PointerInput::Action::Move;
        else if (action == "down") r.pointer.action = PointerInput::Action::ButtonDown;
        else if (action == "up") r.pointer.action = PointerInput::Action::ButtonUp;
        else if (action == "wheel") r.pointer.action = PointerInput::Action::Wheel;
        else return bad("unknown pointer action");
        RWS_TRY(x, getInt(j, "x", -lim.maxCoordinate, lim.maxCoordinate));
        RWS_TRY(y, getInt(j, "y", -lim.maxCoordinate, lim.maxCoordinate));
        r.pointer.x = static_cast<std::int32_t>(x);
        r.pointer.y = static_cast<std::int32_t>(y);
        if (r.pointer.action == PointerInput::Action::ButtonDown || r.pointer.action == PointerInput::Action::ButtonUp) {
            RWS_TRY(button, getInt(j, "button", 1, 9));
            if (button >= 4 && button <= 7) return bad("wheel buttons must be sent as a wheel action");
            r.pointer.button = static_cast<std::uint8_t>(button);
        } else if (r.pointer.action == PointerInput::Action::Wheel) {
            RWS_TRY(dx, getInt(j, "dx", -lim.maxWheelSteps, lim.maxWheelSteps, 0));
            RWS_TRY(dy, getInt(j, "dy", -lim.maxWheelSteps, lim.maxWheelSteps, 0));
            r.pointer.wheelX = static_cast<std::int32_t>(dx);
            r.pointer.wheelY = static_cast<std::int32_t>(dy);
        }
    } else if (r.kind == Request::Kind::Drop || r.kind == Request::Kind::DragOut) {
        RWS_TRY(x, getInt(j, "x", -lim.maxCoordinate, lim.maxCoordinate));
        RWS_TRY(y, getInt(j, "y", -lim.maxCoordinate, lim.maxCoordinate));
        r.point = Point{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y)};
        if (r.kind == Request::Kind::DragOut) {
            RWS_TRY(buttons, getInt(j, "buttons", 0, 7, 1));
            r.buttons = static_cast<std::uint32_t>(buttons);
        } else {
            RWS_TRY(transfer, getString(j, "transfer", 32, true));
            if (!validTransferId(transfer)) return bad("drop: invalid transfer id");
            r.transfer = transfer;
            if (const json* acts = member(j, "actions")) {
                if (!acts->is_array() || acts->size() > 8) return bad("drop: actions must be a short array");
                for (const json& a : acts->items()) {
                    if (!a.is_string()) return bad("drop: action not a string");
                    if (a.str() == "copy") r.dropActions |= kDropCopy;
                    else if (a.str() == "move") r.dropActions |= kDropMove;
                    else if (a.str() == "link") r.dropActions |= kDropLink;  // unknown actions: ignored
                }
            }
        }
    } else if (r.kind == Request::Kind::Key) {
        RWS_TRY(keysym, getInt(j, "keysym", 1, 0x1fffffff));
        r.key.keysym = static_cast<std::uint32_t>(keysym);
        const json* down = member(j, "down");
        if (!down || !down->is_boolean()) return bad("missing down");
        r.key.down = down->boolean();
        RWS_TRY(mods, getInt(j, "mods", 0, 15, 0));
        r.key.modifiers = static_cast<std::uint32_t>(mods);
        RWS_TRY(code, getInt(j, "code", 0, 0xffffffffll, 0));
        r.key.code = static_cast<std::uint32_t>(code);
    }
    if (r.kind == Request::Kind::Resize) {
        RWS_TRY(w, getInt(j, "w", 1, lim.maxDimension));
        RWS_TRY(h, getInt(j, "h", 1, lim.maxDimension));
        r.rect = Rect{0, 0, static_cast<std::int32_t>(w), static_cast<std::int32_t>(h)};
    } else if (r.kind == Request::Kind::Maximise) {  // work area is optional; a half-given one is an error
        RWS_TRY(w, getInt(j, "w", 0, lim.maxDimension, 0));
        RWS_TRY(h, getInt(j, "h", 0, lim.maxDimension, 0));
        if ((w == 0) != (h == 0)) return bad("maximise: w and h must be given together");
        r.rect = Rect{0, 0, static_cast<std::int32_t>(w), static_cast<std::int32_t>(h)};
    }
    if (r.kind == Request::Kind::MoveResize) {
        RWS_TRY(x, getInt(j, "x", -lim.maxCoordinate, lim.maxCoordinate));
        RWS_TRY(y, getInt(j, "y", -lim.maxCoordinate, lim.maxCoordinate));
        RWS_TRY(w, getInt(j, "w", 1, lim.maxDimension));
        RWS_TRY(h, getInt(j, "h", 1, lim.maxDimension));
        r.rect = Rect{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), static_cast<std::int32_t>(w),
                      static_cast<std::int32_t>(h)};
    }
    return r;
}

std::string encode(const Hello& h) {
    std::string caps;
    std::size_t count = 0;
    for (const auto& c : h.caps) {
        if (count++ >= Limits{}.maxCaps) break;
        if (!caps.empty()) caps += ',';
        caps += text(c, Limits{}.maxCapBytes);
    }
    const std::string maxVer = h.maxVersion > h.version ? ",\"max_version\":" + std::to_string(h.maxVersion) : std::string();
    std::string refusal;
    if (!h.error.empty()) refusal = ",\"error\":" + text(h.error, 48) + ",\"reason\":" + text(h.reason, 256);
    return "{\"type\":\"hello\",\"version\":" + std::to_string(h.version) + maxVer + ",\"agent\":" +
           text(h.agent, Limits{}.maxAgentBytes) + ",\"mode\":" + quote(toString(h.mode)) + ",\"caps\":[" + caps +
           "],\"desktop\":{\"w\":" + std::to_string(h.desktopWidth) + ",\"h\":" + std::to_string(h.desktopHeight) + "}" +
           refusal + "}\n";
}

std::string encode(const DesktopSnapshot& s, int version) {
    std::string ws;
    std::size_t count = 0;
    for (const auto& w : s.windows) {
        if (count++ >= Limits{}.maxWindows) break;
        if (!ws.empty()) ws += ',';
        ws += windowJson(w, version);
    }
    return "{\"type\":\"snapshot\",\"seq\":" + std::to_string(s.seq) + ",\"desktop\":{\"w\":" +
           std::to_string(s.desktopWidth) + ",\"h\":" + std::to_string(s.desktopHeight) + "},\"windows\":[" + ws + "]}\n";
}

std::string encode(const WindowAdded& m, int version) {
    return "{\"type\":\"window_added\",\"seq\":" + std::to_string(m.seq) + ",\"window\":" + windowJson(m.window, version) + "}\n";
}
std::string encode(const WindowChanged& m, int version) {
    return "{\"type\":\"window_changed\",\"seq\":" + std::to_string(m.seq) + ",\"window\":" + windowJson(m.window, version) + "}\n";
}
std::string encode(const WindowRemoved& m) {
    return "{\"type\":\"window_removed\",\"seq\":" + std::to_string(m.seq) + ",\"id\":" + std::to_string(m.id) + "}\n";
}
std::string encode(const RequestResult& r) {
    std::string out = "{\"type\":\"result\",\"req\":" + std::to_string(r.req) + ",\"ok\":" + (r.ok ? "true" : "false");
    if (!r.error.empty()) out += ",\"error\":" + text(r.error, 128);
    return out + "}\n";
}
std::string encode(const HelloAck& a) {
    std::string out = "{\"type\":\"hello_ack\",\"req\":" + std::to_string(a.req) + ",\"version\":" + std::to_string(a.version) +
                      ",\"frames\":" + (a.frames ? "true" : "false") + ",\"encoding\":" + quote(toString(a.encoding)) +
                      ",\"input\":" + (a.input ? "true" : "false") + ",\"cursor\":" + (a.cursor ? "true" : "false");
    if (a.transfer) out += ",\"transfer\":true";
    if (a.lazy) out += ",\"lazy\":true";
    if (!a.reason.empty()) out += ",\"reason\":" + text(a.reason, 256);
    return out + "}\n";
}
std::string encode(const InputOwner& m) {
    std::string out = std::string("{\"type\":\"input_owner\",\"input\":") + (m.input ? "true" : "false");
    if (!m.reason.empty()) out += ",\"reason\":" + text(m.reason, 256);
    return out + "}\n";
}
std::string encode(const Presence& p) {
    std::string cs;
    std::size_t count = 0;
    for (const auto& c : p.clients) {
        if (count++ >= Limits{}.maxClients) break;
        if (!cs.empty()) cs += ',';
        cs += "{" + clientJson(c.id, c.name, c.color) + ",\"input\":" + (c.input ? "true" : "false") +
              (c.self ? ",\"self\":true" : "") + "}";
    }
    return "{\"type\":\"presence\",\"clients\":[" + cs + "]}\n";
}
std::string encode(const FocusOwner& f) {
    return "{\"type\":\"focus_owner\",\"id\":" + std::to_string(f.id) + ",\"client\":" +
           quote(validClientId(f.client) ? f.client : std::string()) + "}\n";
}
std::string encode(const WindowIcon& i) {
    return "{\"type\":\"icon\",\"req\":" + std::to_string(i.req) + ",\"id\":" + std::to_string(i.id) + ",\"serial\":" +
           std::to_string(i.serial) + ",\"w\":" + std::to_string(i.width) + ",\"h\":" + std::to_string(i.height) +
           ",\"format\":\"argb32\",\"data\":\"" + base64Encode(i.argb) + "\"}\n";
}
std::string encode(const AppList& l) {
    const Limits lim;
    std::string apps;
    std::size_t count = 0;
    for (const auto& a : l.apps) {
        if (count >= lim.maxAppsPerMessage) break;
        std::string e = "{\"id\":" + text(a.id, lim.maxDesktopIdBytes) + ",\"name\":" + text(a.name, lim.maxAppNameBytes);
        if (!a.genericName.empty()) e += ",\"generic\":" + text(a.genericName, lim.maxAppNameBytes);
        if (!a.comment.empty()) e += ",\"comment\":" + text(a.comment, lim.maxAppCommentBytes);
        if (!a.categories.empty()) {
            std::string cats;
            std::size_t n = 0;
            for (const auto& c : a.categories) {
                if (n++ >= lim.maxAppCategories) break;
                cats += (cats.empty() ? "" : ",") + text(c, lim.maxAppCategoryBytes);
            }
            e += ",\"categories\":[" + cats + "]";
        }
        if (a.iconFormat != IconFormat::None && !a.icon.empty())
            e += std::string(",\"icon_format\":") + (a.iconFormat == IconFormat::Png ? "\"png\"" : "\"argb32\"") + ",\"icon_w\":" +
                 std::to_string(a.iconWidth) + ",\"icon_h\":" + std::to_string(a.iconHeight) + ",\"icon\":\"" + base64Encode(a.icon) + "\"";
        e += "}";
        if (apps.size() + e.size() + 128 > lim.maxMessageBytes) break;
        if (!apps.empty()) apps += ',';
        apps += e;
        ++count;
    }
    return "{\"type\":\"apps\",\"req\":" + std::to_string(l.req) + (l.more ? ",\"more\":true" : "") + ",\"apps\":[" + apps + "]}\n";
}
std::string encode(const HostStats& s) {
    return "{\"type\":\"stats\",\"load\":[" + number(std::clamp(s.load1, 0.0, 1e6)) + "," + number(std::clamp(s.load5, 0.0, 1e6)) + "," +
           number(std::clamp(s.load15, 0.0, 1e6)) + "],\"cpus\":" + std::to_string(std::min<std::uint32_t>(s.cpus, 65536)) +
           ",\"cpu_pct\":" + number(std::clamp(s.cpuPercent, 0.0, 100.0)) + ",\"mem_total\":" + std::to_string(s.memTotal) +
           ",\"mem_available\":" + std::to_string(s.memAvailable) + ",\"swap_total\":" + std::to_string(s.swapTotal) +
           ",\"swap_free\":" + std::to_string(s.swapFree) + ",\"uptime_s\":" + std::to_string(s.uptimeSeconds) +
           ",\"hostname\":" + text(s.hostname, Limits{}.maxHostnameBytes) + ",\"windows\":" + std::to_string(s.windows) + "}\n";
}
bool validTransferId(std::string_view id) noexcept {
    if (id.size() != 32) return false;
    bool nonZero = false;
    for (char c : id) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        nonZero = nonZero || c != '0';
    }
    return nonZero;
}
std::string encode(const DragSource& d) {
    return "{\"type\":\"drag_source\",\"req\":" + std::to_string(d.req) + ",\"transfer\":" +
           quote(validTransferId(d.transfer) ? d.transfer : std::string()) + ",\"files\":" + std::to_string(d.files) +
           ",\"bytes\":" + std::to_string(d.bytes) + "}\n";
}
std::string encodeTransferMessage(std::span<const std::uint8_t> payload) {
    std::string out;
    out.reserve(kBinaryHeaderBytes + payload.size());
    out += static_cast<char>(kBinaryMagic0);
    out += static_cast<char>(kBinaryMagic1);
    out += static_cast<char>(BinaryType::Transfer);
    out += '\0';
    const auto n = static_cast<std::uint32_t>(payload.size());
    for (int i = 0; i < 4; ++i) out += static_cast<char>((n >> (8 * i)) & 0xff);
    out.append(reinterpret_cast<const char*>(payload.data()), payload.size());
    return out;
}
std::string encode(const Sync& m) { return "{\"type\":\"sync\",\"seq\":" + std::to_string(m.seq) + "}\n"; }
std::string encode(const Request& r) {
    std::string out = std::string("{\"type\":") + quote(toString(r.kind)) + ",\"req\":" + std::to_string(r.req);
    if (r.kind == Request::Kind::SyncAck) return out + "}\n";
    if (r.kind == Request::Kind::Hello) {
        std::string encs;
        for (auto e : r.hello.encodings) encs += (encs.empty() ? "" : ",") + quote(toString(e));
        return out + ",\"version\":" + std::to_string(r.hello.version) + ",\"frames\":" + (r.hello.frames ? "true" : "false") +
               ",\"input\":" + (r.hello.input ? "true" : "false") + ",\"encodings\":[" + encs + "]" +
               (r.hello.version >= 3 ? ",\"client\":{" + clientJson(r.hello.client.id, r.hello.client.name, r.hello.client.color) + "}"
                                     : std::string()) +
               (r.hello.version >= 4 && r.hello.transferOnly ? ",\"role\":\"transfer\"" : "") +
               (r.hello.version >= 4 && (r.hello.transfer || r.hello.transferOnly) ? ",\"transfer\":true" : "") + "}\n";
    }
    if (r.kind == Request::Kind::ListApps) return out + "}\n";
    if (r.kind == Request::Kind::Launch) return out + ",\"app\":" + text(r.app, Limits{}.maxDesktopIdBytes) + "}\n";
    if (r.kind == Request::Kind::SubscribeStats) return out + ",\"interval_ms\":" + std::to_string(r.intervalMs) + "}\n";
    if (r.kind == Request::Kind::DragOutEnd)
        return out + ",\"transfer\":" + quote(validTransferId(r.transfer) ? r.transfer : std::string()) + ",\"drop\":" +
               (r.dropped ? "true" : "false") + "}\n";
    if (r.kind == Request::Kind::Drop || r.kind == Request::Kind::DragOut) {
        out += ",\"id\":" + std::to_string(r.window) + ",\"x\":" + std::to_string(r.point.x) + ",\"y\":" + std::to_string(r.point.y);
        if (r.kind == Request::Kind::DragOut) return out + ",\"buttons\":" + std::to_string(r.buttons & 7u) + "}\n";
        std::string acts;
        if (r.dropActions == 0 || (r.dropActions & kDropCopy)) acts += "\"copy\"";
        if (r.dropActions & kDropMove) acts += std::string(acts.empty() ? "" : ",") + "\"move\"";
        if (r.dropActions & kDropLink) acts += std::string(acts.empty() ? "" : ",") + "\"link\"";
        return out + ",\"transfer\":" + quote(validTransferId(r.transfer) ? r.transfer : std::string()) + ",\"actions\":[" + acts + "]}\n";
    }
    if (r.kind != Request::Kind::Snapshot) out += ",\"id\":" + std::to_string(r.window);
    if (r.kind == Request::Kind::Resize || (r.kind == Request::Kind::Maximise && r.rect.w > 0 && r.rect.h > 0))
        out += ",\"w\":" + std::to_string(r.rect.w) + ",\"h\":" + std::to_string(r.rect.h);
    if (r.kind == Request::Kind::SetTier) out += std::string(",\"tier\":") + quote(toString(r.tier));
    if (r.kind == Request::Kind::Pointer) {
        out += std::string(",\"action\":") + quote(pointerActionName(r.pointer.action)) + ",\"x\":" + std::to_string(r.pointer.x) +
               ",\"y\":" + std::to_string(r.pointer.y);
        if (r.pointer.action == PointerInput::Action::ButtonDown || r.pointer.action == PointerInput::Action::ButtonUp)
            out += ",\"button\":" + std::to_string(r.pointer.button);
        if (r.pointer.action == PointerInput::Action::Wheel)
            out += ",\"dx\":" + std::to_string(r.pointer.wheelX) + ",\"dy\":" + std::to_string(r.pointer.wheelY);
    }
    if (r.kind == Request::Kind::Key)
        out += ",\"keysym\":" + std::to_string(r.key.keysym) + ",\"down\":" + (r.key.down ? "true" : "false") +
               ",\"mods\":" + std::to_string(r.key.modifiers) + (r.key.code ? ",\"code\":" + std::to_string(r.key.code) : std::string());
    if (r.kind == Request::Kind::MoveResize)
        out += ",\"x\":" + std::to_string(r.rect.x) + ",\"y\":" + std::to_string(r.rect.y) + ",\"w\":" +
               std::to_string(r.rect.w) + ",\"h\":" + std::to_string(r.rect.h);
    return out + "}\n";
}

Status LineFramer::feed(std::string_view bytes) {
    if (failed_) return fail(ErrorCode::ResourceExhausted, "line framer failed");
    buf_.append(bytes);
    // Find the length of the trailing partial line; fail if it exceeds the cap.
    const std::size_t lastNl = buf_.rfind('\n');
    const std::size_t partial = lastNl == std::string::npos ? buf_.size() : buf_.size() - lastNl - 1;
    if (partial > max_) {
        failed_ = true;
        buf_.clear();
        return fail(ErrorCode::ResourceExhausted, "line exceeds maximum message size");
    }
    return {};
}

std::optional<std::string> LineFramer::next() {
    while (!failed_) {
        const std::size_t nl = buf_.find('\n', scanned_);
        if (nl == std::string::npos) {
            if (scanned_ > 0) { buf_.erase(0, scanned_); scanned_ = 0; }
            return std::nullopt;
        }
        std::string line = buf_.substr(scanned_, nl - scanned_);
        scanned_ = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > max_) {
            failed_ = true;
            buf_.clear();
            return std::nullopt;
        }
        if (!line.empty()) return line;
    }
    return std::nullopt;
}

}  // namespace rws::seamless
