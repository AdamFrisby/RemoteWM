// rws-seamless-agent — reports the X11 endpoint's window list to the RWS controller and executes polite
// window requests (ADR 0009, protocol in rws/seamless/protocol.h).
//
// SECURITY: this agent has no authentication of its own. It speaks over stdio (default; intended to be
// spawned through the authenticated companion channel or `ssh host rws-seamless-agent`), a 0600 unix socket,
// or a TCP socket bound to 127.0.0.1 ONLY (reach it through an SSH tunnel). It must never be exposed on a
// LAN: anyone who can talk to it can enumerate window titles and focus/close/move windows.
// It can never kill a client: only WM-mediated close (_NET_CLOSE_WINDOW / WM_DELETE_WINDOW) exists.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <xcb/xcb.h>
#ifdef RWS_HAVE_XCB_COMPOSITE
#include <xcb/composite.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "rws/seamless/protocol.h"

using namespace rws::seamless;

namespace {

template <typename T>
using Reply = std::unique_ptr<T, decltype(&std::free)>;
template <typename T>
Reply<T> own(T* p) { return Reply<T>(p, &std::free); }

std::uint64_t nowMs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct X {
    xcb_connection_t* c = nullptr;
    xcb_screen_t* screen = nullptr;
    xcb_window_t root = 0;
    std::map<std::string, xcb_atom_t> atoms;
    std::set<xcb_atom_t> supported;
    bool ewmhWm = false;
    std::set<xcb_window_t> selected;

    xcb_atom_t atom(const char* name) {
        auto it = atoms.find(name);
        if (it != atoms.end()) return it->second;
        auto r = own(xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, static_cast<std::uint16_t>(std::strlen(name)), name), nullptr));
        const xcb_atom_t a = r ? r->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
        atoms[name] = a;
        return a;
    }

    std::vector<std::uint32_t> prop32(xcb_window_t w, xcb_atom_t a, std::uint32_t maxItems) {
        std::vector<std::uint32_t> out;
        auto r = own(xcb_get_property_reply(c, xcb_get_property(c, 0, w, a, XCB_GET_PROPERTY_TYPE_ANY, 0, maxItems), nullptr));
        if (!r || r->format != 32) return out;
        const auto* d = static_cast<const std::uint32_t*>(xcb_get_property_value(r.get()));
        const std::size_t n = static_cast<std::size_t>(xcb_get_property_value_length(r.get())) / 4;
        out.assign(d, d + std::min<std::size_t>(n, maxItems));
        return out;
    }

    std::string propBytes(xcb_window_t w, xcb_atom_t a, std::uint32_t maxBytes) {
        auto r = own(xcb_get_property_reply(c, xcb_get_property(c, 0, w, a, XCB_GET_PROPERTY_TYPE_ANY, 0, maxBytes / 4), nullptr));
        if (!r || r->format != 8) return {};
        return std::string(static_cast<const char*>(xcb_get_property_value(r.get())),
                           static_cast<std::size_t>(xcb_get_property_value_length(r.get())));
    }

    bool supports(const char* name) { return supported.contains(atom(name)); }

    void clientMessage(xcb_window_t w, xcb_atom_t type, std::uint32_t d0, std::uint32_t d1 = 0, std::uint32_t d2 = 0,
                       std::uint32_t d3 = 0, std::uint32_t d4 = 0, bool toRoot = true) {
        xcb_client_message_event_t ev{};
        ev.response_type = XCB_CLIENT_MESSAGE;
        ev.format = 32;
        ev.window = w;
        ev.type = type;
        ev.data.data32[0] = d0; ev.data.data32[1] = d1; ev.data.data32[2] = d2;
        ev.data.data32[3] = d3; ev.data.data32[4] = d4;
        if (toRoot)
            xcb_send_event(c, 0, root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                           reinterpret_cast<const char*>(&ev));
        else
            xcb_send_event(c, 0, w, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&ev));
    }
};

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

