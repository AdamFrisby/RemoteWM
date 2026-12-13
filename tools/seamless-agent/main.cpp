// remotewm-seamless-agent — endpoint-side agent for X11 desktops (ADR 0009, protocol in remotewm/seamless/protocol.h
// and remotewm/seamless/frame_codec.h). It reports the window list, executes polite window requests and, for a
// controller that negotiates protocol v2, streams each window's own pixels (capture.cpp) and injects pointer
// and key input into windows (input.cpp).
//
// SECURITY: this agent has no authentication of its own. It speaks over stdio (default; intended to be
// spawned through the authenticated companion channel or `ssh host remotewm-seamless-agent`), a 0600 unix socket,
// or a TCP socket bound to 127.0.0.1 ONLY (reach it through an SSH tunnel). It must never be exposed on a
// LAN: anyone who can talk to it can enumerate window titles, focus/close/move windows, read window contents
// and type into the session. v2 features are only honoured after the controller's own `hello` request.
// It can never kill a client: only WM-mediated close (_NET_CLOSE_WINDOW / WM_DELETE_WINDOW) exists.
// Input requests are logged as metadata (window id, counts); key symbols are never logged.
//
// CONTROLLERS: up to kMaxControllers connections are served at once (socket transports), each with its own
// stream state (tiers, keyframes, flow control, encoding). A connection beyond the limit gets a hello carrying
// "error":"busy" and is closed - never a hang.
//   v2 controllers: input injection is exclusive among them - the first that asks owns it, the others observe
//   and are promoted in connection order when the owner leaves.
//   v3 controllers (ADR 0010, "clients" with an identity): every one that asks may inject; injection is
//   serialised (input.h), the agent attributes focus changes to the client that caused them and broadcasts
//   presence / focus_owner. v3 also adds window metadata, icons, maximise/restore/fullscreen/resize, the
//   desktop-entry catalogue with launch-by-id (apps.h - the only way this agent starts a program) and host
//   statistics. App ids are logged on launch; arguments never are.
//   v4 controllers (ADR 0012) transfer files (transfers.h: staged under ~/.cache/remotewm-host/drops, optionally a lazy
//   FUSE view), inject native drops (XDND source, dnd.h) and catch drags that leave a window (XDND target). Bytes
//   travel on dedicated transfer connections ("role":"transfer") that never take a controller slot. Transfers
//   are logged as metadata (id, file count, bytes); file names never are.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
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
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "apps.h"
#include "capture.h"
#include "dnd.h"
#include "input.h"
#include "meta.h"
#include "remotewm/seamless/protocol.h"
#include "remotewm/transfer/messages.h"
#include "stats.h"
#include "transfers.h"
#include "window_filter.h"
#include "x11.h"

using namespace remotewm::seamless;
using namespace remotewm::agent;

