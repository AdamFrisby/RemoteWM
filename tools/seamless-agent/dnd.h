// XDND (versions 3-5) for remotewm-seamless-agent, protocol v4 (ADR 0012).
//
// DROP INJECTION - the agent acts as an XDND SOURCE: it finds the deepest XdndAware window under the drop point
// (honouring XdndProxy), moves the real pointer there with XTEST (so the target sees a consistent pointer),
// owns XdndSelection, sends XdndEnter / XdndPosition (action copy, always), waits for XdndStatus, sends
// XdndDrop and waits for XdndFinished. It answers selection requests for
//   text/uri-list                  file:// URIs (percent-encoded), CRLF separated
//   x-special/gnome-copied-files   "copy\n" + URIs (GNOME / GTK file managers)
//   UTF8_STRING, text/plain;charset=utf-8, text/plain, STRING   the paths, one per line
//   TARGETS
// Timeouts: no status within 3 s -> "timeout" (XdndLeave sent); a target that keeps declining -> "refused";
// no XdndFinished within 30 s -> "timeout". The selection stays answerable until the next drop. No INCR: lists
// larger than the server's maximum request are refused ("too_large").
//
// DRAG-OUT - the agent acts as an XDND TARGET: an override-redirect window (XdndAware, no background, so it
// paints nothing) is placed under the remote pointer and the pointer nudged so that the source re-targets it;
// on XdndEnter/XdndPosition it accepts COPY and converts XdndSelection to text/uri-list, keeping only local
// file:// URIs (anything else is refused). endCatch(drop) then releases the held button over that window: the
// source sees a completed copy (XdndFinished accepted, action copy) or, for a cancel, a declined drop.
#pragma once
#include <xcb/xcb.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "x11.h"

namespace remotewm::agent {

// "file:///a%20b" style URIs <-> paths (exposed for tests).
std::string fileUri(const std::string& absolutePath);
// Local file paths of a text/uri-list; non-file URIs, remote hosts and malformed lines are skipped (counted).
std::vector<std::string> pathsFromUriList(std::string_view list, std::size_t* skipped = nullptr);

class Dnd {
public:
    // releaseButtons: release the pointer buttons the agent holds (Input's state stays consistent).
    Dnd(X& x, std::function<void()> releaseButtons);
    ~Dnd();

    bool busy() const noexcept { return src_.state != SrcState::Idle || tgt_.state != TgtState::Idle; }
    // A window that the agent created (must not be reported as a remote window).
    bool ownWindow(xcb_window_t w) const noexcept { return w != 0 && (w == srcWin_ || w == catchWin_); }
    std::vector<xcb_window_t> windows() const { return {srcWin_, catchWin_}; }

    // Drop: returns "" when started (done() follows exactly once) or an error token.
    std::string startDrop(int rootX, int rootY, std::vector<std::string> paths,
                          std::function<void(const std::string&)> done);
    // Drag-out: returns "" when started; done(error, paths) follows exactly once.
    std::string startCatch(int rootX, int rootY,
                           std::function<void(const std::string&, std::vector<std::string>)> done);
    // Ends a caught drag; done(error) follows exactly once.
    std::string endCatch(bool drop, std::function<void(const std::string&)> done);
    bool catching() const noexcept { return tgt_.state == TgtState::Caught; }

    bool handleEvent(const xcb_generic_event_t* ev);  // true when the event was for us
    void tick(std::uint64_t now);
    int timeoutMs(std::uint64_t now) const;  // -1: nothing due

private:
    enum class SrcState { Idle, WaitStatus, WaitFinished };
    enum class TgtState { Idle, WaitEnter, WaitData, Caught, Ending };
    struct Source {
        SrcState state = SrcState::Idle;
        xcb_window_t target = 0, msgWindow = 0;
        int version = 5;
        int rootX = 0, rootY = 0;
        std::uint64_t deadline = 0, nextPosition = 0;
        bool everStatus = false;
        std::function<void(const std::string&)> done;
    };
    struct Target {
        TgtState state = TgtState::Idle;
        xcb_window_t source = 0;
        int version = 5;
        bool hasUris = false, converted = false, refuse = false, released = false;
        xcb_timestamp_t time = XCB_CURRENT_TIME;
        int rootX = 0, rootY = 0;
        std::uint64_t deadline = 0, nudgeAt = 0, releaseAt = 0;
        std::function<void(const std::string&, std::vector<std::string>)> caught;
        std::function<void(const std::string&)> ended;
    };
    void send(xcb_window_t to, const char* type, std::uint32_t d0, std::uint32_t d1, std::uint32_t d2, std::uint32_t d3,
              std::uint32_t d4);
    void finishSource(const std::string& error);
    void sendPosition();
    void answerSelection(const xcb_selection_request_event_t* req);
    void finishCatch(const std::string& error, std::vector<std::string> paths = {});
    void finishEnd(const std::string& error);
    void hideCatchWindow();
    void nudge(int x, int y);
    void readDropData();

    X& x_;
    std::function<void()> releaseButtons_;
    xcb_window_t srcWin_ = 0, catchWin_ = 0;
    Source src_;
    Target tgt_;
    std::vector<std::string> paths_;  // what the current/last drop offers
};

}  // namespace remotewm::agent
