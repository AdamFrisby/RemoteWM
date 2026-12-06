#include "dnd.h"

#include <unistd.h>
#include <xcb/xtest.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace remotewm::agent {

namespace {
constexpr std::uint64_t kStatusTimeoutMs = 3000, kFinishedTimeoutMs = 30000, kRepositionMs = 150;
constexpr std::uint64_t kEnterTimeoutMs = 1200, kDataTimeoutMs = 3000, kEndTimeoutMs = 2000;
constexpr int kCatchSize = 64;

bool unreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
           c == '_' || c == '~' || c == '/';
}
int hexVal(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
std::string hostName() {
    char buf[256] = {};
    ::gethostname(buf, sizeof buf - 1);
    return buf;
}
}  // namespace

std::string fileUri(const std::string& path) {
    static const char* hex = "0123456789ABCDEF";
    std::string out = "file://";
    for (unsigned char c : path) {
        if (unreserved(c))
            out += static_cast<char>(c);
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

std::vector<std::string> pathsFromUriList(std::string_view list, std::size_t* skipped) {
    std::vector<std::string> out;
    std::size_t bad = 0;
    const std::string host = hostName();
    std::size_t start = 0;
    while (start < list.size()) {
        std::size_t end = list.find('\n', start);
        if (end == std::string_view::npos)
            end = list.size();
        std::string_view line = list.substr(start, end - start);
        start = end + 1;
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        if (line.empty() || line[0] == '#')
            continue;
        if (!line.starts_with("file://")) {
            ++bad;
            continue;
        }  // http:, smb:, trash: ... are not local files
        std::string_view rest = line.substr(7);
        const std::size_t slash = rest.find('/');
        if (slash == std::string_view::npos) {
            ++bad;
            continue;
        }
        const std::string_view uriHost = rest.substr(0, slash);
        if (!uriHost.empty() && uriHost != "localhost" && uriHost != host) {
            ++bad;
            continue;
        }
        std::string path;
        bool ok = true;
        for (std::size_t i = slash; i < rest.size(); ++i) {
            if (rest[i] == '%') {
                const int h = i + 2 < rest.size() ? hexVal(rest[i + 1]) : -1,
                          l = i + 2 < rest.size() ? hexVal(rest[i + 2]) : -1;
                if (h < 0 || l < 0) {
                    ok = false;
                    break;
                }
                path += static_cast<char>(h << 4 | l);
                i += 2;
            } else {
                path += rest[i];
            }
        }
        if (!ok || path.find('\0') != std::string::npos || path.empty() || path[0] != '/') {
            ++bad;
            continue;
        }
        out.push_back(std::move(path));
    }
    if (skipped)
        *skipped = bad;
    return out;
}

Dnd::Dnd(X& x, std::function<void()> releaseButtons) : x_(x), releaseButtons_(std::move(releaseButtons)) {
    // Selection owner for drops: an InputOnly window that is never mapped.
    srcWin_ = xcb_generate_id(x_.c);
    const std::uint32_t srcMask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(x_.c, XCB_COPY_FROM_PARENT, srcWin_, x_.root, -10, -10, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
                      XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &srcMask);
    // Drag-out catcher: override-redirect, no background (paints nothing), XdndAware version 5.
    catchWin_ = xcb_generate_id(x_.c);
    const std::uint32_t vals[] = {XCB_BACK_PIXMAP_NONE, 1, XCB_EVENT_MASK_PROPERTY_CHANGE};
    xcb_create_window(x_.c, XCB_COPY_FROM_PARENT, catchWin_, x_.root, -100, -100, kCatchSize, kCatchSize, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
                      XCB_CW_BACK_PIXMAP | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, vals);
    const std::uint32_t version = 5;
    xcb_change_property(x_.c, XCB_PROP_MODE_REPLACE, catchWin_, x_.atom("XdndAware"), XCB_ATOM_ATOM, 32, 1, &version);
    const char* title = "remotewm-seamless-agent drag catcher";
    xcb_change_property(x_.c, XCB_PROP_MODE_REPLACE, catchWin_, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                        static_cast<std::uint32_t>(std::strlen(title)), title);
    xcb_flush(x_.c);
}

Dnd::~Dnd() {
    if (x_.c) {
        xcb_destroy_window(x_.c, srcWin_);
        xcb_destroy_window(x_.c, catchWin_);
        xcb_flush(x_.c);
    }
}

void Dnd::send(xcb_window_t to, const char* type, std::uint32_t d0, std::uint32_t d1, std::uint32_t d2,
               std::uint32_t d3, std::uint32_t d4) {
    xcb_client_message_event_t ev{};
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = to;
    ev.type = x_.atom(type);
    ev.data.data32[0] = d0;
    ev.data.data32[1] = d1;
    ev.data.data32[2] = d2;
    ev.data.data32[3] = d3;
    ev.data.data32[4] = d4;
    xcb_send_event(x_.c, 0, to, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&ev));
}

void Dnd::nudge(int x, int y) {
    xcb_test_fake_input(x_.c, XCB_MOTION_NOTIFY, 0, XCB_CURRENT_TIME, x_.root, static_cast<std::int16_t>(x + 1),
                        static_cast<std::int16_t>(y), 0);
    xcb_test_fake_input(x_.c, XCB_MOTION_NOTIFY, 0, XCB_CURRENT_TIME, x_.root, static_cast<std::int16_t>(x),
                        static_cast<std::int16_t>(y), 0);
    xcb_flush(x_.c);
}

// ---- drop injection (XDND source) -----------------------------------------------------------------------------
std::string Dnd::startDrop(int rx, int ry, std::vector<std::string> paths,
                           std::function<void(const std::string&)> done) {
    if (busy())
        return "busy";
    if (paths.empty())
        return "unknown_transfer";
    // Deepest XdndAware window under the point, from the top-level down.
    xcb_window_t w = x_.root, target = 0;
    std::uint32_t version = 0;
    for (int depth = 0; depth < 32; ++depth) {
        auto r = own(xcb_translate_coordinates_reply(
            x_.c,
            xcb_translate_coordinates(x_.c, x_.root, w, static_cast<std::int16_t>(rx), static_cast<std::int16_t>(ry)),
            nullptr));
        if (!r || r->child == XCB_NONE || ownWindow(r->child))
            break;
        w = r->child;
        if (auto aware = x_.prop32(w, x_.atom("XdndAware"), 1); !aware.empty()) {
            target = w;
            version = aware[0];
            break;
        }
    }
    if (target == 0 || version < 3)
        return "no_drop_target";
    xcb_window_t msgWindow = target;
    if (auto proxy = x_.prop32(target, x_.atom("XdndProxy"), 1); !proxy.empty() && proxy[0] != 0) {
        auto self = x_.prop32(proxy[0], x_.atom("XdndProxy"), 1);
        if (!self.empty() && self[0] == proxy[0])
            msgWindow = proxy[0];  // a valid proxy points to itself
    }
    std::size_t bytes = 0;
    for (const auto& p : paths)
        bytes += fileUri(p).size() + 2;
    if (bytes + 64 > static_cast<std::size_t>(xcb_get_maximum_request_length(x_.c)) * 4 - 64)
        return "too_large";

    paths_ = std::move(paths);
    xcb_set_selection_owner(x_.c, srcWin_, x_.atom("XdndSelection"), XCB_CURRENT_TIME);
    const xcb_atom_t types[] = {x_.atom("text/uri-list"), x_.atom("x-special/gnome-copied-files"),
                                x_.atom("UTF8_STRING"),   x_.atom("text/plain;charset=utf-8"),
                                x_.atom("text/plain"),    XCB_ATOM_STRING};
    xcb_change_property(x_.c, XCB_PROP_MODE_REPLACE, srcWin_, x_.atom("XdndTypeList"), XCB_ATOM_ATOM, 32, 6, types);
    auto owner =
        own(xcb_get_selection_owner_reply(x_.c, xcb_get_selection_owner(x_.c, x_.atom("XdndSelection")), nullptr));
    if (!owner || owner->owner != srcWin_)
        return "busy";

    src_ = Source{};
    src_.state = SrcState::WaitStatus;
    src_.target = target;
    src_.msgWindow = msgWindow;
    src_.version = static_cast<int>(std::min<std::uint32_t>(version, 5));
    src_.rootX = rx;
    src_.rootY = ry;
    src_.done = std::move(done);
    // The pointer goes where the drop happens, so the target sees a consistent pointer position.
    xcb_test_fake_input(x_.c, XCB_MOTION_NOTIFY, 0, XCB_CURRENT_TIME, x_.root, static_cast<std::int16_t>(rx),
                        static_cast<std::int16_t>(ry), 0);
    send(msgWindow, "XdndEnter", srcWin_, static_cast<std::uint32_t>(src_.version) << 24 | 1u, types[0], types[1],
         types[2]);
    sendPosition();
    const std::uint64_t now = nowMs();
    src_.deadline = now + kStatusTimeoutMs;
    src_.nextPosition = now + kRepositionMs;
    xcb_flush(x_.c);
    return {};
}

void Dnd::sendPosition() {
    send(src_.msgWindow, "XdndPosition", srcWin_, 0,
         static_cast<std::uint32_t>(src_.rootX) << 16 | (static_cast<std::uint32_t>(src_.rootY) & 0xffff),
         XCB_CURRENT_TIME, x_.atom("XdndActionCopy"));  // always COPY, whatever the local source allows
}

void Dnd::finishSource(const std::string& error) {
    auto done = std::move(src_.done);
    src_ = Source{};
    xcb_flush(x_.c);
    if (done)
        done(error);
}

void Dnd::answerSelection(const xcb_selection_request_event_t* req) {
    xcb_selection_notify_event_t n{};
    n.response_type = XCB_SELECTION_NOTIFY;
    n.time = req->time;
    n.requestor = req->requestor;
    n.selection = req->selection;
    n.target = req->target;
    n.property = req->property == XCB_NONE ? req->target : req->property;  // obsolete clients pass None
    const xcb_atom_t t = req->target;
    std::string data;
    if (t == x_.atom("TARGETS")) {
        const xcb_atom_t types[] = {x_.atom("TARGETS"),
                                    x_.atom("text/uri-list"),
                                    x_.atom("x-special/gnome-copied-files"),
                                    x_.atom("UTF8_STRING"),
                                    x_.atom("text/plain;charset=utf-8"),
                                    x_.atom("text/plain"),
                                    XCB_ATOM_STRING};
        xcb_change_property(x_.c, XCB_PROP_MODE_REPLACE, req->requestor, n.property, XCB_ATOM_ATOM, 32, 7, types);
    } else if (paths_.empty() || req->owner != srcWin_) {
        n.property = XCB_NONE;
    } else {
        if (t == x_.atom("text/uri-list")) {
            for (const auto& p : paths_)
                data += fileUri(p) + "\r\n";
        } else if (t == x_.atom("x-special/gnome-copied-files")) {
            data = "copy";
            for (const auto& p : paths_)
                data += "\n" + fileUri(p);
        } else if (t == x_.atom("UTF8_STRING") || t == x_.atom("text/plain;charset=utf-8") ||
                   t == x_.atom("text/plain") || t == XCB_ATOM_STRING) {
            for (std::size_t i = 0; i < paths_.size(); ++i)
                data += (i ? "\n" : "") + paths_[i];
        } else {
            n.property = XCB_NONE;
        }
        if (n.property != XCB_NONE)
            xcb_change_property(x_.c, XCB_PROP_MODE_REPLACE, req->requestor, n.property, t, 8,
                                static_cast<std::uint32_t>(data.size()), data.data());
    }
    xcb_send_event(x_.c, 0, req->requestor, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&n));
    xcb_flush(x_.c);
}

