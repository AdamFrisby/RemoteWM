// rws-seamless-agent — endpoint-side agent for X11 desktops (ADR 0009, protocol in rws/seamless/protocol.h and
// rws/seamless/frame_codec.h). It reports the window list, executes polite window requests and, for a
// controller that negotiates protocol v2, streams each window's own pixels (capture.cpp) and injects pointer
// and key input into windows (input.cpp).
//
// SECURITY: this agent has no authentication of its own. It speaks over stdio (default; intended to be
// spawned through the authenticated companion channel or `ssh host rws-seamless-agent`), a 0600 unix socket,
// or a TCP socket bound to 127.0.0.1 ONLY (reach it through an SSH tunnel). It must never be exposed on a
// LAN: anyone who can talk to it can enumerate window titles, focus/close/move windows, read window contents
// and type into the session. v2 features are only honoured after the controller's own `hello` request.
// It can never kill a client: only WM-mediated close (_NET_CLOSE_WINDOW / WM_DELETE_WINDOW) exists.
// Input requests are logged as metadata (window id, counts); key symbols are never logged.
//
// CONTROLLERS: up to kMaxControllers connections are served at once (socket transports), each with its own
// stream state (tiers, keyframes, flow control, encoding). Input injection is exclusive: the first controller
// that asks for it owns it, the others are observers and are promoted in connection order when the owner
// leaves. A connection beyond the limit gets a hello carrying "error":"busy" and is closed - never a hang.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <xcb/xcb.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "capture.h"
#include "input.h"
#include "rws/seamless/protocol.h"
#include "x11.h"

using namespace rws::seamless;
using namespace rws::agent;