namespace {

constexpr const char* kAgentName = "remotewm-seamless-agent/0.5 (x11)";
// A focus change is attributed to the client whose request asked for it at most this long ago.
constexpr std::uint64_t kFocusCauseMs = 3000;

volatile std::sig_atomic_t gTerminate = 0;
void onTerminate(int) {
    gTerminate = 1;
}

bool connectX(X& x) {
    int screenNo = 0;
    x.c = xcb_connect(nullptr, &screenNo);
    if (!x.c || xcb_connection_has_error(x.c))
        return false;
    auto it = xcb_setup_roots_iterator(xcb_get_setup(x.c));
    for (int i = 0; i < screenNo && it.rem; ++i)
        xcb_screen_next(&it);
    x.screen = it.data;
    if (!x.screen)
        return false;
    x.root = x.screen->root;
    const std::uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    xcb_change_window_attributes(x.c, x.root, XCB_CW_EVENT_MASK, &mask);
    xcb_flush(x.c);
    return true;
}

void refreshWmSupport(X& x) {
    x.ewmhWm = !x.prop32(x.root, x.atom("_NET_SUPPORTING_WM_CHECK"), 1).empty();
    x.supported.clear();
    for (auto a : x.prop32(x.root, x.atom("_NET_SUPPORTED"), 1024))
        x.supported.insert(a);
}

WindowType mapType(X& x, const std::vector<std::uint32_t>& types) {
    static const std::pair<const char*, WindowType> table[] = {
        {"_NET_WM_WINDOW_TYPE_NORMAL", WindowType::Normal},
        {"_NET_WM_WINDOW_TYPE_DIALOG", WindowType::Dialog},
        {"_NET_WM_WINDOW_TYPE_UTILITY", WindowType::Utility},
        {"_NET_WM_WINDOW_TYPE_TOOLBAR", WindowType::Toolbar},
        {"_NET_WM_WINDOW_TYPE_SPLASH", WindowType::Splash},
        {"_NET_WM_WINDOW_TYPE_MENU", WindowType::Menu},
        {"_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", WindowType::DropdownMenu},
        {"_NET_WM_WINDOW_TYPE_POPUP_MENU", WindowType::PopupMenu},
        {"_NET_WM_WINDOW_TYPE_TOOLTIP", WindowType::Tooltip},
        {"_NET_WM_WINDOW_TYPE_COMBO", WindowType::Combo},
        {"_NET_WM_WINDOW_TYPE_NOTIFICATION", WindowType::Notification},
        {"_NET_WM_WINDOW_TYPE_DND", WindowType::Dnd},
        {"_NET_WM_WINDOW_TYPE_DOCK", WindowType::Dock},
        {"_NET_WM_WINDOW_TYPE_DESKTOP", WindowType::Desktop},
    };
    for (auto t : types)
        for (const auto& [name, type] : table)
            if (t == x.atom(name))
                return type;
    return WindowType::Unknown;
}

// Reads one window. Returns false when the window vanished meanwhile.
bool describe(X& x, xcb_window_t win, bool managed, RemoteWindow& w, Icons& icons, AppCatalogue& catalogue) {
    auto attrs = own(xcb_get_window_attributes_reply(x.c, xcb_get_window_attributes(x.c, win), nullptr));
    auto geom = own(xcb_get_geometry_reply(x.c, xcb_get_geometry(x.c, win), nullptr));
    auto pos = own(xcb_translate_coordinates_reply(x.c, xcb_translate_coordinates(x.c, win, x.root, 0, 0), nullptr));
    if (!attrs || !geom || !pos)
        return false;
    if (attrs->_class != XCB_WINDOW_CLASS_INPUT_OUTPUT)
        return false;
    w.id = win;
    w.rect = Rect{pos->dst_x, pos->dst_y, geom->width, geom->height};
    w.state = WindowState{};
    w.state.mapped = attrs->map_state == XCB_MAP_STATE_VIEWABLE;
    w.state.overrideRedirect = attrs->override_redirect != 0;
    w.title = x.propBytes(win, x.atom("_NET_WM_NAME"), 2048);
    if (w.title.empty())
        w.title = x.propBytes(win, XCB_ATOM_WM_NAME, 2048);
    const std::string cls = x.propBytes(win, XCB_ATOM_WM_CLASS, 512);  // "instance\0class\0"
    if (const auto nul = cls.find('\0'); nul != std::string::npos) {
        w.appId = cls.substr(nul + 1);
        if (const auto end = w.appId.find('\0'); end != std::string::npos)
            w.appId.resize(end);
    }
    if (auto pid = x.prop32(win, x.atom("_NET_WM_PID"), 1); !pid.empty())
        w.pid = pid[0];
    if (auto fe = x.prop32(win, x.atom("_NET_FRAME_EXTENTS"), 4); fe.size() == 4) {
        auto c = [](std::uint32_t v) { return static_cast<std::int32_t>(std::min<std::uint32_t>(v, 1024)); };
        w.frame = FrameExtents{c(fe[0]), c(fe[1]), c(fe[2]), c(fe[3])};
    }
    bool maxV = false, maxH = false;
    for (auto a : x.prop32(win, x.atom("_NET_WM_STATE"), 32)) {
        if (a == x.atom("_NET_WM_STATE_HIDDEN"))
            w.state.minimised = true;
        else if (a == x.atom("_NET_WM_STATE_MAXIMIZED_VERT"))
            maxV = true;
        else if (a == x.atom("_NET_WM_STATE_MAXIMIZED_HORZ"))
            maxH = true;
        else if (a == x.atom("_NET_WM_STATE_FULLSCREEN"))
            w.state.fullscreen = true;
        else if (a == x.atom("_NET_WM_STATE_MODAL"))
            w.state.modal = true;
    }
    w.state.maximised = maxV && maxH;
    if (auto tf = x.prop32(win, XCB_ATOM_WM_TRANSIENT_FOR, 1); !tf.empty() && tf[0] != x.root && tf[0] != win)
        w.parent = tf[0];
    const auto types = x.prop32(win, x.atom("_NET_WM_WINDOW_TYPE"), 8);
    w.type = types.empty() ? (managed ? (w.parent ? WindowType::Dialog : WindowType::Normal) : WindowType::Unknown)
                           : mapType(x, types);
    readWindowMeta(x, win, w);
    if (managed) {
        w.iconSerial = icons.serial(x, win);
        // Best effort: what the toolkit says (GTK / KDE publish their application id), else WM_CLASS matching.
        // Only ids the catalogue knows are reported, so the value is always something `launch` accepts.
        for (const char* prop : {"_KDE_NET_WM_DESKTOP_FILE", "_GTK_APPLICATION_ID"}) {
            std::string id = x.propBytes(win, x.atom(prop), 256);
            if (const auto nul = id.find('\0'); nul != std::string::npos)
                id.resize(nul);
            if (id.empty())
                continue;
            if (!id.ends_with(".desktop"))
                id += ".desktop";
            if (catalogue.find(id)) {
                w.desktopFile = id;
                break;
            }
        }
        if (w.desktopFile.empty())
            w.desktopFile = catalogue.desktopFileFor(w.wmClass, w.wmInstance);
    }
    if (!x.selected.contains(win)) {
        const std::uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
        xcb_change_window_attributes(x.c, win, XCB_CW_EVENT_MASK, &mask);
        x.selected.insert(win);
    }
    return true;
}

DesktopSnapshot collect(X& x, Icons& icons, AppCatalogue& catalogue) {
    DesktopSnapshot s;
    if (auto g = own(xcb_get_geometry_reply(x.c, xcb_get_geometry(x.c, x.root), nullptr))) {
        s.desktopWidth = g->width;
        s.desktopHeight = g->height;
    }
    refreshWmSupport(x);
    const Limits lim;
    auto clients = x.prop32(x.root, x.atom("_NET_CLIENT_LIST_STACKING"), static_cast<std::uint32_t>(lim.maxWindows));
    if (clients.empty())
        clients = x.prop32(x.root, x.atom("_NET_CLIENT_LIST"), static_cast<std::uint32_t>(lim.maxWindows));
    const auto active = x.prop32(x.root, x.atom("_NET_ACTIVE_WINDOW"), 1);
    std::set<xcb_window_t> seen;
    std::uint32_t stack = 0;
    for (auto win : clients) {
        RemoteWindow w;
        if (win == 0 || seen.contains(win) || !describe(x, win, true, w, icons, catalogue))
            continue;
        seen.insert(win);
        w.stacking = stack++;
        w.state.focused = !active.empty() && active[0] == win;
        s.windows.push_back(std::move(w));
    }
    // Unmanaged (override-redirect) viewable root children: menus, popups, tooltips. Root children are
    // returned bottom-to-top; they are placed above all managed windows. Window-manager internals, parked
    // off-screen helpers and tiny windows are not popups (window_filter.h).
    const std::uint32_t idMask = xcb_get_setup(x.c)->resource_id_mask;
    std::uint32_t wmBase = 0;
    if (auto check = x.prop32(x.root, x.atom("_NET_SUPPORTING_WM_CHECK"), 1); !check.empty() && check[0] != 0) {
        const auto self = x.prop32(check[0], x.atom("_NET_SUPPORTING_WM_CHECK"), 1);
        if (!self.empty() && self[0] == check[0])
            wmBase = check[0] & ~idMask;  // a live check window, not a stale id
    }
    if (auto tree = own(xcb_query_tree_reply(x.c, xcb_query_tree(x.c, x.root), nullptr))) {
        const xcb_window_t* kids = xcb_query_tree_children(tree.get());
        const int n = xcb_query_tree_children_length(tree.get());
        int popups = 0;
        for (int i = 0; i < n && popups < 32 && s.windows.size() < lim.maxWindows; ++i) {
            if (seen.contains(kids[i]) || x.internal.contains(kids[i]))
                continue;
            auto attrs = own(xcb_get_window_attributes_reply(x.c, xcb_get_window_attributes(x.c, kids[i]), nullptr));
            if (!attrs || !attrs->override_redirect || attrs->map_state != XCB_MAP_STATE_VIEWABLE ||
                attrs->_class != XCB_WINDOW_CLASS_INPUT_OUTPUT)
                continue;
            RemoteWindow w;
            if (!describe(x, kids[i], false, w, icons, catalogue))
                continue;
            remotewm::agent::UnmanagedFacts facts;
            facts.rect = w.rect;
            facts.rootWidth = s.desktopWidth;
            facts.rootHeight = s.desktopHeight;
            facts.type = w.type;
            facts.clientBase = kids[i] & ~idMask;
            facts.wmClientBase = wmBase;
            if (remotewm::agent::ignoreUnmanaged(facts))
                continue;
            w.stacking = stack++;
            s.windows.push_back(std::move(w));
            ++popups;
        }
    }
    for (auto it = x.selected.begin(); it != x.selected.end();)
        it = std::none_of(s.windows.begin(), s.windows.end(), [&](const RemoteWindow& w) { return w.id == *it; })
                 ? x.selected.erase(it)
                 : std::next(it);
    computeOcclusion(s.windows);
    return s;
}

Hello makeHello(X& x, const DesktopSnapshot& s, const Capture& capture, const Input& input, const TransferHub& hub) {
    Hello h;
    h.agent = kAgentName;
    h.maxVersion = kProtocolVersionMax;
    h.desktopWidth = std::max(1, s.desktopWidth);
    h.desktopHeight = std::max(1, s.desktopHeight);
    if (!x.ewmhWm || !(x.supports("_NET_CLIENT_LIST_STACKING") || x.supports("_NET_CLIENT_LIST"))) {
        h.mode = SeamlessMode::Unsupported;  // no EWMH window manager: we cannot tell which windows are top-levels
        return h;
    }
    h.mode = SeamlessMode::RegionCarved;
    h.caps = {"window_list", "popups", "raise", "move_resize", "minimise"};
    if (x.supports("_NET_CLIENT_LIST_STACKING"))
        h.caps.emplace_back("occlusion");
    if (x.supports("_NET_ACTIVE_WINDOW"))
        h.caps.emplace_back("focus");
    h.caps.emplace_back("close");  // _NET_CLOSE_WINDOW or WM_DELETE_WINDOW; per-window refusal is reported in result
    h.caps.emplace_back("multi_controller");
    // v2 OFFERS. The mode stays region_carved: per-window capture only starts when a controller asks for it
    // with its own hello, and the controller only reports it once frames really arrive.
    if (capture.available()) {
        h.caps.emplace_back("per_window_pixels");
        h.caps.emplace_back("cursor");
    }
    if (input.available())
        h.caps.emplace_back("input");
    // v3 OFFERS (honoured for a controller whose hello says version 3 and who it is).
    if (input.available())
        h.caps.emplace_back("multi_input");
    for (const char* cap : {"presence", "window_meta", "icons", "apps", "stats"})
        h.caps.emplace_back(cap);
    // v4 OFFERS (ADR 0012): transfers need a staging directory; drop / drag-out drive the pointer with XTEST.
    if (hub.available()) {
        h.caps.emplace_back("transfer");
        if (input.available()) {
            h.caps.emplace_back("drop_inject");
            h.caps.emplace_back("drag_out");
        }
        if (hub.lazyAvailable())
            h.caps.emplace_back("lazy_tree");
    }
    return h;
}

// Returns an error token, or empty on success ("request delivered to the window manager"; the effect is
// confirmed by subsequent window_changed / window_removed messages, not by this result).
std::string execute(X& x, const Request& r, const std::map<RemoteWindowId, RemoteWindow>& known) {
    auto it = known.find(r.window);
    if (it == known.end())
        return "not_found";
    const auto win = static_cast<xcb_window_t>(r.window);
    const bool managed = !it->second.state.overrideRedirect;
    if (!managed)
        return "unmanaged_window";
    switch (r.kind) {
        case Request::Kind::Focus:
            if (!x.activate(win))
                return "unsupported";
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
                x.clientMessage(win, x.atom("WM_PROTOCOLS"), x.atom("WM_DELETE_WINDOW"), XCB_CURRENT_TIME, 0, 0, 0,
                                false);
            }
            break;
        case Request::Kind::MoveResize:
            if (x.supports("_NET_MOVERESIZE_WINDOW")) {
                // NorthWestGravity: x,y address the frame's outer corner, so subtract the frame extents to put
                // the CLIENT area at the requested position (openbox's StaticGravity handling is off by its border).
                const FrameExtents fe = it->second.frame;
                const std::uint32_t flags = 1u | (0xFu << 8) | (2u << 12);
                x.clientMessage(win, x.atom("_NET_MOVERESIZE_WINDOW"), flags,
                                static_cast<std::uint32_t>(r.rect.x - fe.left),
                                static_cast<std::uint32_t>(r.rect.y - fe.top), static_cast<std::uint32_t>(r.rect.w),
                                static_cast<std::uint32_t>(r.rect.h));
            } else {
                const std::uint32_t v[4] = {static_cast<std::uint32_t>(r.rect.x), static_cast<std::uint32_t>(r.rect.y),
                                            static_cast<std::uint32_t>(r.rect.w), static_cast<std::uint32_t>(r.rect.h)};
                xcb_configure_window(
                    x.c, win,
                    XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, v);
            }
            break;
        case Request::Kind::Minimise:
            x.clientMessage(win, x.atom("WM_CHANGE_STATE"), 3 /*IconicState*/);
            break;
        default:
            return "bad_request";  // handled by the caller
    }
    xcb_flush(x.c);
    return {};
}

