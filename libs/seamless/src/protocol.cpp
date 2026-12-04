#include "rws/seamless/protocol.h"

#include <algorithm>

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
    json j = json::parse(line, lim.maxDepth, lim.maxWindows * 40 + 256);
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

std::string windowJson(const RemoteWindow& w) {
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
    auto n = [](auto v) { return std::to_string(v); };
    return "{\"id\":" + n(w.id) + ",\"title\":" + text(w.title, lim.maxTitleBytes) + ",\"app\":" +
           text(w.appId, lim.maxAppIdBytes) + ",\"pid\":" + n(w.pid) + ",\"x\":" + n(w.rect.x) + ",\"y\":" +
           n(w.rect.y) + ",\"w\":" + n(w.rect.w) + ",\"h\":" + n(w.rect.h) + ",\"frame\":[" + n(w.frame.left) + "," +
           n(w.frame.right) + "," + n(w.frame.top) + "," + n(w.frame.bottom) + "],\"state\":[" + st +
           "],\"stack\":" + n(w.stacking) + ",\"parent\":" + n(w.parent) + ",\"type\":" + quote(toString(w.type)) + "}";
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
    }
    return "?";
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
        return AgentMessage{std::move(h)};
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
    else return fail(ErrorCode::Unsupported, "unknown request type");
    RWS_TRY(req, getInt(j, "req", 0, static_cast<std::int64_t>(kMaxId), 0));
    r.req = static_cast<std::uint64_t>(req);
    if (r.kind == Request::Kind::Snapshot) return r;
    RWS_TRY(id, getInt(j, "id", 1, static_cast<std::int64_t>(kMaxId)));
    r.window = static_cast<RemoteWindowId>(id);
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
    return "{\"type\":\"hello\",\"version\":" + std::to_string(h.version) + ",\"agent\":" +
           text(h.agent, Limits{}.maxAgentBytes) + ",\"mode\":" + quote(toString(h.mode)) + ",\"caps\":[" + caps +
           "],\"desktop\":{\"w\":" + std::to_string(h.desktopWidth) + ",\"h\":" + std::to_string(h.desktopHeight) + "}}\n";
}

std::string encode(const DesktopSnapshot& s) {
    std::string ws;
    std::size_t count = 0;
    for (const auto& w : s.windows) {
        if (count++ >= Limits{}.maxWindows) break;
        if (!ws.empty()) ws += ',';
        ws += windowJson(w);
    }
    return "{\"type\":\"snapshot\",\"seq\":" + std::to_string(s.seq) + ",\"desktop\":{\"w\":" +
           std::to_string(s.desktopWidth) + ",\"h\":" + std::to_string(s.desktopHeight) + "},\"windows\":[" + ws + "]}\n";
}

std::string encode(const WindowAdded& m) {
    return "{\"type\":\"window_added\",\"seq\":" + std::to_string(m.seq) + ",\"window\":" + windowJson(m.window) + "}\n";
}
std::string encode(const WindowChanged& m) {
    return "{\"type\":\"window_changed\",\"seq\":" + std::to_string(m.seq) + ",\"window\":" + windowJson(m.window) + "}\n";
}
std::string encode(const WindowRemoved& m) {
    return "{\"type\":\"window_removed\",\"seq\":" + std::to_string(m.seq) + ",\"id\":" + std::to_string(m.id) + "}\n";
}
std::string encode(const RequestResult& r) {
    std::string out = "{\"type\":\"result\",\"req\":" + std::to_string(r.req) + ",\"ok\":" + (r.ok ? "true" : "false");
    if (!r.error.empty()) out += ",\"error\":" + text(r.error, 128);
    return out + "}\n";
}
std::string encode(const Request& r) {
    std::string out = std::string("{\"type\":") + quote(toString(r.kind)) + ",\"req\":" + std::to_string(r.req);
    if (r.kind != Request::Kind::Snapshot) out += ",\"id\":" + std::to_string(r.window);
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