namespace {

volatile std::sig_atomic_t gTerminate = 0;
void onTerminate(int) { gTerminate = 1; }

bool connectX(X& x) {
    int screenNo = 0;
    x.c = xcb_connect(nullptr, &screenNo);
    if (!x.c || xcb_connection_has_error(x.c)) return false;
    auto it = xcb_setup_roots_iterator(xcb_get_setup(x.c));
    for (int i = 0; i < screenNo && it.rem; ++i) xcb_screen_next(&it);
    x.screen = it.data;
    if (!x.screen) return false;
    x.root = x.screen->root;
    const std::uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    xcb_change_window_attributes(x.c, x.root, XCB_CW_EVENT_MASK, &mask);
    xcb_flush(x.c);
    return true;
}

void refreshWmSupport(X& x) {
    x.ewmhWm = !x.prop32(x.root, x.atom("_NET_SUPPORTING_WM_CHECK"), 1).empty();
    x.supported.clear();
    for (auto a : x.prop32(x.root, x.atom("_NET_SUPPORTED"), 1024)) x.supported.insert(a);
}

WindowType mapType(X& x, const std::vector<std::uint32_t>& types) {
    static const std::pair<const char*, WindowType> table[] = {
        {"_NET_WM_WINDOW_TYPE_NORMAL", WindowType::Normal}, {"_NET_WM_WINDOW_TYPE_DIALOG", WindowType::Dialog},
        {"_NET_WM_WINDOW_TYPE_UTILITY", WindowType::Utility}, {"_NET_WM_WINDOW_TYPE_TOOLBAR", WindowType::Toolbar},
        {"_NET_WM_WINDOW_TYPE_SPLASH", WindowType::Splash}, {"_NET_WM_WINDOW_TYPE_MENU", WindowType::Menu},
        {"_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", WindowType::DropdownMenu},
        {"_NET_WM_WINDOW_TYPE_POPUP_MENU", WindowType::PopupMenu}, {"_NET_WM_WINDOW_TYPE_TOOLTIP", WindowType::Tooltip},
        {"_NET_WM_WINDOW_TYPE_COMBO", WindowType::Combo}, {"_NET_WM_WINDOW_TYPE_NOTIFICATION", WindowType::Notification},
        {"_NET_WM_WINDOW_TYPE_DND", WindowType::Dnd}, {"_NET_WM_WINDOW_TYPE_DOCK", WindowType::Dock},
        {"_NET_WM_WINDOW_TYPE_DESKTOP", WindowType::Desktop},
    };
    for (auto t : types)
        for (const auto& [name, type] : table)
            if (t == x.atom(name)) return type;
    return WindowType::Unknown;
}

// Reads one window. Returns false when the window vanished meanwhile.
bool describe(X& x, xcb_window_t win, bool managed, RemoteWindow& w) {
    auto attrs = own(xcb_get_window_attributes_reply(x.c, xcb_get_window_attributes(x.c, win), nullptr));
    auto geom = own(xcb_get_geometry_reply(x.c, xcb_get_geometry(x.c, win), nullptr));
    auto pos = own(xcb_translate_coordinates_reply(x.c, xcb_translate_coordinates(x.c, win, x.root, 0, 0), nullptr));
    if (!attrs || !geom || !pos) return false;
    if (attrs->_class != XCB_WINDOW_CLASS_INPUT_OUTPUT) return false;
    w.id = win;
    w.rect = Rect{pos->dst_x, pos->dst_y, geom->width, geom->height};
    w.state = WindowState{};
    w.state.mapped = attrs->map_state == XCB_MAP_STATE_VIEWABLE;
    w.state.overrideRedirect = attrs->override_redirect != 0;
    w.title = x.propBytes(win, x.atom("_NET_WM_NAME"), 2048);
    if (w.title.empty()) w.title = x.propBytes(win, XCB_ATOM_WM_NAME, 2048);
    const std::string cls = x.propBytes(win, XCB_ATOM_WM_CLASS, 512);  // "instance\0class\0"
    if (const auto nul = cls.find('\0'); nul != std::string::npos) {
        w.appId = cls.substr(nul + 1);
        if (const auto end = w.appId.find('\0'); end != std::string::npos) w.appId.resize(end);
    }
    if (auto pid = x.prop32(win, x.atom("_NET_WM_PID"), 1); !pid.empty()) w.pid = pid[0];
    if (auto fe = x.prop32(win, x.atom("_NET_FRAME_EXTENTS"), 4); fe.size() == 4) {
        auto c = [](std::uint32_t v) { return static_cast<std::int32_t>(std::min<std::uint32_t>(v, 1024)); };
        w.frame = FrameExtents{c(fe[0]), c(fe[1]), c(fe[2]), c(fe[3])};
    }
    bool maxV = false, maxH = false;
    for (auto a : x.prop32(win, x.atom("_NET_WM_STATE"), 32)) {
        if (a == x.atom("_NET_WM_STATE_HIDDEN")) w.state.minimised = true;
        else if (a == x.atom("_NET_WM_STATE_MAXIMIZED_VERT")) maxV = true;
        else if (a == x.atom("_NET_WM_STATE_MAXIMIZED_HORZ")) maxH = true;
        else if (a == x.atom("_NET_WM_STATE_FULLSCREEN")) w.state.fullscreen = true;
        else if (a == x.atom("_NET_WM_STATE_MODAL")) w.state.modal = true;
    }
    w.state.maximised = maxV && maxH;
    if (auto tf = x.prop32(win, XCB_ATOM_WM_TRANSIENT_FOR, 1); !tf.empty() && tf[0] != x.root && tf[0] != win)
        w.parent = tf[0];
    const auto types = x.prop32(win, x.atom("_NET_WM_WINDOW_TYPE"), 8);
    w.type = types.empty() ? (managed ? (w.parent ? WindowType::Dialog : WindowType::Normal) : WindowType::Unknown)
                           : mapType(x, types);
    if (!x.selected.contains(win)) {
        const std::uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
        xcb_change_window_attributes(x.c, win, XCB_CW_EVENT_MASK, &mask);
        x.selected.insert(win);
    }
    return true;
}

DesktopSnapshot collect(X& x) {
    DesktopSnapshot s;
    if (auto g = own(xcb_get_geometry_reply(x.c, xcb_get_geometry(x.c, x.root), nullptr))) {
        s.desktopWidth = g->width;
        s.desktopHeight = g->height;
    }
    refreshWmSupport(x);
    const Limits lim;
    auto clients = x.prop32(x.root, x.atom("_NET_CLIENT_LIST_STACKING"), static_cast<std::uint32_t>(lim.maxWindows));
    if (clients.empty()) clients = x.prop32(x.root, x.atom("_NET_CLIENT_LIST"), static_cast<std::uint32_t>(lim.maxWindows));
    const auto active = x.prop32(x.root, x.atom("_NET_ACTIVE_WINDOW"), 1);
    std::set<xcb_window_t> seen;
    std::uint32_t stack = 0;
    for (auto win : clients) {
        RemoteWindow w;
        if (win == 0 || seen.contains(win) || !describe(x, win, true, w)) continue;
        seen.insert(win);
        w.stacking = stack++;
        w.state.focused = !active.empty() && active[0] == win;
        s.windows.push_back(std::move(w));
    }
    // Unmanaged (override-redirect) viewable root children: menus, popups, tooltips. Root children are
    // returned bottom-to-top; they are placed above all managed windows.
    if (auto tree = own(xcb_query_tree_reply(x.c, xcb_query_tree(x.c, x.root), nullptr))) {
        const xcb_window_t* kids = xcb_query_tree_children(tree.get());
        const int n = xcb_query_tree_children_length(tree.get());
        int popups = 0;
        for (int i = 0; i < n && popups < 32 && s.windows.size() < lim.maxWindows; ++i) {
            if (seen.contains(kids[i])) continue;
            auto attrs = own(xcb_get_window_attributes_reply(x.c, xcb_get_window_attributes(x.c, kids[i]), nullptr));
            if (!attrs || !attrs->override_redirect || attrs->map_state != XCB_MAP_STATE_VIEWABLE) continue;
            RemoteWindow w;
            if (!describe(x, kids[i], false, w) || w.rect.w <= 1 || w.rect.h <= 1) continue;
            w.stacking = stack++;
            s.windows.push_back(std::move(w));
            ++popups;
        }
    }
    for (auto it = x.selected.begin(); it != x.selected.end();)
        it = std::none_of(s.windows.begin(), s.windows.end(), [&](const RemoteWindow& w) { return w.id == *it; })
                 ? x.selected.erase(it) : std::next(it);
    computeOcclusion(s.windows);
    return s;
}

Hello makeHello(X& x, const DesktopSnapshot& s, const Capture& capture, const Input& input) {
    Hello h;
    h.agent = "rws-seamless-agent/0.3 (x11)";
    h.maxVersion = kProtocolVersionMax;
    h.desktopWidth = std::max(1, s.desktopWidth);
    h.desktopHeight = std::max(1, s.desktopHeight);
    if (!x.ewmhWm || !(x.supports("_NET_CLIENT_LIST_STACKING") || x.supports("_NET_CLIENT_LIST"))) {
        h.mode = SeamlessMode::Unsupported;  // no EWMH window manager: we cannot tell which windows are top-levels
        return h;
    }
    h.mode = SeamlessMode::RegionCarved;
    h.caps = {"window_list", "popups", "raise", "move_resize", "minimise"};
    if (x.supports("_NET_CLIENT_LIST_STACKING")) h.caps.emplace_back("occlusion");
    if (x.supports("_NET_ACTIVE_WINDOW")) h.caps.emplace_back("focus");
    h.caps.emplace_back("close");  // _NET_CLOSE_WINDOW or WM_DELETE_WINDOW; per-window refusal is reported in result
    h.caps.emplace_back("multi_controller");
    // v2 OFFERS. The mode stays region_carved: per-window capture only starts when a controller asks for it
    // with its own hello, and the controller only reports it once frames really arrive.
    if (capture.available()) { h.caps.emplace_back("per_window_pixels"); h.caps.emplace_back("cursor"); }
    if (input.available()) h.caps.emplace_back("input");
    return h;
}

// Returns an error token, or empty on success ("request delivered to the window manager"; the effect is
// confirmed by subsequent window_changed / window_removed messages, not by this result).
std::string execute(X& x, const Request& r, const std::map<RemoteWindowId, RemoteWindow>& known) {
    auto it = known.find(r.window);
    if (it == known.end()) return "not_found";
    const auto win = static_cast<xcb_window_t>(r.window);
    const bool managed = !it->second.state.overrideRedirect;
    if (!managed) return "unmanaged_window";
    switch (r.kind) {
        case Request::Kind::Focus:
            if (!x.activate(win)) return "unsupported";
            break;
        case Request::Kind::Raise:
            x.raise(win);
            break;
        case Request::Kind::Close:
            if (x.supports("_NET_CLOSE_WINDOW")) {
                x.clientMessage(win, x.atom("_NET_CLOSE_WINDOW"), XCB_CURRENT_TIME, 2);
            } else {
                const auto protos = x.prop32(win, x.atom("WM_PROTOCOLS"), 32);
                if (std::find(protos.begin(), protos.end(), x.atom("WM_DELETE_WINDOW")) == protos.end())
                    return "no_polite_close";  // never fall back to XKillClient
                x.clientMessage(win, x.atom("WM_PROTOCOLS"), x.atom("WM_DELETE_WINDOW"), XCB_CURRENT_TIME, 0, 0, 0, false);
            }
            break;
        case Request::Kind::MoveResize:
            if (x.supports("_NET_MOVERESIZE_WINDOW")) {
                // NorthWestGravity: x,y address the frame's outer corner, so subtract the frame extents to put
                // the CLIENT area at the requested position (openbox's StaticGravity handling is off by its border).
                const FrameExtents fe = it->second.frame;
                const std::uint32_t flags = 1u | (0xFu << 8) | (2u << 12);
                x.clientMessage(win, x.atom("_NET_MOVERESIZE_WINDOW"), flags, static_cast<std::uint32_t>(r.rect.x - fe.left),
                                static_cast<std::uint32_t>(r.rect.y - fe.top), static_cast<std::uint32_t>(r.rect.w),
                                static_cast<std::uint32_t>(r.rect.h));
            } else {
                const std::uint32_t v[4] = {static_cast<std::uint32_t>(r.rect.x), static_cast<std::uint32_t>(r.rect.y),
                                            static_cast<std::uint32_t>(r.rect.w), static_cast<std::uint32_t>(r.rect.h)};
                xcb_configure_window(x.c, win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
                                                   XCB_CONFIG_WINDOW_HEIGHT, v);
            }
            break;
        case Request::Kind::Minimise:
            x.clientMessage(win, x.atom("WM_CHANGE_STATE"), 3 /*IconicState*/);
            break;
        default: return "bad_request";  // handled by the caller
    }
    xcb_flush(x.c);
    return {};
}

// One controller connection. Output is non-blocking and buffered: control messages are always queued, frames
// are only produced while the buffer is empty, so a slow link delays frames instead of piling them up.
struct Client {
    int id = 0;
    int in = -1, out = -1;
    bool dead = false;         // reaped at the end of the loop iteration
    bool wantsInput = false;   // asked for input while another controller owned it (observer, promoted later)
    std::string outbuf;
    std::size_t outOff = 0;
    LineFramer framer{64 * 1024};  // requests are tiny
    int badRequests = 0;
    bool v2 = false, frames = false, input = false;
    std::uint64_t syncSent = 0, syncAcked = 0;  // frame-channel flow control (protocol.h "sync")
    bool mayStream() const { return out >= 0 && frames && drained() && syncSent - syncAcked < kMaxUnackedSyncs; }