// One controller connection. Output is non-blocking and buffered: control messages are always queued, frames
// are only produced while the buffer is empty, so a slow link delays frames instead of piling them up.
struct Client {
    int id = 0;
    int in = -1, out = -1;
    bool dead = false;        // reaped at the end of the loop iteration
    bool wantsInput = false;  // asked for input while another controller owned it (observer, promoted later)
    std::string outbuf;
    std::size_t outOff = 0;
    // Requests are tiny lines; transfer messages (v4, binary) only once the connection negotiated them.
    StreamFramer framer{64 * 1024, remotewm::transfer::maxMessageBytes() + 64};
    int badRequests = 0;
    bool v2 = false, frames = false, input = false;  // v2: the controller's hello was accepted (version 2 or 3)
    int version = 1;                                 // wire version of this connection: 1, 2, 3 or 4
    bool transfer = false;                           // v4: transfer messages flow on this connection
    bool transferOnly = false;                       // v4: dedicated transfer connection (no windows, frames, input)
    bool greeted = true;                             // false while on probation (all controller slots taken)
    std::uint64_t probationUntil = 0;
    ClientIdentity ident;               // v3 only
    std::uint32_t statsIntervalMs = 0;  // v3 stats subscription (0 = none)
    std::uint64_t statsDue = 0;
    CpuSample cpuPrev;
    std::uint64_t syncSent = 0, syncAcked = 0;  // frame-channel flow control (protocol.h "sync")
    bool mayStream() const { return out >= 0 && frames && drained() && syncSent - syncAcked < kMaxUnackedSyncs; }

    bool connected() const { return out >= 0; }
    bool drained() const { return outOff >= outbuf.size(); }
    // False when the connection is dead.
    bool flush() {
        while (outOff < outbuf.size()) {
            const ssize_t n = ::write(out, outbuf.data() + outOff, outbuf.size() - outOff);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;
                return false;
            }
            outOff += static_cast<std::size_t>(n);
        }
        if (drained()) {
            outbuf.clear();
            outOff = 0;
        } else if (outOff > (1u << 20)) {
            outbuf.erase(0, outOff);
            outOff = 0;
        }
        return true;
    }
    bool send(const std::string& s) {
        if (out < 0)
            return false;
        if (outbuf.size() - outOff + s.size() > (96u << 20))
            return false;  // controller stopped reading: give up on it
        outbuf += s;
        return flush();
    }
    bool flushBlocking(int timeoutMs) {
        const std::uint64_t until = nowMs() + static_cast<std::uint64_t>(timeoutMs);
        while (!drained()) {
            if (!flush())
                return false;
            if (drained())
                break;
            const std::uint64_t now = nowMs();
            if (now >= until)
                return false;
            pollfd p{out, POLLOUT, 0};
            poll(&p, 1, static_cast<int>(until - now));
        }
        return true;
    }
};

// A v4 drop that waits: for its transfer to be staged (no lazy tree), or for the target window to come up.
struct PendingDrop {
    int client = 0;
    std::uint64_t req = 0;
    RemoteWindowId window = 0;
    Point point{};
    remotewm::transfer::TransferId transfer{};
    std::uint64_t startAt = 0;  // != 0: start the XDND drop at this time (after raising the window)
    std::uint64_t offerDeadline =
        0;  // != 0: the transfer's Offer has not arrived yet (it travels on another connection)
    std::vector<std::string> paths;
};

void setNonBlocking(int fd) {
    const int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0)
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

