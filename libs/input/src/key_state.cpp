#include "remotewm/input/key_state.h"

#include <algorithm>

namespace remotewm::input {

bool PressedStateTracker::keyDown(const SessionId& target, Usage physical, const KeyEvent& sent) {
    auto& s = states_[target];
    if (!s.keys.emplace(physical, sent).second)
        return false;
    s.order.push_back(physical);
    return true;
}

std::optional<KeyEvent> PressedStateTracker::keyUp(const SessionId& target, Usage physical, std::uint64_t timeNs) {
    auto it = states_.find(target);
    if (it == states_.end())
        return std::nullopt;
    auto k = it->second.keys.find(physical);
    if (k == it->second.keys.end())
        return std::nullopt;
    KeyEvent up = k->second;
    up.pressed = false;
    up.repeat = false;
    up.timeNs = timeNs;
    it->second.keys.erase(k);
    std::erase(it->second.order, physical);
    return up;
}

const KeyEvent* PressedStateTracker::sentFor(const SessionId& target, Usage physical) const {
    auto it = states_.find(target);
    if (it == states_.end())
        return nullptr;
    auto k = it->second.keys.find(physical);
    return k == it->second.keys.end() ? nullptr : &k->second;
}

bool PressedStateTracker::buttonDown(const SessionId& target, PointerButton b) {
    auto& s = states_[target];
    if (buttonBit(b) == 0 || (s.buttons & buttonBit(b)))
        return false;
    s.buttons |= buttonBit(b);
    return true;
}

bool PressedStateTracker::buttonUp(const SessionId& target, PointerButton b) {
    auto it = states_.find(target);
    if (it == states_.end() || !(it->second.buttons & buttonBit(b)))
        return false;
    it->second.buttons &= ~buttonBit(b);
    return true;
}

std::uint32_t PressedStateTracker::buttons(const SessionId& target) const {
    auto it = states_.find(target);
    return it == states_.end() ? 0 : it->second.buttons;
}

TargetReleases PressedStateTracker::releaseAll(const SessionId& target, std::uint64_t timeNs) {
    TargetReleases out;
    auto& s = states_[target];
    // Non-modifier keys first (reverse press order), modifiers last, so no key is released "bare" under a
    // different modifier state than the user produced.
    for (int pass = 0; pass < 2; ++pass) {
        for (auto it = s.order.rbegin(); it != s.order.rend(); ++it) {
            const KeyEvent& sent = s.keys.at(*it);
            if (isModifierKey(sent.usage) != (pass == 1))
                continue;
            KeyEvent up = sent;
            up.pressed = false;
            up.repeat = false;
            up.timeNs = timeNs;
            out.keyUps.push_back(up);
        }
    }
    for (unsigned i = 1; i <= 5; ++i) {
        const auto b = static_cast<PointerButton>(i);
        if (s.buttons & buttonBit(b))
            out.buttonUps.push_back(b);
    }
    s.keys.clear();
    s.order.clear();
    s.buttons = 0;
    out.generation = ++s.generation;
    return out;
}

void PressedStateTracker::forget(const SessionId& target) {
    auto& s = states_[target];
    s.keys.clear();
    s.order.clear();
    s.buttons = 0;
    ++s.generation;
}

bool PressedStateTracker::anyDown(const SessionId& target) const {
    auto it = states_.find(target);
    return it != states_.end() && (!it->second.keys.empty() || it->second.buttons != 0);
}

bool PressedStateTracker::empty() const {
    return std::ranges::all_of(states_,
                               [](const auto& kv) { return kv.second.keys.empty() && kv.second.buttons == 0; });
}

std::size_t PressedStateTracker::keysDown(const SessionId& target) const {
    auto it = states_.find(target);
    return it == states_.end() ? 0 : it->second.keys.size();
}

std::uint64_t PressedStateTracker::generation(const SessionId& target) const {
    auto it = states_.find(target);
    return it == states_.end() ? 0 : it->second.generation;
}

}  // namespace remotewm::input