Hello makeHello(X& x, const DesktopSnapshot& s) {
    Hello h;
    h.agent = "rws-seamless-agent/0.1 (x11)";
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
            if (!x.supports("_NET_ACTIVE_WINDOW")) return "unsupported";
            x.clientMessage(win, x.atom("_NET_ACTIVE_WINDOW"), 2 /*pager*/, XCB_CURRENT_TIME, 0);
            break;
        case Request::Kind::Raise:
            if (x.supports("_NET_RESTACK_WINDOW")) {
                x.clientMessage(win, x.atom("_NET_RESTACK_WINDOW"), 2, 0, XCB_STACK_MODE_ABOVE);
            } else {
                const std::uint32_t v = XCB_STACK_MODE_ABOVE;
                xcb_configure_window(x.c, win, XCB_CONFIG_WINDOW_STACK_MODE, &v);
            }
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
        case Request::Kind::Snapshot: break;
    }
    xcb_flush(x.c);
    return {};
}

#ifdef RWS_HAVE_XCB_COMPOSITE
// EXPERIMENTAL per-window capture: redirect the window off-screen and read its own pixmap, so the result
// does not depend on what covers it. Writes a binary PPM. Returns an error string or empty.
std::string dumpWindow(X& x, xcb_window_t win, const char* path) {
    auto ver = own(xcb_composite_query_version_reply(x.c, xcb_composite_query_version(x.c, 0, 4), nullptr));
    if (!ver) return "XComposite extension not available on this X server";
    if (ver->major_version == 0 && ver->minor_version < 2) return "XComposite >= 0.2 required (NameWindowPixmap)";
    xcb_composite_redirect_window(x.c, win, XCB_COMPOSITE_REDIRECT_AUTOMATIC);
    xcb_flush(x.c);
    usleep(400 * 1000);  // redirection re-exposes the window; give the client time to repaint
    auto geom = own(xcb_get_geometry_reply(x.c, xcb_get_geometry(x.c, win), nullptr));
    if (!geom) return "window not found";
    if (geom->depth != 24 && geom->depth != 32) return "unsupported window depth (only 24/32-bit TrueColor)";
    const xcb_pixmap_t pix = xcb_generate_id(x.c);
    if (auto e = own(xcb_request_check(x.c, xcb_composite_name_window_pixmap_checked(x.c, win, pix))))
        return "NameWindowPixmap failed (window not viewable?)";
    xcb_generic_error_t* err = nullptr;
    auto img = own(xcb_get_image_reply(x.c, xcb_get_image(x.c, XCB_IMAGE_FORMAT_Z_PIXMAP, pix, 0, 0, geom->width,
                                                           geom->height, ~0u), &err));
    std::free(err);
    xcb_free_pixmap(x.c, pix);
    xcb_composite_unredirect_window(x.c, win, XCB_COMPOSITE_REDIRECT_AUTOMATIC);
    xcb_flush(x.c);
    if (!img) return "GetImage on window pixmap failed";
    const std::size_t pixels = static_cast<std::size_t>(geom->width) * geom->height;
    if (static_cast<std::size_t>(xcb_get_image_data_length(img.get())) < pixels * 4) return "unexpected image format (need 32 bpp)";
    if (xcb_get_setup(x.c)->image_byte_order != XCB_IMAGE_ORDER_LSB_FIRST) return "unsupported server byte order";
    const std::uint8_t* d = xcb_get_image_data(img.get());
    FILE* f = std::fopen(path, "wb");
    if (!f) return "cannot open output file";
    std::fprintf(f, "P6\n%u %u\n255\n", static_cast<unsigned>(geom->width), static_cast<unsigned>(geom->height));
    std::vector<std::uint8_t> row(static_cast<std::size_t>(geom->width) * 3);
    for (std::size_t y = 0; y < geom->height; ++y) {
        for (std::size_t i = 0; i < geom->width; ++i) {
            const std::uint8_t* p = d + (y * geom->width + i) * 4;  // BGRX
            row[i * 3] = p[2]; row[i * 3 + 1] = p[1]; row[i * 3 + 2] = p[0];
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
    return {};
}
#endif

bool writeAll(int fd, const std::string& s) {
    std::size_t off = 0;
    while (off < s.size()) {
        const ssize_t n = ::write(fd, s.data() + off, s.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) { pollfd p{fd, POLLOUT, 0}; if (poll(&p, 1, 2000) <= 0) return false; continue; }
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

int usage() {
    std::fputs(
        "usage: rws-seamless-agent [--stdio | --listen-unix PATH | --listen-tcp PORT] [--once]\n"
        "       rws-seamless-agent --per-window-capture WINDOW_ID OUT.ppm   (experimental, XComposite)\n"
        "  DISPLAY selects the X server. --listen-tcp binds 127.0.0.1 only; there is no authentication:\n"
        "  carry the stream over the RWS companion channel or an SSH tunnel, never expose it on a network.\n",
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
        } else if (a == "--per-window-capture" && i + 2 < argc) {
#ifdef RWS_HAVE_XCB_COMPOSITE
            X x;
            if (!connectX(x)) { std::fputs("rws-seamless-agent: cannot connect to X display\n", stderr); return 1; }
            const auto id = static_cast<xcb_window_t>(std::strtoul(argv[i + 1], nullptr, 0));
            const std::string err = dumpWindow(x, id, argv[i + 2]);
            if (!err.empty()) { std::fprintf(stderr, "rws-seamless-agent: per-window capture failed: %s\n", err.c_str()); return 1; }
            return 0;
#else
            std::fputs("rws-seamless-agent: built without XComposite; per-window capture unsupported\n", stderr);
            return 3;
#endif
        } else return usage();
    }
    std::signal(SIGPIPE, SIG_IGN);

    X x;
    if (!connectX(x)) { std::fputs("rws-seamless-agent: cannot connect to X display\n", stderr); return 1; }

    int listener = -1, in = -1, out = -1;
    if (transport == Transport::Stdio) { in = STDIN_FILENO; out = STDOUT_FILENO; }
    else if (transport == Transport::Unix) {
        sockaddr_un sa{};
        sa.sun_family = AF_UNIX;
        if (unixPath.size() >= sizeof sa.sun_path) return usage();
        std::memcpy(sa.sun_path, unixPath.c_str(), unixPath.size());
        ::unlink(unixPath.c_str());
        listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        const mode_t old = ::umask(0177);  // socket is owner-only
        const int rc = ::bind(listener, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
        ::umask(old);
        if (listener < 0 || rc != 0 || ::listen(listener, 1) != 0) { std::perror("rws-seamless-agent: unix listen"); return 1; }
    } else {
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(static_cast<std::uint16_t>(tcpPort));
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // loopback only, by design not configurable
        listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        const int one = 1;
        ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (listener < 0 || ::bind(listener, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || ::listen(listener, 1) != 0) {
            std::perror("rws-seamless-agent: tcp listen");
            return 1;
        }
    }

    std::map<RemoteWindowId, RemoteWindow> known;
    std::uint64_t seq = 0;
    LineFramer framer(64 * 1024);  // requests are tiny
    bool dirty = false;
    std::uint64_t dirtySince = 0;
    int badRequests = 0;

    auto sendFull = [&]() -> bool {
        DesktopSnapshot s = collect(x);
        s.seq = ++seq;
        known.clear();
        for (const auto& w : s.windows) known[w.id] = w;
        return writeAll(out, encode(s));
    };
    auto greet = [&]() -> bool {
        DesktopSnapshot s = collect(x);
        if (!writeAll(out, encode(makeHello(x, s)))) return false;
        return sendFull();
    };
    auto dropClient = [&]() {
        if (transport != Transport::Stdio && in >= 0) ::close(in);
        in = out = -1;
        framer = LineFramer(64 * 1024);
        badRequests = 0;
    };

    if (transport == Transport::Stdio) {
        if (!greet()) return 0;
        if (once) return 0;
    }

    for (;;) {
        if (xcb_connection_has_error(x.c)) { std::fputs("rws-seamless-agent: X connection lost\n", stderr); return 1; }
        pollfd fds[3];
        nfds_t n = 0;
        fds[n++] = {xcb_get_file_descriptor(x.c), POLLIN, 0};
        const nfds_t inIdx = n;
        if (in >= 0) fds[n++] = {in, POLLIN, 0};
        const nfds_t lsIdx = n;
        if (listener >= 0 && in < 0) fds[n++] = {listener, POLLIN, 0};
        int timeout = -1;
        if (dirty) {
            const std::uint64_t due = dirtySince + 30, now = nowMs();
            timeout = now >= due ? 0 : static_cast<int>(due - now);
        }
        if (poll(fds, n, timeout) < 0 && errno != EINTR) return 1;

        // X events: anything relevant just marks the model dirty; updates are coalesced (30 ms).
        while (xcb_generic_event_t* raw = xcb_poll_for_event(x.c)) {
            auto ev = own(raw);
            const int type = ev->response_type & 0x7f;
            if (type == 0) continue;  // error for a window that vanished: ignore
            if (type == XCB_MOTION_NOTIFY) continue;
            if (!dirty) { dirty = true; dirtySince = nowMs(); }
        }

        if (listener >= 0 && in < 0 && n > lsIdx && (fds[lsIdx].revents & POLLIN)) {
            const int c = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);  // one controller at a time
            if (c >= 0) {
                in = out = c;
                if (!greet()) dropClient();
                else if (once) return 0;
                dirty = false;
            }
            continue;
        }

        if (in >= 0 && n > inIdx && (fds[inIdx].revents & (POLLIN | POLLHUP | POLLERR))) {
            char buf[4096];
            const ssize_t got = ::read(in, buf, sizeof buf);
            bool drop = got <= 0 && !(got < 0 && (errno == EINTR || errno == EAGAIN));
            if (got > 0 && !framer.feed(std::string_view(buf, static_cast<std::size_t>(got)))) drop = true;
            while (!drop) {
                auto line = framer.next();
                if (!line) { drop = framer.failed(); break; }
                auto req = parseRequest(*line);
                if (!req) {
                    // Malformed input from the controller side: answer, and hang up if it keeps coming.
                    if (++badRequests > 16 || !writeAll(out, encode(RequestResult{0, false, "bad_request"}))) drop = true;
                    continue;
                }
                if (req->kind == Request::Kind::Snapshot) {
                    if (!sendFull() || !writeAll(out, encode(RequestResult{req->req, true, {}}))) drop = true;
                    continue;
                }
                const std::string err = execute(x, *req, known);
                if (!writeAll(out, encode(RequestResult{req->req, err.empty(), err}))) drop = true;
            }
            if (drop) {
                if (transport == Transport::Stdio) return 0;  // controller went away
                dropClient();
            }
        }

        if (dirty && nowMs() >= dirtySince + 30) {
            dirty = false;
            if (out < 0) continue;
            DesktopSnapshot s = collect(x);
            std::map<RemoteWindowId, RemoteWindow> next;
            for (const auto& w : s.windows) next[w.id] = w;
            bool ok = true;
            for (const auto& [id, w] : known)
                if (!next.contains(id)) ok = ok && writeAll(out, encode(WindowRemoved{++seq, id}));
            for (const auto& w : s.windows) {  // bottom-to-top
                auto it = known.find(w.id);
                if (it == known.end()) ok = ok && writeAll(out, encode(WindowAdded{++seq, w}));
                else if (!(it->second == w)) ok = ok && writeAll(out, encode(WindowChanged{++seq, w}));
            }
            known = std::move(next);
            if (!ok) {
                if (transport == Transport::Stdio) return 0;
                dropClient();
            }
        }
    }
}
