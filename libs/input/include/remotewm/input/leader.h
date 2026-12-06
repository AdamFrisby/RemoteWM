// Leader state machine and command keymap (design §12.1, §12.2). Always-local; never forwards its own keys.
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "remotewm/input/types.h"

namespace remotewm::input {

struct KeyChord {
    Usage key = kNoUsage;
    std::uint32_t mods = 0;  // subset of kChordModMask
    bool operator==(const KeyChord&) const = default;
};

struct Command {
    std::string id;                                         // command registry id (§23.4)
    std::vector<std::pair<std::string, std::string>> args;  // e.g. {"slot","3"}, {"direction","left"}
    bool operator==(const Command&) const = default;
    const std::string* arg(std::string_view name) const;
};

struct KeyBinding {
    KeyChord chord;  // key pressed after <Leader>
    Command command;
};

// Command ids used by the default map. Ids listed in §23.4 are used verbatim.
namespace cmd {
inline constexpr const char* TileFocusSlot = "tile.focus.slot";
inline constexpr const char* WorkspaceActivate = "workspace.activate";
inline constexpr const char* TileFocusDirection = "tile.focus.direction";
inline constexpr const char* TileFocusPrevious = "tile.focus.previous";
inline constexpr const char* TileFocusCycleRecent = "tile.focus.cycle_recent";
inline constexpr const char* WorkspaceOverview = "workspace.overview";
inline constexpr const char* PaletteOpen = "palette.open";
inline constexpr const char* InputFocusClear = "input.focus.clear";
inline constexpr const char* SecurityInputRelease = "security.input.release";
inline constexpr const char* TileZoomToggle = "tile.zoom.toggle";
inline constexpr const char* TilePeek = "tile.peek";
inline constexpr const char* TileMove = "tile.move";
inline constexpr const char* TileSwap = "tile.swap";
inline constexpr const char* TileResize = "tile.resize";
inline constexpr const char* TilePipToggle = "tile.pip.toggle";
inline constexpr const char* TileFitToggle = "tile.fit.toggle";
inline constexpr const char* WorkspaceEditToggle = "workspace.edit.toggle";
inline constexpr const char* SessionWake = "session.wake";
inline constexpr const char* SessionReconnect = "session.reconnect";
inline constexpr const char* SessionDisconnect = "session.disconnect";
inline constexpr const char* SessionInspect = "session.inspect";
inline constexpr const char* SessionOutputToggle = "session.output.toggle";
inline constexpr const char* SessionSpecialKeySend = "session.special_key.send";
inline constexpr const char* ProjectionInspect = "projection.inspect";
inline constexpr const char* AudioFollowFocus = "audio.follow_focus";
inline constexpr const char* AudioPinToggle = "audio.pin.toggle";
inline constexpr const char* AudioMuteAll = "audio.mute_all";
inline constexpr const char* ClipboardHistory = "clipboard.history";
inline constexpr const char* ClipboardPaste = "clipboard.paste";
}  // namespace cmd

// User-rebindable keymap: plain table of chord -> command.
class Keymap {
public:
    static Keymap defaults();                    // complete §12.2 grammar
    void bind(KeyChord chord, Command command);  // replaces an existing binding for the chord
    bool unbind(KeyChord chord);
    const Command* lookup(KeyChord chord) const;
    std::vector<KeyChord> chordsFor(std::string_view commandId) const;
    const std::vector<KeyBinding>& bindings() const { return bindings_; }

private:
    std::vector<KeyBinding> bindings_;
};

struct LeaderConfig {
    KeyChord leader{key::Space, ModCtrl | ModAlt};  // multi-modifier chord; see presets below
    std::uint64_t timeoutNs = 1'500'000'000;        // prefix mode ends after this
    std::uint64_t hudDelayNs = 400'000'000;         // command HUD appears only after this delay
    // <Leader><Leader> taps the leader chord on the remote. With a modifier chord (Ctrl+Space) the second Leader is
    // the full chord pressed afresh; the bare key (<Leader> Space) resolves through the keymap first, so a binding
    // on the Leader key is reachable, and only an unbound bare key is treated as the pass-through.
    bool doubleLeaderSendsLeader = true;
    static LeaderConfig hyperCapsLock() {
        LeaderConfig c;
        c.leader = {key::CapsLock, 0};
        return c;
    }
    static LeaderConfig functionKey(Usage fkey = key::F13) {
        LeaderConfig c;
        c.leader = {fkey, 0};
        return c;
    }
    static LeaderConfig tmuxPrefix(Usage k = key::B) {
        LeaderConfig c;
        c.leader = {k, ModCtrl};
        return c;
    }
};

struct LeaderOutput {
    bool consumed = false;            // event is local; MUST NOT reach a remote endpoint
    bool activated = false;           // leader recognised: entered prefix (LocalCommand) mode
    bool cancelled = false;           // prefix ended without a command (unbound key)
    bool sendLeaderToRemote = false;  // double-leader passthrough requested
    std::optional<Command> command;   // resolved command
};

class LeaderStateMachine {
public:
    explicit LeaderStateMachine(LeaderConfig config = {}, Keymap keymap = Keymap::defaults());

    LeaderOutput onKey(const KeyEvent& ev, std::uint64_t nowNs);
    // Returns true if prefix mode just timed out.
    bool tick(std::uint64_t nowNs);
    void reset();      // drop prefix mode; keys already swallowed stay swallowed until released
    void hardReset();  // also forget swallowed keys (key-ups may have been missed: lock, app deactivation)

    bool pending() const { return pending_; }
    bool hudVisible(std::uint64_t nowNs) const { return pending_ && nowNs - pendingSince_ >= config_.hudDelayNs; }
    const LeaderConfig& config() const { return config_; }
    void setConfig(LeaderConfig c) { config_ = c; }
    Keymap& keymap() { return keymap_; }
    const Keymap& keymap() const { return keymap_; }

private:
    bool isLeaderPress(const KeyEvent& ev) const;
    bool isLeaderRepeat(std::uint32_t mods) const;
    LeaderConfig config_;
    Keymap keymap_;
    bool pending_ = false;
    std::uint64_t pendingSince_ = 0;
    std::uint32_t ignoredMods_ = 0;        // leader-chord modifiers still held since activation
    std::unordered_set<Usage> swallowed_;  // keys whose press was consumed: swallow repeat + release
};

}  // namespace remotewm::input