// ---- drag-out (XDND target) -----------------------------------------------------------------------------------
std::string Dnd::startCatch(int rx, int ry, std::function<void(const std::string&, std::vector<std::string>)> done) {
    if (busy())
        return "busy";
    tgt_ = Target{};
    tgt_.state = TgtState::WaitEnter;
    tgt_.rootX = rx;
    tgt_.rootY = ry;
    tgt_.caught = std::move(done);
    const std::uint32_t geo[] = {static_cast<std::uint32_t>(rx - kCatchSize / 2),
                                 static_cast<std::uint32_t>(ry - kCatchSize / 2), kCatchSize, kCatchSize,
                                 XCB_STACK_MODE_ABOVE};
    xcb_configure_window(x_.c, catchWin_,
                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
                             XCB_CONFIG_WINDOW_HEIGHT | XCB_CONFIG_WINDOW_STACK_MODE,
                         geo);
    xcb_map_window(x_.c, catchWin_);
    xcb_flush(x_.c);
    (void)own(xcb_get_input_focus_reply(x_.c, xcb_get_input_focus(x_.c), nullptr));  // mapped before the nudge
    nudge(rx, ry);  // the source re-targets on pointer motion
    const std::uint64_t now = nowMs();
    tgt_.deadline = now + kEnterTimeoutMs;
    tgt_.nudgeAt = now + 300;
    return {};
}

