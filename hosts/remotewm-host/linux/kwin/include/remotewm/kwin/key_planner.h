// Keyboard injection plan for KWin's fake_input (ADR 0015), testable without a compositor.
//
// The controller sends X11 keysyms (remotewm/seamless/protocol.h KeyInput). fake_input takes evdev key codes
// (keyboard_key, v4) that KWin runs through ITS keymap, or keysyms (keyboard_keysym, v6) that KWin looks up itself.
// KeyPlanner finds a keysym in the seat's XKB keymap (the one KWin uses; wl_keyboard.keymap) and says which modifier
// keys produce its level (Shift for level 2, AltGr = ISO_Level3_Shift for 3, both for 4). KeyInjector turns KeyInput
// events into evdev press/release actions with the X11 agent's rules:
//
//   - character keysyms: the keysym alone decides Shift / AltGr (a held Shift that the character does not want is
//     lifted around it and put back);
//   - other keys (Return, arrows, F-keys): Shift is honoured from KeyInput::modifiers (Shift+Tab, Shift+Left);
//   - Control / Alt / Super reported as held by the controller are pressed around the key when not already held;
//   - modifiers pressed only for one key are released right after the key-down (a fast typist's next key must not
//     inherit them); explicit modifier keys stay down until their key-up;
//   - a key-up releases what the key-down with the same `code` (else keysym) pressed;
//   - releaseAll(): ordinary keys first, modifiers last.
// Keysyms the layout does not have come back as a `keysym` action (fake_input keyboard_keysym).
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/seamless/protocol.h"

struct xkb_context;
struct xkb_keymap;

namespace remotewm::kwin {

// evdev codes (linux/input-event-codes.h) used by the planner.
inline constexpr std::uint32_t kEvLeftShift = 42, kEvRightShift = 54, kEvLeftCtrl = 29, kEvRightCtrl = 97,
                               kEvLeftAlt = 56, kEvRightAlt = 100, kEvLeftMeta = 125, kEvRightMeta = 126;

struct KeyStroke {
    std::uint32_t code = 0;  // evdev code of the key
    bool shift = false;      // the level needs Shift
    bool level3 = false;     // the level needs AltGr (ISO_Level3_Shift)
    bool other = false;      // the level needs a modifier we do not synthesise (e.g. Num Lock): best effort
};

class KeyPlanner {
public:
    KeyPlanner();
    ~KeyPlanner();
    KeyPlanner(const KeyPlanner&) = delete;
    KeyPlanner& operator=(const KeyPlanner&) = delete;
    // The seat keymap in XKB text v1 format. False when it does not compile (the planner then knows no keys).
    bool setKeymap(const std::string& text);
    // RMLVO names (tests, and a fallback when the seat sends no keymap), e.g. ("us", ""), ("de", "nodeadkeys").
    bool setKeymapNames(const std::string& layout, const std::string& variant = {});
    void setLayoutIndex(std::uint32_t index) { layout_ = index; }
    bool valid() const noexcept { return keymap_ != nullptr; }
    // Lowest level first, then lowest key code; nullopt when the keysym is on no key of the layout.
    std::optional<KeyStroke> lookup(std::uint32_t keysym) const;
    // evdev code of the key producing `keysym` at level 1 (modifier keys: Shift_L, ISO_Level3_Shift, ...); 0 if none.
    std::uint32_t plainCode(std::uint32_t keysym) const;

private:
    std::optional<KeyStroke> strokeFor(std::uint32_t keycode, std::uint32_t level) const;
    xkb_context* ctx_ = nullptr;
    xkb_keymap* keymap_ = nullptr;
    std::uint32_t layout_ = 0;
};

struct KeyAction {
    enum class Kind : std::uint8_t { Key, Keysym } kind = Kind::Key;
    std::uint32_t value = 0;  // evdev code (Key) or X11 keysym (Keysym)
    bool down = true;
    bool operator==(const KeyAction&) const = default;
};

bool isModifierKeysym(std::uint32_t keysym) noexcept;
bool isCharacterKeysym(std::uint32_t keysym) noexcept;

class KeyInjector {
public:
    explicit KeyInjector(const KeyPlanner& planner) : planner_(planner) {}
    // Appends the actions for one KeyInput. Returns "" or an error token ("unmapped": the layout lacks the keysym and
    // keysym injection is unavailable).
    std::string key(const seamless::KeyInput& in, bool keysymFallback, std::vector<KeyAction>& out);
    void releaseAll(std::vector<KeyAction>& out);
    bool anyHeld() const noexcept { return !held_.empty(); }

private:
    struct Held {
        std::uint32_t code = 0, keysym = 0;
        KeyAction release;  // what the key-up sends
        bool modifier = false;
    };
    bool modifierHeld(std::uint32_t evA, std::uint32_t evB) const;
    std::vector<std::uint32_t> heldCodes(std::uint32_t evA, std::uint32_t evB) const;
    const KeyPlanner& planner_;
    std::vector<Held> held_;
};

}  // namespace remotewm::kwin
