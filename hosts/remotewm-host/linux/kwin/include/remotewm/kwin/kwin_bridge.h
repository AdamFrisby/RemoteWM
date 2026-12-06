// The agent's window model source and action sink on KDE Plasma (ADR 0015 decision 2): a KWin script, loaded over
// D-Bus (org.kde.KWin /Scripting), that pushes KWin's view of the session to this process and executes window
// commands for it.
//
//   KWin script --callDBus(<our unique name>, Update(json))--> KWinBridge      on every relevant KWin signal
//   KWin script --callDBus(<our unique name>, Next())-------> KWinBridge      long poll: answered with a JSON array
//                                                                             of commands as soon as one is queued,
//                                                                             or "[]" after kLongPollMs
// Updates are accepted only from the bus name that owns org.kde.KWin. A script that stops polling (KWin restarted)
// is reloaded; a stale copy left by a crashed agent is unloaded first (fixed plugin name). The screen lock state comes
// from org.freedesktop.ScreenSaver (kscreenlocker, inside KWin) on the same bus.
//
// THREADING: one thread (the agent's engine thread). The owner polls fd() for pollEvents() with timeoutMs() and calls
// process().
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "remotewm/kwin/window_model.h"

namespace remotewm::kwin {

struct KWinCommand {
    std::string op;                     // activate | raise | close | minimize | maximize | fullscreen | frame
    std::string id;                     // KWin window uuid
    bool on = true;                     // maximize / fullscreen
    double x = 0, y = 0, w = 0, h = 0;  // frame: the new FRAME geometry, logical coordinates
};

class KWinBridge {
public:
    static constexpr std::uint64_t kLongPollMs = 20'000;
    static constexpr std::uint64_t kScriptSilenceMs = 35'000;  // no poll for this long: reload the script

    // Connects to the session bus, exports the bridge object and loads the script. nullptr + `error` when KWin's
    // scripting interface is unreachable.
    static std::unique_ptr<KWinBridge> start(std::string& error);
    ~KWinBridge();  // unloads the script
    KWinBridge(const KWinBridge&) = delete;
    KWinBridge& operator=(const KWinBridge&) = delete;

    int fd() const;
    short pollEvents() const;
    int timeoutMs() const;  // -1 = none
    // Handles bus traffic and timers. False once the bus connection is gone.
    bool process();

    bool hasState() const noexcept { return haveState_; }
    const KWinState& state() const noexcept { return state_; }
    // True once after a new state arrived.
    bool takeChanged();
    // Monotonic count of states received (tests / waiting for an effect).
    std::uint64_t updates() const noexcept { return updates_; }

    void command(const KWinCommand& c);
    // Processes the bus until `pred` holds or `timeoutMs` passed (used to wait for KWin to apply an activation).
    bool waitFor(const std::function<bool()>& pred, int timeoutMs);

    bool screenLocked() const noexcept { return locked_; }
    // Asks kscreenlocker to lock the session now (org.freedesktop.ScreenSaver.Lock).
    bool lockScreen();
    // A desktop notification (org.freedesktop.Notifications) shown to the person at the endpoint; replaces the
    // previous one of this bridge. Empty summary = withdraw it.
    void notify(const std::string& summary, const std::string& body);

    struct Impl;

private:
    KWinBridge() = default;
    std::unique_ptr<Impl> impl_;
    KWinState state_;
    bool haveState_ = false, changed_ = false, locked_ = false;
    std::uint64_t updates_ = 0;
    friend struct Impl;
};

// The script source for a given bus name of the bridge (exposed for tests).
std::string kwinScriptSource(const std::string& busName);

}  // namespace remotewm::kwin