void Dnd::hideCatchWindow() {
    xcb_unmap_window(x_.c, catchWin_);
    xcb_flush(x_.c);
}

void Dnd::finishCatch(const std::string& error, std::vector<std::string> paths) {
    auto done = std::move(tgt_.caught);
    if (!error.empty() || paths.empty()) {
        // Nothing to pull: decline so the source does not think its drop was accepted, and get out of the way.
        tgt_.refuse = true;
        if (tgt_.state == TgtState::WaitEnter) {
            hideCatchWindow();
            tgt_ = Target{};
        } else
            tgt_.state = TgtState::Caught;  // the controller still ends it with endCatch(false)
    } else {
        tgt_.state = TgtState::Caught;
    }
    if (done)
        done(error, std::move(paths));
}

std::string Dnd::endCatch(bool drop, std::function<void(const std::string&)> done) {
    if (tgt_.state != TgtState::Caught && tgt_.state != TgtState::WaitData)
        return "no_drag";
    tgt_.ended = std::move(done);
    tgt_.state = TgtState::Ending;
    const std::uint64_t now = nowMs();
    tgt_.deadline = now + kEndTimeoutMs;
    if (drop && !tgt_.refuse) {
        releaseButtons_();  // over our window: the source sends XdndDrop
        tgt_.released = true;
    } else {
        tgt_.refuse = true;
        // Decline right away (sources take the latest XdndStatus) and make the source send a fresh
        // XdndPosition that gets a declining answer too; the button goes up a little later.
        if (tgt_.source)
            send(tgt_.source, "XdndStatus", catchWin_, 2u, 0, 0, XCB_NONE);
        tgt_.rootX += 3;
        tgt_.rootY += 3;
        xcb_test_fake_input(x_.c, XCB_MOTION_NOTIFY, 0, XCB_CURRENT_TIME, x_.root,
                            static_cast<std::int16_t>(tgt_.rootX), static_cast<std::int16_t>(tgt_.rootY), 0);
        tgt_.releaseAt = now + 200;
    }
    xcb_flush(x_.c);
    return {};
}

