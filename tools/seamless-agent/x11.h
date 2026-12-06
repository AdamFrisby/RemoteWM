// Shared X11 (xcb) helpers of remotewm-seamless-agent.
#pragma once
#include <xcb/xcb.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace remotewm::agent {

template <typename T>
using Reply = std::unique_ptr<T, decltype(&std::free)>;
template <typename T>
Reply<T> own(T* p) {
    return Reply<T>(p, &std::free);
}

inline std::uint64_t nowMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

struct X {
    xcb_connection_t* c = nullptr;
    X() = default;
    X(const X&) = delete;
    X& operator=(const X&) = delete;
    ~X() {
        if (c)
            xcb_disconnect(c);
    }
    xcb_screen_t* screen = nullptr;
    xcb_window_t root = 0;
    std::map<std::string, xcb_atom_t> atoms;
    std::set<xcb_atom_t> supported;
    bool ewmhWm = false;
    std::set<xcb_window_t> selected;
    std::set<xcb_window_t> internal;  // windows the agent itself created (never reported to controllers)

    xcb_atom_t atom(const char* name) {
        auto it = atoms.find(name);
        if (it != atoms.end())
            return it->second;
        auto r = own(xcb_intern_atom_reply(
            c, xcb_intern_atom(c, 0, static_cast<std::uint16_t>(std::strlen(name)), name), nullptr));
        const xcb_atom_t a = r ? r->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
        atoms[name] = a;
        return a;
    }

    std::vector<std::uint32_t> prop32(xcb_window_t w, xcb_atom_t a, std::uint32_t maxItems) {
        std::vector<std::uint32_t> out;
        auto r = own(
            xcb_get_property_reply(c, xcb_get_property(c, 0, w, a, XCB_GET_PROPERTY_TYPE_ANY, 0, maxItems), nullptr));
        if (!r || r->format != 32)
            return out;
        const auto* d = static_cast<const std::uint32_t*>(xcb_get_property_value(r.get()));
        const std::size_t n = static_cast<std::size_t>(xcb_get_property_value_length(r.get())) / 4;
        out.assign(d, d + std::min<std::size_t>(n, maxItems));
        return out;
    }

    std::string propBytes(xcb_window_t w, xcb_atom_t a, std::uint32_t maxBytes) {
        auto r = own(xcb_get_property_reply(c, xcb_get_property(c, 0, w, a, XCB_GET_PROPERTY_TYPE_ANY, 0, maxBytes / 4),
                                            nullptr));
        if (!r || r->format != 8)
            return {};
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
        ev.data.data32[0] = d0;
        ev.data.data32[1] = d1;
        ev.data.data32[2] = d2;
        ev.data.data32[3] = d3;
        ev.data.data32[4] = d4;
        if (toRoot)
            xcb_send_event(c, 0, root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                           reinterpret_cast<const char*>(&ev));
        else
            xcb_send_event(c, 0, w, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&ev));
    }

    // Window-manager mediated requests (polite; the WM may refuse).
    bool activate(xcb_window_t w) {
        if (!supports("_NET_ACTIVE_WINDOW"))
            return false;
        clientMessage(w, atom("_NET_ACTIVE_WINDOW"), 2 /*pager*/, XCB_CURRENT_TIME, 0);
        return true;
    }
    void raise(xcb_window_t w) {
        if (supports("_NET_RESTACK_WINDOW")) {
            clientMessage(w, atom("_NET_RESTACK_WINDOW"), 2, 0, XCB_STACK_MODE_ABOVE);
        } else {
            const std::uint32_t v = XCB_STACK_MODE_ABOVE;
            xcb_configure_window(c, w, XCB_CONFIG_WINDOW_STACK_MODE, &v);
        }
    }
    bool isActive(xcb_window_t w) {
        const auto a = prop32(root, atom("_NET_ACTIVE_WINDOW"), 1);
        return !a.empty() && a[0] == w;
    }
    // The root child (WM frame, or the window itself) that contains `w`. 0 when the window vanished.
    xcb_window_t topLevelOf(xcb_window_t w) {
        for (int depth = 0; depth < 16 && w != 0; ++depth) {
            auto t = own(xcb_query_tree_reply(c, xcb_query_tree(c, w), nullptr));
            if (!t)
                return 0;
            if (t->parent == root || t->parent == 0)
                return w;
            w = t->parent;
        }
        return 0;
    }
};

}  // namespace remotewm::agent
