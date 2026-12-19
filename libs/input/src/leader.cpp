#include "remotewm/input/leader.h"

#include <algorithm>

namespace remotewm::input {

const std::string* Command::arg(std::string_view name) const {
    for (const auto& a : args)
        if (a.first == name)
            return &a.second;
    return nullptr;
}

Keymap Keymap::defaults() {
    using namespace key;
    Keymap m;
    auto b = [&](Usage k, std::uint32_t mods, const char* id,
                 std::vector<std::pair<std::string, std::string>> args = {}) {
        m.bind({k, mods}, Command{id, std::move(args)});
    };
    static constexpr Usage digits[9] = {Digit1, Digit2, Digit3, Digit4, Digit5, Digit6, Digit7, Digit8, Digit9};
    for (int i = 0; i < 9; ++i) {
        b(digits[i], 0, cmd::TileFocusSlot, {{"slot", std::to_string(i + 1)}});
        b(digits[i], ModShift, cmd::WorkspaceActivate, {{"slot", std::to_string(i + 1)}});
    }
    struct Dir {
        Usage letter, arrow;
        const char* name;
    };
    static constexpr Dir dirs[4] = {{H, Left, "left"}, {J, Down, "down"}, {K, Up, "up"}, {L, Right, "right"}};
    for (const auto& d : dirs) {
        b(d.letter, 0, cmd::TileFocusDirection, {{"direction", d.name}});
        b(d.arrow, 0, cmd::TileFocusDirection, {{"direction", d.name}});
        b(d.letter, ModShift, cmd::TileSwap, {{"direction", d.name}});
        b(d.arrow, ModShift, cmd::TileSwap, {{"direction", d.name}});
        b(d.letter, ModCtrl, cmd::TileResize, {{"direction", d.name}});
        b(d.arrow, ModCtrl, cmd::TileResize, {{"direction", d.name}});
    }
    b(Grave, 0, cmd::TileFocusPrevious);
    b(Tab, 0, cmd::TileFocusCycleRecent);
    b(Space, 0, cmd::WorkspaceOverview);
    b(P, 0, cmd::PaletteOpen);
    b(Digit0, 0, cmd::InputFocusClear);
    b(Escape, 0, cmd::SecurityInputRelease);
    b(Enter, 0, cmd::TileZoomToggle);
    b(Z, 0, cmd::TilePeek);
    b(M, 0, cmd::TileMove);
    b(I, 0, cmd::TilePipToggle);
    b(F, 0, cmd::TileFitToggle);
    // §12.2 lists <Leader> Shift+L for both "swap right" and "lock/unlock workspace editing". The directional
    // grammar keeps Shift+L; edit lock uses Ctrl+Shift+L by default (rebindable).
    b(L, ModCtrl | ModShift, cmd::WorkspaceEditToggle);
    b(W, 0, cmd::SessionWake);
    b(R, 0, cmd::SessionReconnect);
    b(D, 0, cmd::SessionDisconnect);
    b(E, 0, cmd::SessionInspect);
    b(Q, 0, cmd::SessionOutputToggle);
    b(S, 0, cmd::SessionSpecialKeySend);
    b(G, 0, cmd::ProjectionInspect);
    b(A, 0, cmd::AudioFollowFocus);
    b(A, ModShift, cmd::AudioPinToggle);
    b(U, 0, cmd::AudioMuteAll);
    b(C, 0, cmd::ClipboardHistory);
    b(V, 0, cmd::ClipboardPaste);
    return m;
}

void Keymap::bind(KeyChord chord, Command command) {
    chord.mods &= kChordModMask;
    for (auto& kb : bindings_)
        if (kb.chord == chord) {
            kb.command = std::move(command);
            return;
        }
    bindings_.push_back({chord, std::move(command)});
}

bool Keymap::unbind(KeyChord chord) {
    chord.mods &= kChordModMask;
    return std::erase_if(bindings_, [&](const KeyBinding& kb) { return kb.chord == chord; }) > 0;
}

const Command* Keymap::lookup(KeyChord chord) const {
    chord.mods &= kChordModMask;
    for (const auto& kb : bindings_)
        if (kb.chord == chord)
            return &kb.command;
    return nullptr;
}

std::vector<KeyChord> Keymap::chordsFor(std::string_view commandId) const {
    std::vector<KeyChord> out;
    for (const auto& kb : bindings_)
        if (kb.command.id == commandId)
            out.push_back(kb.chord);
    return out;
}

LeaderStateMachine::LeaderStateMachine(LeaderConfig config, Keymap keymap)
    : config_(config), keymap_(std::move(keymap)) {}

bool LeaderStateMachine::isLeaderPress(const KeyEvent& ev) const {
    if (!ev.pressed || ev.usage == kNoUsage || ev.usage != config_.leader.key)
        return false;
    const std::uint32_t own = modifierBitFor(ev.usage);
    // Physical Meta presses carry ModSuper (normalised state after the press). Only the
    // shell's completed, unmodified tap may start a Meta Leader, never a forwarded chord.
    if (own == ModSuper && !config_.leader.mods && (ev.modifiers & ModSuper))
        return false;
    return ((ev.modifiers & kChordModMask) & ~own) == (config_.leader.mods & ~own);
}

// The Leader key pressed while the prefix is pending. `mods` are the modifiers that count for this press (chord
// modifiers still held since activation are already removed).
//  - Leader without modifiers (F13, CapsLock): the key itself is the whole chord, so a second press is
//    <Leader><Leader> when that pass-through is enabled; when it is disabled the key resolves through the keymap.
//  - Leader with modifiers (Ctrl+Space): the chord pressed afresh (modifiers released and pressed again) is
//    <Leader><Leader>. The bare key is an ordinary binding key (<Leader> Space) and only falls back to the
//    pass-through when nothing is bound to it, so a binding on the Leader key stays reachable.
bool LeaderStateMachine::isLeaderRepeat(std::uint32_t mods) const {
    const std::uint32_t chordMods = config_.leader.mods & kChordModMask;
    if (chordMods == 0)
        return mods == 0 && (config_.doubleLeaderSendsLeader || !keymap_.lookup({config_.leader.key, 0}));
    if (mods == chordMods)
        return true;
    return mods == 0 && !keymap_.lookup({config_.leader.key, 0});
}

void LeaderStateMachine::reset() {
    pending_ = false;
    ignoredMods_ = 0;
}

void LeaderStateMachine::hardReset() {
    reset();
    swallowed_.clear();
}

bool LeaderStateMachine::tick(std::uint64_t nowNs) {
    if (pending_ && nowNs - pendingSince_ >= config_.timeoutNs) {
        reset();
        return true;
    }
    return false;
}

LeaderOutput LeaderStateMachine::onKey(const KeyEvent& ev, std::uint64_t nowNs) {
    LeaderOutput out;
    if (tick(nowNs))
        out.cancelled = true;

    if (!ev.pressed) {
        if (ev.usage != kNoUsage && swallowed_.erase(ev.usage) > 0) {
            out.consumed = true;
        } else if (pending_) {
            ignoredMods_ &= ~modifierBitFor(ev.usage);  // chord modifier physically released
        }
        return out;
    }
    if (ev.usage != kNoUsage && swallowed_.contains(ev.usage)) {  // auto-repeat (or duplicate) of a local key
        out.consumed = true;
        return out;
    }
    if (ev.repeat && !pending_)
        return out;  // repeats never start a prefix

    if (!pending_) {
        if (!isLeaderPress(ev))
            return out;
        pending_ = true;
        pendingSince_ = nowNs;
        ignoredMods_ = config_.leader.mods & kChordModMask;
        swallowed_.insert(ev.usage);
        out.consumed = out.activated = true;
        out.cancelled = false;
        return out;
    }

    // Prefix mode: everything is local.
    out.consumed = true;
    if (ev.usage == kNoUsage)
        return out;  // committed text never leaks to the remote while pending
    swallowed_.insert(ev.usage);
    if (ev.repeat)
        return out;
    if (isModifierKey(ev.usage) && !isLeaderPress(ev)) {
        ignoredMods_ &= ~modifierBitFor(ev.usage);  // freshly pressed: counts for the binding
        return out;
    }
    const std::uint32_t mods = (ev.modifiers & kChordModMask) & ~ignoredMods_;
    if (ev.usage == key::Escape) {
        // Guaranteed, not rebindable (§12.1, INP-003).
        out.command = Command{cmd::SecurityInputRelease, {}};
    } else if (ev.usage == config_.leader.key && isLeaderRepeat(mods)) {
        if (config_.doubleLeaderSendsLeader)
            out.sendLeaderToRemote = true;
        else
            out.cancelled = true;
    } else if (const Command* c = keymap_.lookup({ev.usage, mods})) {
        out.command = *c;
    } else {
        out.cancelled = true;
    }
    reset();
    return out;
}

}  // namespace remotewm::input