void Dnd::finishEnd(const std::string& error) {
    hideCatchWindow();
    auto done = std::move(tgt_.ended);
    auto caught = std::move(tgt_.caught);
    tgt_ = Target{};
    if (caught)
        caught(error.empty() ? "no_drag" : error, {});
    if (done)
        done(error);
}

void Dnd::readDropData() {
    auto r = own(xcb_get_property_reply(
        x_.c,
        xcb_get_property(x_.c, 1, catchWin_, x_.atom("REMOTEWM_DND_DATA"), XCB_GET_PROPERTY_TYPE_ANY, 0, 4u << 20),
        nullptr));
    if (!r || r->type == XCB_NONE) {
        finishCatch("not_files");
        return;
    }
    if (r->type == x_.atom("INCR") || r->bytes_after > 0) {
        finishCatch("too_large");
        return;
    }
    const std::string_view list(static_cast<const char*>(xcb_get_property_value(r.get())),
                                static_cast<std::size_t>(xcb_get_property_value_length(r.get())));
    std::size_t skipped = 0;
    auto paths = pathsFromUriList(list, &skipped);
    if (skipped)
        std::fprintf(stderr, "remotewm-seamless-agent: drag-out: %zu non-local or malformed URIs refused\n", skipped);
    if (paths.empty()) {
        finishCatch("not_files");
        return;
    }
    finishCatch({}, std::move(paths));
}

