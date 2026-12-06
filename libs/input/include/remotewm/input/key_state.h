// Per-target pressed-state tracker (design §28.3): "per-session keys believed down" + pointer buttons.
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "remotewm/input/types.h"

namespace remotewm::input {

struct TargetReleases {
    std::vector<KeyEvent> keyUps;         // release events mirroring the events that were sent as presses
    std::vector<PointerButton> buttonUps;
    std::uint64_t generation = 0;         // release generation after this releaseAll
};

class PressedStateTracker {
public:
    // Record a key press sent to `target`. `physical` is the controller key; `sent` the (translated) event.
    // Returns false if the physical key is already down on that target (duplicate press must not be re-sent).
    bool keyDown(const SessionId& target, Usage physical, const KeyEvent& sent);
    // Returns the release event to send (same usage/unicode as the press), or nullopt if the key is not down
    // on this target (a key-up without a key-down MUST NOT be delivered).
    std::optional<KeyEvent> keyUp(const SessionId& target, Usage physical, std::uint64_t timeNs);
    const KeyEvent* sentFor(const SessionId& target, Usage physical) const;

    bool buttonDown(const SessionId& target, PointerButton b);  // false if already down
    bool buttonUp(const SessionId& target, PointerButton b);    // false if not down
    std::uint32_t buttons(const SessionId& target) const;

    // Compute releases for everything held on `target` (modifiers released last), clear it, bump generation.
    TargetReleases releaseAll(const SessionId& target, std::uint64_t timeNs);
    // Forget state without producing releases (worker crash: nothing can be delivered). Bumps generation.
    void forget(const SessionId& target);

    bool anyDown(const SessionId& target) const;
    bool empty() const;  // nothing held on any target
    std::size_t keysDown(const SessionId& target) const;
    std::uint64_t generation(const SessionId& target) const;

private:
    struct State {
        std::map<Usage, KeyEvent> keys;  // physical usage -> sent press
        std::vector<Usage> order;        // press order
        std::uint32_t buttons = 0;
        std::uint64_t generation = 0;
    };
    std::unordered_map<SessionId, State> states_;
};

}  // namespace remotewm::input