    bool connected() const { return out >= 0; }
    bool drained() const { return outOff >= outbuf.size(); }
    // False when the connection is dead.
    bool flush() {
        while (outOff < outbuf.size()) {
            const ssize_t n = ::write(out, outbuf.data() + outOff, outbuf.size() - outOff);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                return false;
            }
            outOff += static_cast<std::size_t>(n);
        }
        if (drained()) { outbuf.clear(); outOff = 0; }
        else if (outOff > (1u << 20)) { outbuf.erase(0, outOff); outOff = 0; }
        return true;
    }
    bool send(const std::string& s) {
        if (out < 0) return false;
        if (outbuf.size() - outOff + s.size() > (96u << 20)) return false;  // controller stopped reading: give up on it
        outbuf += s;
        return flush();
    }
    bool flushBlocking(int timeoutMs) {
        const std::uint64_t until = nowMs() + static_cast<std::uint64_t>(timeoutMs);
        while (!drained()) {
            if (!flush()) return false;
            if (drained()) break;
            const std::uint64_t now = nowMs();
            if (now >= until) return false;
            pollfd p{out, POLLOUT, 0};
            poll(&p, 1, static_cast<int>(until - now));
        }
        return true;
    }
};

void setNonBlocking(int fd) {
    const int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

int usage() {
    std::fputs(
        "usage: rws-seamless-agent [--stdio | --listen-unix PATH | --listen-tcp PORT] [--once]\n"
        "  DISPLAY selects the X server. --listen-tcp binds 127.0.0.1 only; there is no authentication:\n"
        "  carry the stream over the RWS companion channel or an SSH tunnel, never expose it on a network.\n"
        "  A controller that negotiates protocol v2 can receive per-window pixel streams (XComposite/XDamage)\n"
        "  and inject pointer/key input into windows (XTEST).\n",
        stderr);
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    enum class Transport { Stdio, Unix, Tcp } transport = Transport::Stdio;
    std::string unixPath;
    int tcpPort = 0;
    bool once = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--stdio") transport = Transport::Stdio;
        else if (a == "--once") once = true;
        else if (a == "--listen-unix" && i + 1 < argc) { transport = Transport::Unix; unixPath = argv[++i]; }
        else if (a == "--listen-tcp" && i + 1 < argc) {
            transport = Transport::Tcp;
            tcpPort = std::atoi(argv[++i]);
            if (tcpPort <= 0 || tcpPort > 65535) return usage();
        } else return usage();
    }
    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa {};
    sa.sa_handler = onTerminate;  // no SA_RESTART: poll() returns and held keys are released before exiting
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);

    X x;
    if (!connectX(x)) { std::fputs("rws-seamless-agent: cannot connect to X display\n", stderr); return 1; }
    Capture capture(x);
    Input input(x);
    if (!capture.available())
        std::fprintf(stderr, "rws-seamless-agent: per-window capture unavailable: %s\n", capture.unavailableReason().c_str());
    if (!input.available()) std::fputs("rws-seamless-agent: input injection unavailable: no XTEST extension\n", stderr);

    int listener = -1;
    std::vector<std::unique_ptr<Client>> clients;  // oldest first
    int nextClientId = 1;
    int inputOwner = 0;  // Client::id of the controller that may inject input (0 = nobody)
    if (transport == Transport::Stdio) {
        // The one stdio controller joins `clients` after it has been greeted (below).
    } else if (transport == Transport::Unix) {
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (unixPath.size() >= sizeof addr.sun_path) return usage();
        std::memcpy(addr.sun_path, unixPath.c_str(), unixPath.size());
        ::unlink(unixPath.c_str());
        listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        const mode_t old = ::umask(0177);  // socket is owner-only
        const int rc = ::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
        ::umask(old);
        if (listener < 0 || rc != 0 || ::listen(listener, 8) != 0) { std::perror("rws-seamless-agent: unix listen"); return 1; }
    } else {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<std::uint16_t>(tcpPort));
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // loopback only, by design not configurable
        listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        const int one = 1;
        ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (listener < 0 || ::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(listener, 8) != 0) {
            std::perror("rws-seamless-agent: tcp listen");
            return 1;
        }
    }

    std::map<RemoteWindowId, RemoteWindow> known;
    DesktopSnapshot current;  // the model the controllers have been told about (windows bottom-to-top)
    std::int32_t desktopW = 1, desktopH = 1;
    std::uint64_t seq = 0;
    bool dirty = false;
    std::uint64_t dirtySince = 0;
    // Input requests are logged as metadata only: counts per second, never coordinates or keysyms.
    std::uint32_t loggedPointer = 0, loggedKeys = 0, loggedRefused = 0;
    RemoteWindowId loggedWindow = 0;
    std::uint64_t logSince = 0;

    auto broadcast = [&](const std::string& line) {
        for (auto& c : clients)
            if (!c->dead && !c->send(line)) c->dead = true;
    };
    // Re-reads the desktop and tells every connected controller what changed (one shared model, so a new
    // controller's snapshot and the others' diffs describe the same state).
    auto refreshModel = [&]() {
        DesktopSnapshot s = collect(x);
        desktopW = std::max(1, s.desktopWidth);
        desktopH = std::max(1, s.desktopHeight);
        std::map<RemoteWindowId, RemoteWindow> next;
        for (const auto& w : s.windows) next[w.id] = w;
        for (const auto& [id, w] : known)
            if (!next.contains(id)) broadcast(encode(WindowRemoved{++seq, id}));
        for (const auto& w : s.windows) {  // bottom-to-top
            auto it = known.find(w.id);
            if (it == known.end()) broadcast(encode(WindowAdded{++seq, w}));
            else if (!(it->second == w)) broadcast(encode(WindowChanged{++seq, w}));
        }
        known = std::move(next);
        current = std::move(s);
        capture.sync(known);  // after the JSON: a window is always announced before its first frame
        input.focusCheck();   // keys held for a window that lost the focus are released
    };
    auto sendSnapshot = [&](Client& c) -> bool {
        current.seq = ++seq;
        return c.send(encode(current));
    };
    // hello + snapshot for a connection that is not in `clients` yet (so it gets no diffs before its snapshot).
    auto greet = [&](Client& c) -> bool {
        refreshModel();
        return c.send(encode(makeHello(x, current, capture, input))) && sendSnapshot(c);
    };
    auto flushInputLog = [&](std::uint64_t now) {
        if (loggedPointer + loggedKeys + loggedRefused == 0 || now < logSince + 1000) return;
        std::fprintf(stderr, "rws-seamless-agent: input injected: window=0x%llx pointer_events=%u key_events=%u refused=%u\n",
                     static_cast<unsigned long long>(loggedWindow), loggedPointer, loggedKeys, loggedRefused);
        loggedPointer = loggedKeys = loggedRefused = 0;
    };
    // Removes dead connections: their streams end, and what the input owner held down is released. Input then
    // passes to the oldest observer that asked for it. Returns false when the agent should exit (stdio).
    auto reap = [&]() -> bool {
        for (bool again = true; again;) {
            again = false;
            for (auto it = clients.begin(); it != clients.end();) {
                Client& c = **it;
                if (!c.dead) { ++it; continue; }
                capture.removeConsumer(c.id);
                if (inputOwner == c.id) { input.releaseAll(); inputOwner = 0; }
                if (transport != Transport::Stdio && c.in >= 0) ::close(c.in);
                std::fprintf(stderr, "rws-seamless-agent: controller #%d disconnected (%zu left)\n", c.id, clients.size() - 1);
                it = clients.erase(it);
            }
            if (inputOwner == 0)
                for (auto& c : clients) {
                    if (c->dead || !c->wantsInput) continue;
                    c->wantsInput = false;
                    c->input = true;
                    inputOwner = c->id;
                    std::fprintf(stderr, "rws-seamless-agent: controller #%d now owns input\n", c->id);
                    if (!c->send(encode(InputOwner{true, {}}))) { c->dead = true; again = true; }
                    break;
                }
        }
        return transport != Transport::Stdio || !clients.empty();
    };
    // Returns the error token ("" = ok) of one v2 request.
    auto executeV2 = [&](Client& client, const Request& r) -> std::string {
        if (r.kind == Request::Kind::Hello) {
            if (client.v2) return "already_negotiated";
            if (r.hello.version < 2) return "unsupported_version";
            client.v2 = true;
            HelloAck ack;
            ack.req = r.req;
            if (r.hello.frames) {
                if (capture.available()) {
                    ack.encoding = r.hello.encodings.empty() ? PixelEncoding::Zlib : r.hello.encodings.front();
                    ack.frames = client.frames = true;
                    ack.cursor = capture.cursorAvailable();
                } else {
                    ack.reason = capture.unavailableReason();
                }
            }
            if (r.hello.input && input.available()) {
                if (inputOwner == 0 || inputOwner == client.id) {
                    inputOwner = client.id;
                    ack.input = client.input = true;
                } else {  // observer: streams and window requests work, typing/clicking is the owner's
                    client.wantsInput = true;
                    ack.reason += std::string(ack.reason.empty() ? "" : "; ") +
                                  "input is owned by another controller; this connection observes until that one disconnects";
                }
            }
            std::fprintf(stderr, "rws-seamless-agent: controller #%d hello v%d: frames=%s (%s%s) input=%s\n", client.id,
                         r.hello.version, ack.frames ? "on" : "off", toString(ack.encoding), capture.usesShm() ? ", shm" : ", getimage",
                         ack.input ? "on" : client.wantsInput ? "observer" : "off");
            if (!client.send(encode(ack))) return "io";
            if (ack.frames) {  // binary messages may follow the ack from here on; every window starts with a keyframe
                capture.addConsumer(client.id, ack.encoding);
                capture.sync(known);
            }
            return "-";  // already answered with hello_ack
        }
        if (!client.v2) return "hello_required";
        if (r.kind == Request::Kind::SyncAck) {
            if (r.req > client.syncAcked && r.req <= client.syncSent) client.syncAcked = r.req;
            return "-";
        }
        auto it = known.find(r.window);
        if (r.kind == Request::Kind::SetTier || r.kind == Request::Kind::Refresh) {
            if (!client.frames) return "unsupported";
            if (it == known.end()) return "not_found";
            const bool ok = r.kind == Request::Kind::SetTier ? capture.setTier(client.id, r.window, r.tier)
                                                             : capture.refresh(client.id, r.window);
            return ok ? "" : "not_streamed";
        }
        if (!client.input) return client.wantsInput ? "not_input_owner" : "unsupported";
        if (it == known.end()) return "not_found";
        if (!it->second.state.mapped || it->second.state.minimised) return "not_viewable";
        const std::uint64_t now = nowMs();
        if (loggedPointer + loggedKeys + loggedRefused == 0) logSince = now;
        loggedWindow = r.window;
        const std::string err = r.kind == Request::Kind::Pointer ? input.pointer(it->second, r.pointer, desktopW, desktopH)
                                                                 : input.key(it->second, r.key);
        if (!err.empty()) ++loggedRefused;
        else if (r.kind == Request::Kind::Pointer) ++loggedPointer;
        else ++loggedKeys;
        return err;
    };
    auto drainX = [&]() {
        while (xcb_generic_event_t* raw = xcb_poll_for_event(x.c)) {
            auto ev = own(raw);
            const int type = ev->response_type & 0x7f;
            if (type == 0) continue;  // error for a window that vanished: ignore
            if (type == XCB_MOTION_NOTIFY) continue;
            if (type == XCB_MAPPING_NOTIFY) { input.mappingChanged(); continue; }
            if (capture.handleEvent(ev.get())) continue;  // damage / cursor: pixels changed, the window list did not
            if (!dirty) { dirty = true; dirtySince = nowMs(); }
        }
    };
    auto serve = [&](Client& client) {
        char buf[4096];
        const ssize_t got = ::read(client.in, buf, sizeof buf);
        bool drop = got <= 0 && !(got < 0 && (errno == EINTR || errno == EAGAIN));
        if (got > 0 && !client.framer.feed(std::string_view(buf, static_cast<std::size_t>(got)))) drop = true;
        while (!drop) {
            auto line = client.framer.next();
            if (!line) { drop = client.framer.failed(); break; }
            auto req = parseRequest(*line);
            if (!req) {
                // Malformed input from the controller side: answer, and hang up if it keeps coming.
                if (++client.badRequests > 16 || !client.send(encode(RequestResult{0, false, "bad_request"}))) drop = true;
                continue;
            }
            std::string err;
            switch (req->kind) {
                case Request::Kind::Snapshot:
                    refreshModel();
                    if (!sendSnapshot(client)) drop = true;
                    break;
                case Request::Kind::Hello:
                case Request::Kind::SetTier:
                case Request::Kind::Refresh:
                case Request::Kind::Pointer:
                case Request::Kind::Key:
                case Request::Kind::SyncAck:
                    err = executeV2(client, *req);
                    break;
                default:
                    err = execute(x, *req, known);
                    break;
            }
            if (err == "io") { drop = true; continue; }
            if (err == "-") continue;
            // "req":0 marks a request whose result nobody waits for (pointer moves): stay quiet unless it failed.
            const bool quiet = req->req == 0 && err.empty() &&
                               (req->kind == Request::Kind::Pointer || req->kind == Request::Kind::Key ||
                                req->kind == Request::Kind::Refresh);
            if (!quiet && !client.send(encode(RequestResult{req->req, err.empty(), err}))) drop = true;
        }
        if (drop) client.dead = true;
    };
    auto shutdownAll = [&]() {
        capture.stop();
        input.releaseAll();
    };

    if (transport == Transport::Stdio) {
        auto c = std::make_unique<Client>();
        c->id = nextClientId++;
        c->in = STDIN_FILENO;
        c->out = STDOUT_FILENO;
        setNonBlocking(c->out);
        if (!greet(*c)) return 0;  // hello is always the first line a controller sees
        if (once) { c->flushBlocking(5000); return 0; }
        clients.push_back(std::move(c));
    }

    std::vector<pollfd> fds;
    std::vector<int> readableIds;
    bool acceptable = false;
    for (;;) {
        if (gTerminate) { shutdownAll(); return 0; }
        if (xcb_connection_has_error(x.c)) { std::fputs("rws-seamless-agent: X connection lost\n", stderr); return 1; }

        while (acceptable) {
            const int fd = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (fd < 0) break;
            auto c = std::make_unique<Client>();
            c->in = c->out = fd;
            if (clients.size() >= kMaxControllers) {
                // Explicit refusal instead of leaving the connection unanswered in the listen queue.
                Hello h;
                h.agent = "rws-seamless-agent/0.3 (x11)";
                h.maxVersion = kProtocolVersionMax;
                h.desktopWidth = desktopW;
                h.desktopHeight = desktopH;
                h.error = "busy";
                h.reason = "too many controllers are connected to this agent (limit " + std::to_string(kMaxControllers) + ")";
                c->send(encode(h));
                c->flushBlocking(200);
                ::shutdown(fd, SHUT_WR);
                ::close(fd);
                std::fputs("rws-seamless-agent: refused a controller: all controller slots are taken\n", stderr);
                continue;
            }
            c->id = nextClientId++;
            if (!greet(*c)) { ::close(fd); continue; }
            if (once) { c->flushBlocking(5000); return 0; }
            std::fprintf(stderr, "rws-seamless-agent: controller #%d connected (%zu connected)\n", c->id, clients.size() + 1);
            clients.push_back(std::move(c));
            dirty = false;
        }
        for (int id : readableIds)
            for (auto& c : clients)
                if (c->id == id && !c->dead) { serve(*c); break; }
        acceptable = false;
        readableIds.clear();
        if (!reap()) { shutdownAll(); return 0; }

        drainX();
        if (capture.takeResyncRequest() && !dirty) { dirty = true; dirtySince = nowMs() - 30; }
        // Window-list changes are coalesced (30 ms) and sent as a diff.
        if (dirty && nowMs() >= dirtySince + 30) {
            dirty = false;
            if (!clients.empty()) refreshModel();
        }
        // Frames: only while nothing is waiting to be written to that controller (back-pressure: latest
        // contents win). End to end, at most kMaxUnackedSyncs batches are in flight per controller.
        for (auto& c : clients) {
            if (c->dead || !c->mayStream()) continue;
            std::string frames;
            capture.pump(c->id, nowMs(), frames, 4u << 20);
            if (!frames.empty()) frames += encode(Sync{++c->syncSent});
            if (!frames.empty() && !c->send(frames)) c->dead = true;
        }
        for (auto& c : clients)
            if (!c->dead && !c->flush()) c->dead = true;
        if (!reap()) { shutdownAll(); return 0; }
        flushInputLog(nowMs());
        input.idle(nowMs());
        drainX();  // events that arrived while we were waiting for replies above
        xcb_flush(x.c);

        fds.clear();
        fds.push_back({xcb_get_file_descriptor(x.c), POLLIN, 0});
        if (listener >= 0) fds.push_back({listener, POLLIN, 0});
        const std::size_t firstClient = fds.size();
        int timeout = 1000;  // also bounds how long an event buffered inside xcb can go unnoticed
        const std::uint64_t now = nowMs();
        for (auto& c : clients) {
            fds.push_back({c->in, POLLIN, 0});
            fds.push_back({c->out, static_cast<short>(c->drained() ? 0 : POLLOUT), 0});
            if (c->mayStream())
                if (const int t = capture.timeoutMs(c->id, now); t >= 0) timeout = std::min(timeout, t);
        }
        if (dirty) {
            const std::uint64_t due = dirtySince + 30;
            timeout = std::min(timeout, now >= due ? 0 : static_cast<int>(due - now));
        }
        if (const int t = input.timeoutMs(now); t >= 0) timeout = std::min(timeout, t);
        if (poll(fds.data(), fds.size(), timeout) < 0 && errno != EINTR) return 1;
        acceptable = listener >= 0 && (fds[1].revents & POLLIN);
        for (std::size_t i = 0; i < clients.size(); ++i)
            if (fds[firstClient + 2 * i].revents & (POLLIN | POLLHUP | POLLERR)) readableIds.push_back(clients[i]->id);
    }
}