// ---- events ---------------------------------------------------------------------------------------------------
bool Dnd::handleEvent(const xcb_generic_event_t* ev) {
    const int type = ev->response_type & 0x7f;
    if (type == XCB_SELECTION_REQUEST) {
        const auto* req = reinterpret_cast<const xcb_selection_request_event_t*>(ev);
        if (req->owner != srcWin_)
            return false;
        answerSelection(req);
        return true;
    }
    if (type == XCB_SELECTION_CLEAR) {
        return reinterpret_cast<const xcb_selection_clear_event_t*>(ev)->owner == srcWin_;
    }
    if (type == XCB_SELECTION_NOTIFY) {
        const auto* n = reinterpret_cast<const xcb_selection_notify_event_t*>(ev);
        if (n->requestor != catchWin_)
            return false;
        if (tgt_.state == TgtState::WaitData) {
            if (n->property == XCB_NONE)
                finishCatch("not_files");
            else
                readDropData();
        }
        return true;
    }
    if (type != XCB_CLIENT_MESSAGE)
        return false;
    const auto* cm = reinterpret_cast<const xcb_client_message_event_t*>(ev);
    const auto& d = cm->data.data32;
    if (cm->window == srcWin_) {
        if (src_.state == SrcState::Idle || d[0] != src_.target)
            return true;
        if (cm->type == x_.atom("XdndStatus") && src_.state == SrcState::WaitStatus) {
            src_.everStatus = true;
            if (d[1] & 1u) {
                send(src_.msgWindow, "XdndDrop", srcWin_, 0, XCB_CURRENT_TIME, 0, 0);
                src_.state = SrcState::WaitFinished;
                src_.deadline = nowMs() + kFinishedTimeoutMs;
                xcb_flush(x_.c);
            }
        } else if (cm->type == x_.atom("XdndFinished") && src_.state == SrcState::WaitFinished) {
            const bool accepted = src_.version < 5 || (d[1] & 1u);
            finishSource(accepted ? std::string() : std::string("refused"));
        }
        return true;
    }
    if (cm->window != catchWin_)
        return false;
    if (cm->type == x_.atom("XdndEnter")) {
        if (tgt_.state == TgtState::Idle)
            return true;
        tgt_.source = d[0];
        tgt_.version = static_cast<int>(d[1] >> 24);
        std::vector<std::uint32_t> types;
        if (d[1] & 1u)
            types = x_.prop32(tgt_.source, x_.atom("XdndTypeList"), 64);
        else
            types = {d[2], d[3], d[4]};
        tgt_.hasUris = std::find(types.begin(), types.end(), x_.atom("text/uri-list")) != types.end();
        if (tgt_.state == TgtState::WaitEnter) {
            tgt_.state = TgtState::WaitData;
            tgt_.deadline = nowMs() + kDataTimeoutMs;
        }
        return true;
    }
    if (d[0] != tgt_.source || tgt_.state == TgtState::Idle || tgt_.state == TgtState::WaitEnter)
        return true;
    if (cm->type == x_.atom("XdndPosition")) {
        if (tgt_.version >= 1 && d[3] != 0)
            tgt_.time = d[3];
        const bool accept = tgt_.hasUris && !tgt_.refuse;
        // bit0 accept, bit1 "keep sending positions"; empty rectangle; action copy.
        send(tgt_.source, "XdndStatus", catchWin_, (accept ? 1u : 0u) | 2u, 0, 0,
             accept ? x_.atom("XdndActionCopy") : XCB_NONE);
        if (tgt_.state == TgtState::WaitData && !tgt_.converted) {
            tgt_.converted = true;
            if (!tgt_.hasUris)
                finishCatch("not_files");
            else
                xcb_convert_selection(x_.c, catchWin_, x_.atom("XdndSelection"), x_.atom("text/uri-list"),
                                      x_.atom("REMOTEWM_DND_DATA"), tgt_.time);
        }
        xcb_flush(x_.c);
        return true;
    }
    if (cm->type == x_.atom("XdndDrop")) {
        const bool accept = tgt_.hasUris && !tgt_.refuse && tgt_.state == TgtState::Ending;
        send(tgt_.source, "XdndFinished", catchWin_, accept ? 1u : 0u, accept ? x_.atom("XdndActionCopy") : XCB_NONE, 0,
             0);
        if (tgt_.state == TgtState::Ending)
            finishEnd({});
        else {
            hideCatchWindow();
            finishCatch("no_drag");
            tgt_ = Target{};
        }  // dropped before we were asked to end
        return true;
    }
    if (cm->type == x_.atom("XdndLeave")) {
        if (tgt_.state == TgtState::Ending)
            finishEnd({});
        else if (tgt_.state == TgtState::WaitData) {
            finishCatch("no_drag");
            hideCatchWindow();
            tgt_ = Target{};
        } else {
            hideCatchWindow();
            tgt_ = Target{};
        }  // left our window: a later endCatch says "no_drag"; the transfer stays pullable
        return true;
    }
    return true;
}