int usage() {
    std::fputs(
        "usage: remotewm-seamless-agent [--stdio | --listen-unix PATH | --listen-tcp PORT] [--once]\n"
        "  DISPLAY selects the X server. --listen-tcp binds 127.0.0.1 only; there is no authentication:\n"
        "  carry the stream over the RemoteWM companion channel or an SSH tunnel, never expose it on a network.\n"
        "  A controller that negotiates protocol v2 can receive per-window pixel streams (XComposite/XDamage)\n"
        "  and inject pointer/key input into windows (XTEST). Protocol v3 adds multi-client input with focus\n"
        "  attribution, window metadata and icons, maximise/resize, host statistics, and a catalogue of the\n"
        "  installed desktop entries that controllers can launch BY ID (never an arbitrary command).\n",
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
        if (a == "--stdio")
            transport = Transport::Stdio;
        else if (a == "--once")
            once = true;
        else if (a == "--listen-unix" && i + 1 < argc) {
            transport = Transport::Unix;
            unixPath = argv[++i];
        } else if (a == "--listen-tcp" && i + 1 < argc) {
            transport = Transport::Tcp;
            tcpPort = std::atoi(argv[++i]);
            if (tcpPort <= 0 || tcpPort > 65535)
                return usage();
        } else
            return usage();
    }
    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = onTerminate;  // no SA_RESTART: poll() returns and held keys are released before exiting
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);

    X x;
    if (!connectX(x)) {
        std::fputs("remotewm-seamless-agent: cannot connect to X display\n", stderr);
        return 1;
    }
    Capture capture(x);
    Input input(x);
    if (!capture.available())
        std::fprintf(stderr, "remotewm-seamless-agent: per-window capture unavailable: %s\n",
                     capture.unavailableReason().c_str());
    if (!input.available())
        std::fputs("remotewm-seamless-agent: input injection unavailable: no XTEST extension\n", stderr);
    TransferHub hub(std::getenv("REMOTEWM_AGENT_STAGING_DIR") ? std::getenv("REMOTEWM_AGENT_STAGING_DIR") : "");
    if (!hub.available())
        std::fprintf(stderr, "remotewm-seamless-agent: file transfers unavailable: %s\n",
                     hub.unavailableReason().c_str());
    Dnd dnd(x, [&input] { input.releaseHeldButtons(); });
    for (xcb_window_t w : dnd.windows())
        x.internal.insert(w);

    int listener = -1;
    std::vector<std::unique_ptr<Client>> clients;  // oldest first
    int nextClientId = 1;
    int inputOwner = 0;  // Client::id of the v2 controller that may inject input (0 = nobody); v3 controllers all may
    std::vector<PendingDrop> pendingDrops;
    remotewm::transfer::TransferId dragOutTransfer{};  // the drag-out the agent's catch window holds (null = none)
    if (transport == Transport::Stdio) {
        // The one stdio controller joins `clients` after it has been greeted (below).
    } else if (transport == Transport::Unix) {
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (unixPath.size() >= sizeof addr.sun_path)
            return usage();
        std::memcpy(addr.sun_path, unixPath.c_str(), unixPath.size());
        ::unlink(unixPath.c_str());
        listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        const mode_t old = ::umask(0177);  // socket is owner-only
        const int rc = ::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
        ::umask(old);
        if (listener < 0 || rc != 0 || ::listen(listener, 8) != 0) {
            std::perror("remotewm-seamless-agent: unix listen");
            return 1;
        }
    } else {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<std::uint16_t>(tcpPort));
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // loopback only, by design not configurable
        listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        const int one = 1;
        ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (listener < 0 || ::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
            ::listen(listener, 8) != 0) {
            std::perror("remotewm-seamless-agent: tcp listen");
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

    Icons icons;
    AppCatalogue catalogue;
    // v3 focus attribution. focusClient: per window, the client that last focused it. cause: the most recent
    // focus-changing request, matched against the next focus change the X server reports.
    std::map<RemoteWindowId, std::string> focusClient;
    struct {
        RemoteWindowId window = 0;
        std::string client;
        std::uint64_t at = 0;
    } cause;
    RemoteWindowId focusedWindow = 0;
    std::string focusedBy;
    // Windows the agent maximised itself (no / unsuitable WM maximisation): the size to go back to, the size
    // asked for, and the size the window settled at (the state ends when its size changes by other means).
    struct AgentMax {
        Size restore;
        Size target;
        Size applied;
        std::uint64_t at = 0;
    };
    std::map<RemoteWindowId, AgentMax> agentMax;
    std::uint64_t recheckAt = 0;  // a model refresh is wanted at this time (0 = none)

    // One line per wire version, encoded at most once each.
    auto broadcastVersioned = [&](const std::function<std::string(int)>& make, bool v3Only = false) {
        std::string v2line, v3line;
        for (auto& c : clients) {
            if (c->dead || !c->greeted || c->transferOnly || (v3Only && c->version < 3))
                continue;
            std::string& line = c->version >= 3 ? v3line : v2line;
            if (line.empty())
                line = make(c->version >= 3 ? 3 : 2);
            if (!line.empty() && !c->send(line))
                c->dead = true;
        }
    };
    auto broadcastFocusOwner = [&]() {
        broadcastVersioned([&](int) { return encode(FocusOwner{focusedWindow, focusedBy}); }, true);
    };
    auto sendPresence = [&]() {
        for (auto& to : clients) {
            if (to->dead || to->version < 3 || to->transferOnly)
                continue;
            Presence p;
            for (auto& c : clients)
                if (!c->dead && c->version >= 3 && !c->transferOnly)
                    p.clients.push_back(
                        ClientInfo{c->ident.id, c->ident.name, c->ident.color, c->input, c.get() == to.get()});
            if (!to->send(encode(p)))
                to->dead = true;
        }
    };
    // Re-reads the desktop and tells every connected controller what changed (one shared model, so a new
    // controller's snapshot and the others' diffs describe the same state).
    auto refreshModel = [&]() {
        DesktopSnapshot s = collect(x, icons, catalogue);
        desktopW = std::max(1, s.desktopWidth);
        desktopH = std::max(1, s.desktopHeight);
        const std::uint64_t now = nowMs();
        // Focus: who caused the window that is active now to be active?
        RemoteWindowId active = 0;
        for (const auto& w : s.windows)
            if (w.state.focused)
                active = w.id;
        bool focusChanged = false;
        if (active != focusedWindow) {
            focusedBy =
                active != 0 && cause.window == active && now - cause.at <= kFocusCauseMs ? cause.client : std::string();
            focusedWindow = active;
            if (active != 0) {
                if (focusedBy.empty())
                    focusClient.erase(active);
                else
                    focusClient[active] = focusedBy;
            }
            focusChanged = true;
        }
        std::map<RemoteWindowId, RemoteWindow> next;
        for (auto& w : s.windows) {
            if (auto f = focusClient.find(w.id); f != focusClient.end())
                w.focusClient = f->second;
            if (auto m = agentMax.find(w.id); m != agentMax.end()) {
                const Size size{w.rect.w, w.rect.h};
                AgentMax& am = m->second;
                if (am.applied.empty()) {  // settling: until the asked size shows up (or the WM had a second to decide
                                           // otherwise)
                    if (size == am.target || now >= am.at + 1000)
                        am.applied = size;
                    else
                        recheckAt = am.at + 1000;
                }
                if (!am.applied.empty() && size != am.applied)
                    agentMax.erase(m);  // resized by other means
                else
                    w.state.maximised = true;
            }
            next[w.id] = w;
        }
        for (auto it = focusClient.begin(); it != focusClient.end();)
            it = next.contains(it->first) ? std::next(it) : focusClient.erase(it);
        for (auto it = agentMax.begin(); it != agentMax.end();)
            it = next.contains(it->first) ? std::next(it) : agentMax.erase(it);
        for (const auto& [id, w] : known)
            if (!next.contains(id)) {
                const std::string line = encode(WindowRemoved{++seq, id});
                broadcastVersioned([&](int) { return line; });
            }
        for (const auto& w : s.windows) {  // bottom-to-top
            auto it = known.find(w.id);
            if (it == known.end()) {
                const std::uint64_t n = ++seq;
                broadcastVersioned([&](int version) { return encode(WindowAdded{n, w}, version); });
            } else if (!(it->second == w)) {
                const std::uint64_t n = ++seq;
                // A change that only v3 can express (metadata, focus_client) is not sent to v1/v2 controllers.
                const bool v2Visible = encode(WindowChanged{0, it->second}, 2) != encode(WindowChanged{0, w}, 2);
                broadcastVersioned([&](int version) { return encode(WindowChanged{n, w}, version); }, !v2Visible);
            }
        }
        known = std::move(next);
        current = std::move(s);
        icons.forget(known);
        if (focusChanged)
            broadcastFocusOwner();
        capture.sync(known);  // after the JSON: a window is always announced before its first frame
        input.focusCheck();   // keys held for a window that lost the focus are released
    };
    auto sendSnapshot = [&](Client& c) -> bool {
        current.seq = ++seq;
        return c.send(encode(current, c.version >= 3 ? 3 : 2));
    };
    // A request of `client` that focuses `window` (focus, pointer button-down, key-down) went through.
    auto noteFocusIntent = [&](const Client& client, RemoteWindowId window) {
        const std::string& who = client.ident.id;  // "" for v1/v2 controllers
        cause.window = window;
        cause.client = who;
        cause.at = nowMs();
        if (focusedWindow != window)
            return;  // the change itself is picked up by the next model refresh
        if (focusedBy == who)
            return;
        // The window already has the focus: it changes hands.
        focusedBy = who;
        if (who.empty())
            focusClient.erase(window);
        else
            focusClient[window] = who;
        broadcastFocusOwner();
        if (!dirty) {
            dirty = true;
            dirtySince = nowMs();
        }  // window_changed with the new focus_client
    };
    // hello + snapshot for a connection that is not in `clients` yet (so it gets no diffs before its snapshot).
    auto greet = [&](Client& c) -> bool {
        refreshModel();
        return c.send(encode(makeHello(x, current, capture, input, hub))) && sendSnapshot(c);
    };
    auto flushInputLog = [&](std::uint64_t now) {
        if (loggedPointer + loggedKeys + loggedRefused == 0 || now < logSince + 1000)
            return;
        std::fprintf(
            stderr,
            "remotewm-seamless-agent: input injected: window=0x%llx pointer_events=%u key_events=%u refused=%u\n",
            static_cast<unsigned long long>(loggedWindow), loggedPointer, loggedKeys, loggedRefused);
        loggedPointer = loggedKeys = loggedRefused = 0;
    };
    // Removes dead connections: their streams end, and what the input owner held down is released. Input then
    // passes to the oldest observer that asked for it. Returns false when the agent should exit (stdio).
    auto reap = [&]() -> bool {
        bool presenceChanged = false, focusGone = false, removed = false;
        for (bool again = true; again;) {
            again = false;
            for (auto it = clients.begin(); it != clients.end();) {
                Client& c = **it;
                if (!c.dead) {
                    ++it;
                    continue;
                }
                capture.removeConsumer(c.id);
                input.clientGone(c.id);  // whatever it held down is released
                hub.clientGone(c.id);    // its transfers wait for a new transfer connection
                std::erase_if(pendingDrops, [&](const PendingDrop& d) { return d.client == c.id; });
                if (inputOwner == c.id)
                    inputOwner = 0;
                if (c.version >= 3 && !c.transferOnly && c.greeted) {
                    // Its focus attributions end unless another connection of the same client remains.
                    const bool stillHere = std::any_of(clients.begin(), clients.end(), [&](const auto& o) {
                        return o.get() != &c && !o->dead && o->version >= 3 && o->ident.id == c.ident.id;
                    });
                    if (!stillHere) {
                        std::erase_if(focusClient, [&](const auto& e) { return e.second == c.ident.id; });
                        if (cause.client == c.ident.id)
                            cause = {};
                        if (focusedBy == c.ident.id) {
                            focusedBy.clear();
                            focusGone = true;
                        }
                        if (!dirty) {
                            dirty = true;
                            dirtySince = nowMs();
                        }
                    }
                    presenceChanged = true;
                }
                if (transport != Transport::Stdio && c.in >= 0)
                    ::close(c.in);
                std::fprintf(stderr, "remotewm-seamless-agent: %s #%d disconnected (%zu left)\n",
                             c.transferOnly ? "transfer connection" : "controller", c.id, clients.size() - 1);
                it = clients.erase(it);
                removed = true;
            }
            if (presenceChanged) {
                presenceChanged = false;
                sendPresence();
                again = true;
            }
            if (focusGone) {
                focusGone = false;
                broadcastFocusOwner();
                again = true;
            }
            // Nobody is left who could type: also give back the temporary key mappings.
            if (removed && std::none_of(clients.begin(), clients.end(), [](const auto& c) { return c->input; }))
                input.releaseAll();
            removed = false;
            if (inputOwner == 0)
                for (auto& c : clients) {
                    if (c->dead || !c->wantsInput)
                        continue;
                    c->wantsInput = false;
                    c->input = true;
                    inputOwner = c->id;
                    std::fprintf(stderr, "remotewm-seamless-agent: controller #%d now owns input\n", c->id);
                    if (!c->send(encode(InputOwner{true, {}}))) {
                        c->dead = true;
                        again = true;
                    }
                    break;
                }
        }
        return transport != Transport::Stdio || !clients.empty();
    };
    // Returns the error token ("" = ok) of one v2 request.
    auto executeV2 = [&](Client& client, const Request& r) -> std::string {
        if (r.kind == Request::Kind::Hello) {
            if (client.v2)
                return "already_negotiated";
            if (r.hello.version < 2)
                return "unsupported_version";
            client.v2 = true;
            client.version = std::min(r.hello.version, kProtocolVersionMax);
            if (client.version >= 3)
                client.ident = r.hello.client;  // validated by the parser
            HelloAck ack;
            ack.req = r.req;
            ack.version = client.version;
            if (client.version >= 4 && r.hello.transferOnly) {
                // Dedicated transfer connection: no windows, frames, input, presence. Leaves the controller slot free.
                client.transferOnly = true;
                client.transfer = ack.transfer = hub.available();
                ack.lazy = hub.lazyAvailable();
                if (!hub.available())
                    ack.reason = hub.unavailableReason();
                std::fprintf(stderr, "remotewm-seamless-agent: #%d is a transfer connection (%s)\n", client.id,
                             ack.transfer ? "ok" : "unavailable");
                if (client.transfer)
                    client.framer.enableBinary();
                return client.send(encode(ack)) ? "-" : "io";
            }
            if (client.version >= 4 && r.hello.transfer && hub.available()) {
                client.transfer = ack.transfer = true;
                ack.lazy = hub.lazyAvailable();
                client.framer.enableBinary();  // transfer messages may follow the hello line
            }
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
                if (client.version >= 3) {  // v3: every client injects; serialised and attributed
                    ack.input = client.input = true;
                } else if (inputOwner == 0 || inputOwner == client.id) {
                    inputOwner = client.id;
                    ack.input = client.input = true;
                } else {  // observer: streams and window requests work, typing/clicking is the owner's
                    client.wantsInput = true;
                    ack.reason +=
                        std::string(ack.reason.empty() ? "" : "; ") +
                        "input is owned by another controller; this connection observes until that one disconnects";
                }
            }
            std::fprintf(stderr, "remotewm-seamless-agent: controller #%d hello v%d: frames=%s (%s%s) input=%s\n",
                         client.id, r.hello.version, ack.frames ? "on" : "off", toString(ack.encoding),
                         capture.usesShm() ? ", shm" : ", getimage",
                         ack.input           ? "on"
                         : client.wantsInput ? "observer"
                                             : "off");
            if (!client.send(encode(ack)))
                return "io";
            if (ack.frames) {  // binary messages may follow the ack from here on; every window starts with a keyframe
                capture.addConsumer(client.id, ack.encoding);
                capture.sync(known);
            }
            if (client.version >= 3) {
                // Who is here, the windows once more with their v3 metadata, and who holds the focus.
                catalogue.refresh();  // desktop_file matching
                sendPresence();
                refreshModel();
                if (!sendSnapshot(client) || !client.send(encode(FocusOwner{focusedWindow, focusedBy})))
                    return "io";
            }
            return "-";  // already answered with hello_ack
        }
        if (!client.v2)
            return "hello_required";
        if (r.kind == Request::Kind::SyncAck) {
            if (r.req > client.syncAcked && r.req <= client.syncSent)
                client.syncAcked = r.req;
            return "-";
        }
        auto it = known.find(r.window);
        if (r.kind == Request::Kind::SetTier || r.kind == Request::Kind::Refresh) {
            if (!client.frames)
                return "unsupported";
            if (it == known.end())
                return "not_found";
            const bool ok = r.kind == Request::Kind::SetTier ? capture.setTier(client.id, r.window, r.tier)
                                                             : capture.refresh(client.id, r.window);
            return ok ? "" : "not_streamed";
        }
        if (!client.input)
            return client.wantsInput ? "not_input_owner" : "unsupported";
        if (it == known.end())
            return "not_found";
        if (!it->second.state.mapped || it->second.state.minimised)
            return "not_viewable";
        const std::uint64_t now = nowMs();
        if (loggedPointer + loggedKeys + loggedRefused == 0)
            logSince = now;
        loggedWindow = r.window;
        const std::string err = r.kind == Request::Kind::Pointer
                                    ? input.pointer(client.id, it->second, r.pointer, desktopW, desktopH)
                                    : input.key(client.id, it->second, r.key);
        // A click or a key press gives the window the remote focus (input.cpp): attribute it to this client.
        if (err.empty() && !it->second.state.overrideRedirect &&
            (r.kind == Request::Kind::Key ? r.key.down : r.pointer.action == PointerInput::Action::ButtonDown))
            noteFocusIntent(client, r.window);
        if (!err.empty())
            ++loggedRefused;
        else if (r.kind == Request::Kind::Pointer)
            ++loggedPointer;
        else
            ++loggedKeys;
        return err;
    };
    auto sendStats = [&](Client& c) -> bool {
        HostStats st = readHostStats();
        const CpuSample cpu = readCpuSample();
        st.cpuPercent = cpuPercent(c.cpuPrev, cpu);
        c.cpuPrev = cpu;
        st.windows = static_cast<std::uint32_t>(std::count_if(known.begin(), known.end(), [](const auto& e) {
            return !e.second.state.overrideRedirect && (e.second.state.mapped || e.second.state.minimised);
        }));
        return c.send(encode(st));
    };
    // Launches whose exec has not been confirmed yet. Their report pipes are part of the poll set.
    struct PendingLaunch {
        int client;
        std::uint64_t req;
        int fd;
        std::uint64_t deadline;
        std::string app;
    };
    std::vector<PendingLaunch> launches;
    auto settleLaunches = [&]() {
        const std::uint64_t now = nowMs();
        for (auto it = launches.begin(); it != launches.end();) {
            int outcome = AppCatalogue::launchOutcome(it->fd);
            if (outcome < 0 && now >= it->deadline)
                outcome = 1;  // forked and still not exec'd: do not hold the answer
            if (outcome < 0) {
                ++it;
                continue;
            }
            ::close(it->fd);
            std::fprintf(stderr, "remotewm-seamless-agent: controller #%d launch app=%s: %s\n", it->client,
                         it->app.c_str(), outcome ? "started" : "exec_failed");
            for (auto& c : clients)
                if (c->id == it->client && !c->dead &&
                    !c->send(encode(RequestResult{it->req, outcome != 0, outcome ? "" : "exec_failed"})))
                    c->dead = true;
            it = launches.erase(it);
        }
    };
    // Returns the error token ("" = ok, "-" = already answered or answered later, "io" = connection dead) of one
    // v3 request.
    auto executeV3 = [&](Client& client, const Request& r) -> std::string {
        if (!client.v2)
            return "hello_required";
        if (client.version < 3)
            return "unsupported_version";
        switch (r.kind) {
            case Request::Kind::ListApps: {
                catalogue.refresh();
                for (AppList page : catalogue.pages()) {
                    page.req = r.req;
                    if (!client.send(encode(page)))
                        return "io";
                }
                return {};
            }
            case Request::Kind::Launch: {
                catalogue.refresh();
                if (launches.size() >= 32)
                    return "exec_failed";  // far more starts in flight than anybody clicks
                int fd = -1;
                const std::string err = catalogue.launch(r.app, &fd, r.appearance);
                // The id only: it names an installed desktop entry; what that entry executes is never logged.
                if (!err.empty()) {
                    std::fprintf(stderr, "remotewm-seamless-agent: controller #%d launch app=%s: %s\n", client.id,
                                 catalogue.find(r.app) ? r.app.c_str() : "(unknown id)", err.c_str());
                    return err;
                }
                // The result is sent when the exec is known to have happened (settleLaunches): the loop goes on.
                launches.push_back({client.id, r.req, fd, nowMs() + 2000, r.app});
                return "-";
            }
            case Request::Kind::SubscribeStats:
                client.statsIntervalMs = r.intervalMs;
                if (r.intervalMs == 0)
                    return {};
                client.cpuPrev = readCpuSample();
                client.statsDue = nowMs() + r.intervalMs;
                return sendStats(client) ? "" : "io";
            default:
                break;
        }
        auto it = known.find(r.window);
        if (it == known.end())
            return "not_found";
        const RemoteWindow& w = it->second;
        if (w.state.overrideRedirect)
            return "unmanaged_window";
        const auto win = static_cast<xcb_window_t>(r.window);
        const Size size{w.rect.w, w.rect.h};
        const bool wmMaximised = w.state.maximised && !agentMax.contains(r.window);
        auto touch = [&] {
            xcb_flush(x.c);
            if (!dirty) {
                dirty = true;
                dirtySince = nowMs();
            }
        };
        switch (r.kind) {
            case Request::Kind::GetIcon: {
                auto icon = icons.fetch(x, win);
                if (!icon)
                    return "no_icon";
                icon->req = r.req;
                return client.send(encode(*icon)) ? "" : "io";
            }
            case Request::Kind::Maximise: {
                const Rect area = workArea(x, desktopW, desktopH);
                // What the window can be at most here: the endpoint's work area less the WM frame.
                const Size room{std::max(1, area.w - w.frame.left - w.frame.right),
                                std::max(1, area.h - w.frame.top - w.frame.bottom)};
                const bool given = r.rect.w > 0 && r.rect.h > 0;
                if (wmMaximises(x) && (!given || (room.w <= r.rect.w && room.h <= r.rect.h))) {
                    // The WM's own maximisation fits the client's work area: shared, native state.
                    agentMax.erase(r.window);
                    setWmState(x, win, true, "_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_MAXIMIZED_HORZ");
                } else {
                    const Size target = constrainSize(w.hints, Size{given ? std::min(r.rect.w, room.w) : room.w,
                                                                    given ? std::min(r.rect.h, room.h) : room.h});
                    if (wmMaximised)
                        setWmState(x, win, false, "_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_MAXIMIZED_HORZ");
                    AgentMax am;
                    if (auto old = agentMax.find(r.window); old != agentMax.end())
                        am.restore = old->second.restore;  // re-maximise for another work area
                    else if (!wmMaximised)
                        am.restore = size;  // (a WM-maximised window goes back to the WM's own saved size)
                    am.target = target;
                    am.applied = target == size && !wmMaximised ? size : Size{};
                    am.at = nowMs();
                    agentMax[r.window] = am;
                    // At the work area's origin, so that every part of it can be reached by the pointer.
                    resizeWindow(x, w, target, Point{area.x + w.frame.left, area.y + w.frame.top});
                    recheckAt = am.at + 1000;
                }
                touch();
                return {};
            }
            case Request::Kind::Restore:
                if (auto m = agentMax.find(r.window); m != agentMax.end()) {
                    const Size back = m->second.restore;
                    agentMax.erase(m);
                    if (!back.empty())
                        resizeWindow(x, w, constrainSize(w.hints, back), std::nullopt);
                } else if (wmMaximised) {
                    setWmState(x, win, false, "_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_MAXIMIZED_HORZ");
                }
                touch();
                return {};
            case Request::Kind::Fullscreen:
            case Request::Kind::Unfullscreen:
                if (!x.supports("_NET_WM_STATE") || !x.supports("_NET_WM_STATE_FULLSCREEN"))
                    return "unsupported";
                setWmState(x, win, r.kind == Request::Kind::Fullscreen, "_NET_WM_STATE_FULLSCREEN");
                touch();
                return {};
            case Request::Kind::Resize: {
                const Size target = constrainSize(w.hints, Size{r.rect.w, r.rect.h});
                if (wmMaximised)
                    setWmState(x, win, false, "_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_MAXIMIZED_HORZ");
                agentMax.erase(r.window);
                // Size only. The one exception: a window that would hang off the desktop is pulled back in,
                // because the X pointer cannot reach what is off-screen.
                const Rect frame{w.rect.x - w.frame.left, w.rect.y - w.frame.top,
                                 target.w + w.frame.left + w.frame.right, target.h + w.frame.top + w.frame.bottom};
                const std::int32_t fx = std::max(0, std::min(frame.x, desktopW - frame.w)),
                                   fy = std::max(0, std::min(frame.y, desktopH - frame.h));
                std::optional<Point> position;
                if (fx != frame.x || fy != frame.y)
                    position = Point{fx + w.frame.left, fy + w.frame.top};
                resizeWindow(x, w, target, position);
                touch();
                return {};
            }
            default:
                break;
        }
        return "bad_request";
    };
    // --- protocol v4 (ADR 0012) ---------------------------------------------------------------------------------
    auto answer = [&](int clientId, std::uint64_t req, const std::string& err) {
        for (auto& c : clients)
            if (c->id == clientId && !c->dead && !c->send(encode(RequestResult{req, err.empty(), err})))
                c->dead = true;
    };
    // Starts the XDND drop of `d` now (the window was raised, the paths are known).
    auto startDrop = [&](PendingDrop d) {
        auto it = known.find(d.window);
        if (it == known.end()) {
            answer(d.client, d.req, "not_found");
            return;
        }
        const RemoteWindow& w = it->second;
        const int rx = w.rect.x + d.point.x, ry = w.rect.y + d.point.y;
        const int client = d.client;
        const std::uint64_t req = d.req;
        const std::string id = d.transfer.str();
        const std::size_t count = d.paths.size();
        const std::string err =
            dnd.startDrop(rx, ry, std::move(d.paths), [&, client, req, id, count](const std::string& e) {
                std::fprintf(stderr, "remotewm-seamless-agent: controller #%d drop of %s (%zu items): %s\n", client,
                             id.c_str(), count, e.empty() ? "delivered" : e.c_str());
                answer(client, req, e);
            });
        if (!err.empty())
            answer(client, req, err);
    };
    // Paths are known: raise the window first when something else covers the drop point, then start.
    auto prepareDrop = [&](PendingDrop d) {
        auto it = known.find(d.window);
        if (it == known.end()) {
            answer(d.client, d.req, "not_found");
            return;
        }
        const RemoteWindow& w = it->second;
        const auto win = static_cast<xcb_window_t>(w.id);
        const int rx = w.rect.x + d.point.x, ry = w.rect.y + d.point.y;
        auto under = own(xcb_translate_coordinates_reply(
            x.c,
            xcb_translate_coordinates(x.c, x.root, x.root, static_cast<std::int16_t>(rx),
                                      static_cast<std::int16_t>(ry)),
            nullptr));
        const xcb_window_t top = x.topLevelOf(win);
        if (!w.state.overrideRedirect && under && under->child != top) {
            x.raise(win);
            xcb_flush(x.c);
            d.startAt = nowMs() + 150;
            pendingDrops.push_back(std::move(d));
            return;
        }
        startDrop(std::move(d));
    };
    hub.onIncomingFinished([&](const remotewm::transfer::TransferId& id, bool ok) {
        std::vector<PendingDrop> ready;
        for (auto it = pendingDrops.begin(); it != pendingDrops.end();) {
            if (it->transfer == id && it->paths.empty() && it->startAt == 0 && it->offerDeadline == 0) {
                ready.push_back(std::move(*it));
                it = pendingDrops.erase(it);
            } else
                ++it;
        }
        for (auto& d : ready) {
            if (!ok) {
                answer(d.client, d.req, "transfer_failed");
                continue;
            }
            std::string err;
            d.paths = hub.dropPaths(id, err);
            if (d.paths.empty())
                answer(d.client, d.req, err.empty() ? "transfer_failed" : err);
            else
                prepareDrop(std::move(d));
        }
    });
    auto executeV4 = [&](Client& client, const Request& r) -> std::string {
        if (!client.v2)
            return "hello_required";
        if (client.version < 4 || client.transferOnly)
            return "unsupported_version";
        if (!hub.available() || !input.available())
            return "unsupported";
        if (r.kind == Request::Kind::DragOutEnd) {
            auto id = remotewm::transfer::TransferId::parse(r.transfer);
            if (!id || *id != dragOutTransfer)
                return "unknown_transfer";
            dragOutTransfer = {};
            const int cid = client.id;
            const std::uint64_t req = r.req;
            const std::string err =
                dnd.endCatch(r.dropped, [&, cid, req](const std::string& e) { answer(cid, req, e); });
            return err.empty() ? "-" : err;
        }
        auto it = known.find(r.window);
        if (it == known.end())
            return "not_found";
        const RemoteWindow& w = it->second;
        if (!w.state.mapped || w.state.minimised)
            return "not_viewable";
        if (r.kind == Request::Kind::Drop) {
            auto id = remotewm::transfer::TransferId::parse(r.transfer);
            if (!id)
                return "unknown_transfer";
            if (r.point.x < 0 || r.point.y < 0 || r.point.x >= w.rect.w || r.point.y >= w.rect.h)
                return "out_of_bounds";
            if (dnd.busy())
                return "busy";
            PendingDrop d{client.id, r.req, r.window, r.point, *id, 0, 0, {}};
            std::string err;
            d.paths = hub.dropPaths(*id, err);
            if (d.paths.empty() && err == "unknown_transfer") {
                // The Offer travels on the transfer connection and may arrive after this request: wait for it.
                d.offerDeadline = nowMs() + 5000;
                pendingDrops.push_back(std::move(d));
                return "-";
            }
            if (d.paths.empty()) {
                if (err != "not_staged")
                    return err.empty() ? "unknown_transfer" : err;
                // No lazy tree: the drop happens once the transfer is staged ("drops when ready").
                std::fprintf(stderr, "remotewm-seamless-agent: controller #%d drop of %s waits until staged\n",
                             client.id, id->str().c_str());
                pendingDrops.push_back(std::move(d));
                return "-";
            }
            prepareDrop(std::move(d));
            return "-";
        }
        // DragOut: the catch window goes where the remote pointer is (clamped to the desktop).
        if (dnd.busy())
            return "busy";
        const int rx = std::clamp(w.rect.x + r.point.x, 0, desktopW - 1),
                  ry = std::clamp(w.rect.y + r.point.y, 0, desktopH - 1);
        const int cid = client.id;
        const std::uint64_t req = r.req;
        const std::string err =
            dnd.startCatch(rx, ry, [&, cid, req](const std::string& e, std::vector<std::string> paths) {
                if (!e.empty()) {
                    answer(cid, req, e);
                    return;
                }
                auto built = remotewm::transfer::buildManifest(paths);
                if (!built) {
                    answer(cid, req,
                           built.error().code == remotewm::ErrorCode::ResourceExhausted ? "too_large" : "not_files");
                    return;
                }
                if (built->manifest.entries.empty()) {
                    answer(cid, req, "not_files");
                    return;
                }
                auto source =
                    remotewm::transfer::FdFileSource::openAll(*built);  // descriptors opened now, at drag time
                if (!source) {
                    answer(cid, req, "not_files");
                    return;
                }
                const std::uint64_t files = built->manifest.fileCount(), bytes = built->manifest.totalBytes();
                const std::size_t skipped = built->skipped.size();
                dragOutTransfer = hub.addOutgoing(std::move(*built), *source);
                std::fprintf(
                    stderr,
                    "remotewm-seamless-agent: controller #%d drag-out %s: %llu files, %llu bytes (%zu skipped)\n", cid,
                    dragOutTransfer.str().c_str(), static_cast<unsigned long long>(files),
                    static_cast<unsigned long long>(bytes), skipped);
                for (auto& c : clients)
                    if (c->id == cid && !c->dead &&
                        !c->send(encode(DragSource{req, dragOutTransfer.str(), files, bytes})))
                        c->dead = true;
                answer(cid, req, {});
            });
        return err.empty() ? "-" : err;
    };
    // Explicit refusal instead of leaving a connection unanswered.
    auto refuseBusy = [&](Client& c) {
        Hello h;
        h.agent = kAgentName;
        h.maxVersion = kProtocolVersionMax;
        h.desktopWidth = desktopW;
        h.desktopHeight = desktopH;
        h.error = "busy";
        h.reason = "too many controllers are connected to this agent (limit " + std::to_string(kMaxControllers) + ")";
        c.send(encode(h));
        c.flushBlocking(200);
        std::fputs("remotewm-seamless-agent: refused a controller: all controller slots are taken\n", stderr);
    };
    auto drainX = [&]() {
        while (xcb_generic_event_t* raw = xcb_poll_for_event(x.c)) {
            auto ev = own(raw);
            const int type = ev->response_type & 0x7f;
            if (type == 0)
                continue;  // error for a window that vanished: ignore
            if (type == XCB_MOTION_NOTIFY)
                continue;
            if (dnd.handleEvent(ev.get()))
                continue;  // XDND client messages and selections
            if (type == XCB_MAPPING_NOTIFY) {
                input.mappingChanged();
                continue;
            }
            if (type == XCB_PROPERTY_NOTIFY) {
                const auto* pn = reinterpret_cast<const xcb_property_notify_event_t*>(ev.get());
                if (pn->atom == x.atom("_NET_WM_ICON"))
                    icons.propertyChanged(pn->window);  // new serial on the next refresh
            }
            if (capture.handleEvent(ev.get()))
                continue;  // damage / cursor: pixels changed, the window list did not
            if (!dirty) {
                dirty = true;
                dirtySince = nowMs();
            }
        }
    };
    auto serve = [&](Client& client) {
        char buf[4096];
        const ssize_t got = ::read(client.in, buf, sizeof buf);
        bool drop = got <= 0 && !(got < 0 && (errno == EINTR || errno == EAGAIN));
        if (got > 0 && !client.framer.feed(std::string_view(buf, static_cast<std::size_t>(got))))
            drop = true;
        while (!drop) {
            auto item = client.framer.next();
            if (!item) {
                drop = client.framer.failed();
                break;
            }
            if (auto* bin = std::get_if<BinaryMessage>(&*item)) {
                // Only reachable once this connection negotiated transfers (binary is off before that).
                if (!client.transfer || bin->type != static_cast<std::uint8_t>(BinaryType::Transfer)) {
                    drop = true;
                    break;
                }
                auto m = remotewm::transfer::decode(
                    std::span(reinterpret_cast<const std::uint8_t*>(bin->payload.data()), bin->payload.size()));
                if (!m) {
                    std::fprintf(stderr, "remotewm-seamless-agent: #%d sent a bad transfer message (%s)\n", client.id,
                                 m.error().message.c_str());
                    drop = true;
                    break;
                }
                hub.handle(client.id, *m);
                continue;
            }
            const std::string* line = &std::get<std::string>(*item);
            auto req = parseRequest(*line);
            if (!client.greeted) {
                // Probation (all controller slots were taken): only a dedicated transfer connection may stay.
                if (req && req->kind == Request::Kind::Hello && req->hello.version >= 4 && req->hello.transferOnly) {
                    client.greeted = true;
                    if (!client.send(encode(makeHello(x, current, capture, input, hub)))) {
                        drop = true;
                        break;
                    }
                } else {
                    refuseBusy(client);
                    drop = true;
                    break;
                }
            }
            if (!req) {
                // Malformed input from the controller side: answer, and hang up if it keeps coming.
                if (++client.badRequests > 16 || !client.send(encode(RequestResult{0, false, "bad_request"})))
                    drop = true;
                continue;
            }
            std::string err;
            if (client.transferOnly && req->kind != Request::Kind::Hello) {
                if (!client.send(encode(RequestResult{req->req, false, "unsupported"})))
                    drop = true;
                continue;
            }
            switch (req->kind) {
                case Request::Kind::Snapshot:
                    refreshModel();
                    if (!sendSnapshot(client))
                        drop = true;
                    break;
                case Request::Kind::Hello:
                case Request::Kind::SetTier:
                case Request::Kind::Refresh:
                case Request::Kind::Pointer:
                case Request::Kind::Key:
                case Request::Kind::SyncAck:
                    err = executeV2(client, *req);
                    break;
                case Request::Kind::Maximise:
                case Request::Kind::Restore:
                case Request::Kind::Fullscreen:
                case Request::Kind::Unfullscreen:
                case Request::Kind::Resize:
                case Request::Kind::GetIcon:
                case Request::Kind::ListApps:
                case Request::Kind::Launch:
                case Request::Kind::SubscribeStats:
                    err = executeV3(client, *req);
                    break;
                case Request::Kind::Drop:
                case Request::Kind::DragOut:
                case Request::Kind::DragOutEnd:
                    err = executeV4(client, *req);
                    break;
                default:
                    err = execute(x, *req, known);
                    if (err.empty() && req->kind == Request::Kind::Focus)
                        noteFocusIntent(client, req->window);
                    // A resize through the v2 request ends an agent-side maximised state as well.
                    if (err.empty() && req->kind == Request::Kind::MoveResize)
                        agentMax.erase(req->window);
                    break;
            }
            if (err == "io") {
                drop = true;
                continue;
            }
            if (err == "-")
                continue;
            // "req":0 marks a request whose result nobody waits for (pointer moves): stay quiet unless it failed.
            const bool quiet = req->req == 0 && err.empty() &&
                               (req->kind == Request::Kind::Pointer || req->kind == Request::Kind::Key ||
                                req->kind == Request::Kind::Refresh);
            if (!quiet && !client.send(encode(RequestResult{req->req, err.empty(), err})))
                drop = true;
        }
        if (drop)
            client.dead = true;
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
        if (!greet(*c))
            return 0;  // hello is always the first line a controller sees
        if (once) {
            c->flushBlocking(5000);
            return 0;
        }
        clients.push_back(std::move(c));
    }

    std::vector<pollfd> fds;
    std::vector<int> readableIds;
    bool acceptable = false;
    for (;;) {
        if (gTerminate) {
            shutdownAll();
            return 0;
        }
        if (xcb_connection_has_error(x.c)) {
            std::fputs("remotewm-seamless-agent: X connection lost\n", stderr);
            return 1;
        }

        while (acceptable) {
            const int fd = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (fd < 0)
                break;
            {  // frames are written as one batch; never hold its tail back for Nagle (docs/performance/latency.md)
                const int one = 1;
                ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);  // fails harmlessly on AF_UNIX
            }
            auto c = std::make_unique<Client>();
            c->in = c->out = fd;
            const std::size_t controllers = static_cast<std::size_t>(
                std::count_if(clients.begin(), clients.end(), [](const auto& k) { return !k->transferOnly; }));
            if (clients.size() >= kMaxControllers + kMaxTransferConnections) {
                refuseBusy(*c);
                ::shutdown(fd, SHUT_WR);
                ::close(fd);
                continue;
            }
            if (controllers >= kMaxControllers) {
                // Every controller slot is taken. A protocol v4 transfer connection says so in its first line
                // (sent without waiting for our hello); anything else is refused with "busy" shortly.
                c->id = nextClientId++;
                c->greeted = false;
                c->probationUntil = nowMs() + 1000;
                clients.push_back(std::move(c));
                continue;
            }
            c->id = nextClientId++;
            if (!greet(*c)) {
                ::close(fd);
                continue;
            }
            if (once) {
                c->flushBlocking(5000);
                return 0;
            }
            std::fprintf(stderr, "remotewm-seamless-agent: controller #%d connected (%zu connected)\n", c->id,
                         clients.size() + 1);
            clients.push_back(std::move(c));
            dirty = false;
        }
        for (int id : readableIds)
            for (auto& c : clients)
                if (c->id == id && !c->dead) {
                    serve(*c);
                    break;
                }
        acceptable = false;
        readableIds.clear();
        if (!reap()) {
            shutdownAll();
            return 0;
        }

        drainX();
        if (capture.takeResyncRequest() && !dirty) {
            dirty = true;
            dirtySince = nowMs() - 30;
        }
        // Window-list changes are coalesced (30 ms) and sent as a diff.
        if (recheckAt != 0 && nowMs() >= recheckAt) {
            recheckAt = 0;
            if (!dirty) {
                dirty = true;
                dirtySince = nowMs() - 30;
            }
        }
        if (dirty && nowMs() >= dirtySince + 30) {
            dirty = false;
            if (!clients.empty())
                refreshModel();
        }
        // Host statistics for the v3 controllers that subscribed.
        for (auto& c : clients) {
            if (c->dead || c->statsIntervalMs == 0 || nowMs() < c->statsDue)
                continue;
            c->statsDue = nowMs() + c->statsIntervalMs;
            if (!sendStats(*c))
                c->dead = true;
        }
        // Frames: only while nothing is waiting to be written to that controller (back-pressure: latest
        // contents win). End to end, at most kMaxUnackedSyncs batches are in flight per controller.
        for (auto& c : clients) {
            if (c->dead || !c->mayStream())
                continue;
            std::string frames;
            capture.pump(c->id, nowMs(), frames, 4u << 20);
            if (!frames.empty())
                frames += encode(Sync{++c->syncSent});
            if (!frames.empty() && !c->send(frames))
                c->dead = true;
        }
        settleLaunches();
        // Probation that timed out: refused like before transfer connections existed.
        for (auto& c : clients)
            if (!c->dead && !c->greeted && nowMs() >= c->probationUntil) {
                refuseBusy(*c);
                c->dead = true;
            }
        // Transfers (v4). On a dedicated transfer connection up to ~1 MiB is queued at a time; on a main
        // connection (stdio controllers) a transfer message only goes out when nothing else is waiting, so
        // frames and control lines always go first.
        if (hub.available()) {
            hub.drainWake();
            for (auto& c : clients) {
                if (c->dead || !c->transfer)
                    continue;
                const std::size_t queued = c->outbuf.size() - c->outOff;
                if (c->transferOnly ? queued >= (1u << 20) : !c->drained())
                    continue;
                std::string out;
                hub.produce(c->id, out, c->transferOnly ? (1u << 20) - queued : (256u << 10));
                if (!out.empty() && !c->send(out))
                    c->dead = true;
            }
            hub.tick(nowMs());
        }
        dnd.tick(nowMs());
        for (auto it = pendingDrops.begin(); it != pendingDrops.end();) {
            if (it->offerDeadline != 0) {
                if (hub.incoming(it->transfer)) {
                    PendingDrop d = std::move(*it);
                    it = pendingDrops.erase(it);
                    d.offerDeadline = 0;
                    std::string err;
                    d.paths = hub.dropPaths(d.transfer, err);
                    if (!d.paths.empty())
                        prepareDrop(std::move(d));
                    else if (err == "not_staged")
                        pendingDrops.push_back(std::move(d));  // drops when staged
                    else
                        answer(d.client, d.req, err);
                    break;  // the vector changed
                }
                if (nowMs() >= it->offerDeadline) {
                    answer(it->client, it->req, "unknown_transfer");
                    it = pendingDrops.erase(it);
                    continue;
                }
                ++it;
                continue;
            }
            if (it->startAt != 0 && nowMs() >= it->startAt) {
                PendingDrop d = std::move(*it);
                it = pendingDrops.erase(it);
                d.startAt = 0;
                startDrop(std::move(d));
            } else {
                ++it;
            }
        }
        for (auto& c : clients)
            if (!c->dead && !c->flush())
                c->dead = true;
        if (!reap()) {
            shutdownAll();
            return 0;
        }
        flushInputLog(nowMs());
        input.idle(nowMs());
        drainX();  // events that arrived while we were waiting for replies above
        xcb_flush(x.c);

        fds.clear();
        fds.push_back({xcb_get_file_descriptor(x.c), POLLIN, 0});
        if (listener >= 0)
            fds.push_back({listener, POLLIN, 0});
        const std::size_t firstClient = fds.size();
        int timeout = 1000;  // also bounds how long an event buffered inside xcb can go unnoticed
        const std::uint64_t now = nowMs();
        for (auto& c : clients) {
            fds.push_back({c->in, POLLIN, 0});
            fds.push_back({c->out, static_cast<short>(c->drained() ? 0 : POLLOUT), 0});
            if (c->mayStream())
                if (const int t = capture.timeoutMs(c->id, now); t >= 0)
                    timeout = std::min(timeout, t);
            if (c->statsIntervalMs != 0)
                timeout = std::min(timeout, c->statsDue > now
                                                ? static_cast<int>(std::min<std::uint64_t>(c->statsDue - now, 1000))
                                                : 0);
        }
        if (recheckAt != 0)
            timeout = std::min(timeout,
                               recheckAt > now ? static_cast<int>(std::min<std::uint64_t>(recheckAt - now, 1000)) : 0);
        if (dirty) {
            const std::uint64_t due = dirtySince + 30;
            timeout = std::min(timeout, now >= due ? 0 : static_cast<int>(due - now));
        }
        if (const int t = input.timeoutMs(now); t >= 0)
            timeout = std::min(timeout, t);
        if (const int t = dnd.timeoutMs(now); t >= 0)
            timeout = std::min(timeout, t);
        for (const PendingDrop& d : pendingDrops)
            if (d.offerDeadline)
                timeout = std::min(timeout, 20);
        for (const PendingDrop& d : pendingDrops)
            if (d.startAt)
                timeout = std::min(
                    timeout, d.startAt > now ? static_cast<int>(std::min<std::uint64_t>(d.startAt - now, 1000)) : 0);
        for (const auto& c : clients)
            if (!c->greeted)
                timeout =
                    std::min(timeout, c->probationUntil > now
                                          ? static_cast<int>(std::min<std::uint64_t>(c->probationUntil - now, 1000))
                                          : 0);
        for (const auto& c : clients)  // more transfer data can go out as soon as the socket takes it
            if (c->transfer && c->drained() && hub.hasOutput(c->id))
                timeout = 0;
        if (hub.available())
            fds.push_back({hub.wakeFd(), POLLIN, 0});  // demand reads from lazy-tree readers
        for (const PendingLaunch& l : launches) {      // after the clients: their indices above stay valid
            fds.push_back({l.fd, POLLIN, 0});
            timeout = std::min(
                timeout, l.deadline > now ? static_cast<int>(std::min<std::uint64_t>(l.deadline - now, 1000)) : 0);
        }
        if (poll(fds.data(), fds.size(), timeout) < 0 && errno != EINTR)
            return 1;
        acceptable = listener >= 0 && (fds[1].revents & POLLIN);
        for (std::size_t i = 0; i < clients.size(); ++i)
            if (fds[firstClient + 2 * i].revents & (POLLIN | POLLHUP | POLLERR))
                readableIds.push_back(clients[i]->id);
    }
}