void Dnd::tick(std::uint64_t now) {
    if (src_.state == SrcState::WaitStatus) {
        if (now >= src_.deadline) {
            send(src_.msgWindow, "XdndLeave", srcWin_, 0, 0, 0, 0);
            finishSource(src_.everStatus ? "refused" : "timeout");
        } else if (now >= src_.nextPosition) {
            sendPosition();  // some toolkits only accept after the first position was processed
            src_.nextPosition = now + kRepositionMs;
            xcb_flush(x_.c);
        }
    } else if (src_.state == SrcState::WaitFinished && now >= src_.deadline) {
        finishSource("timeout");
    }
    switch (tgt_.state) {
        case TgtState::WaitEnter:
            if (now >= tgt_.deadline) {
                auto done = std::move(tgt_.caught);
                hideCatchWindow();
                tgt_ = Target{};
                if (done)
                    done("no_drag", {});
            } else if (tgt_.nudgeAt && now >= tgt_.nudgeAt) {
                tgt_.nudgeAt = 0;
                nudge(tgt_.rootX, tgt_.rootY);
            }
            break;
        case TgtState::WaitData:
            if (now >= tgt_.deadline)
                finishCatch("no_drag");
            break;
        case TgtState::Ending:
            if (tgt_.releaseAt && now >= tgt_.releaseAt) {
                tgt_.releaseAt = 0;
                releaseButtons_();
                tgt_.released = true;
                xcb_flush(x_.c);
            }
            if (now >= tgt_.deadline)
                finishEnd(tgt_.refuse ? std::string() : std::string("timeout"));
            break;
        default:
            break;
    }
}

int Dnd::timeoutMs(std::uint64_t now) const {
    std::uint64_t due = UINT64_MAX;
    if (src_.state == SrcState::WaitStatus)
        due = std::min(src_.deadline, src_.nextPosition);
    else if (src_.state == SrcState::WaitFinished)
        due = src_.deadline;
    if (tgt_.state != TgtState::Idle && tgt_.state != TgtState::Caught) {
        due = std::min(due, tgt_.deadline);
        if (tgt_.nudgeAt)
            due = std::min(due, tgt_.nudgeAt);
        if (tgt_.releaseAt)
            due = std::min(due, tgt_.releaseAt);
    }
    if (due == UINT64_MAX)
        return -1;
    return due <= now ? 0 : static_cast<int>(std::min<std::uint64_t>(due - now, 1000));
}

}  // namespace remotewm::agent
