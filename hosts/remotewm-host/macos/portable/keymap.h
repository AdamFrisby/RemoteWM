// Portable (Linux-testable) keyboard model of the macOS remotewm-host backend.
//
// The engine hands the backend X11 keysyms (remotewm/seamless/protocol.h KeyInput). macOS injection needs a virtual key
// code (Carbon kVK_*, HIToolbox/Events.h) plus CGEventFlags, or, for characters the current layout cannot type, a
// Unicode string (CGEventKeyboardSetUnicodeString). Everything that does not need a macOS API lives here:
//
//   - the layout-independent keys (function, navigation, keypad, modifiers) as a fixed table (specialKey);
//   - the character keys of the CURRENT layout as a reverse map codepoint -> key strokes (LayoutMap), built from a
//     translate callback that the macOS side implements with UCKeyTranslate over the TISInputSource's 'uchr' data
//     (keyboard_layout.mm). Dead keys are followed: a character reachable only as dead key + base key (e.g. 'é' on
//     U.S. = Option-E, E) maps to a two-stroke sequence;
//   - the KeyPlanner, which turns one KeyInput into the exact list of CGEvents to post (modifier presses around a
//     key, held-key bookkeeping, releases by physical code), mirroring the Windows backend's rules so that a
//     controller cannot tell the platforms apart.
//
// Modifier mapping (documented in macos/README.md): protocol Shift = Shift, Control = Control, Alt = Option,
// Super = Command. Keysyms Super_L/R, Meta_L/R = Command, Alt_L/R = Option, ISO_Level3_Shift / Mode_switch = right
// Option (the macOS "AltGr").
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/seamless/protocol.h"

namespace remotewm::host::mac {

// ---- Carbon virtual key codes (HIToolbox/Events.h, "kVK_*"). Values copied from the SDK header; the ANSI codes
// name key POSITIONS on a U.S. keyboard, the layout decides what they type. ---------------------------------------
namespace vk {
inline constexpr std::uint16_t ANSI_A = 0x00, ANSI_S = 0x01, ANSI_D = 0x02, ANSI_F = 0x03, ANSI_H = 0x04, ANSI_G = 0x05,
                               ANSI_Z = 0x06, ANSI_X = 0x07, ANSI_C = 0x08, ANSI_V = 0x09, ISO_Section = 0x0A, ANSI_B = 0x0B,
                               ANSI_Q = 0x0C, ANSI_W = 0x0D, ANSI_E = 0x0E, ANSI_R = 0x0F, ANSI_Y = 0x10, ANSI_T = 0x11,
                               ANSI_1 = 0x12, ANSI_2 = 0x13, ANSI_3 = 0x14, ANSI_4 = 0x15, ANSI_6 = 0x16, ANSI_5 = 0x17,
                               ANSI_Equal = 0x18, ANSI_9 = 0x19, ANSI_7 = 0x1A, ANSI_Minus = 0x1B, ANSI_8 = 0x1C,
                               ANSI_0 = 0x1D, ANSI_RightBracket = 0x1E, ANSI_O = 0x1F, ANSI_U = 0x20, ANSI_LeftBracket = 0x21,
                               ANSI_I = 0x22, ANSI_P = 0x23, Return = 0x24, ANSI_L = 0x25, ANSI_J = 0x26, ANSI_Quote = 0x27,
                               ANSI_K = 0x28, ANSI_Semicolon = 0x29, ANSI_Backslash = 0x2A, ANSI_Comma = 0x2B,
                               ANSI_Slash = 0x2C, ANSI_N = 0x2D, ANSI_M = 0x2E, ANSI_Period = 0x2F, Tab = 0x30, Space = 0x31,
                               ANSI_Grave = 0x32, Delete = 0x33, Escape = 0x35, RightCommand = 0x36, Command = 0x37,
                               Shift = 0x38, CapsLock = 0x39, Option = 0x3A, Control = 0x3B, RightShift = 0x3C,
                               RightOption = 0x3D, RightControl = 0x3E, Function = 0x3F, F17 = 0x40, ANSI_KeypadDecimal = 0x41,
                               ANSI_KeypadMultiply = 0x43, ANSI_KeypadPlus = 0x45, ANSI_KeypadClear = 0x47, VolumeUp = 0x48,
                               VolumeDown = 0x49, Mute = 0x4A, ANSI_KeypadDivide = 0x4B, ANSI_KeypadEnter = 0x4C,
                               ANSI_KeypadMinus = 0x4E, F18 = 0x4F, F19 = 0x50, ANSI_KeypadEquals = 0x51, ANSI_Keypad0 = 0x52,
                               ANSI_Keypad1 = 0x53, ANSI_Keypad2 = 0x54, ANSI_Keypad3 = 0x55, ANSI_Keypad4 = 0x56,
                               ANSI_Keypad5 = 0x57, ANSI_Keypad6 = 0x58, ANSI_Keypad7 = 0x59, F20 = 0x5A, ANSI_Keypad8 = 0x5B,
                               ANSI_Keypad9 = 0x5C, JIS_Yen = 0x5D, JIS_Underscore = 0x5E, JIS_KeypadComma = 0x5F, F5 = 0x60,
                               F6 = 0x61, F7 = 0x62, F3 = 0x63, F8 = 0x64, F9 = 0x65, JIS_Eisu = 0x66, F11 = 0x67,
                               JIS_Kana = 0x68, F13 = 0x69, F16 = 0x6A, F14 = 0x6B, F10 = 0x6D, ContextualMenu = 0x6E,
                               F12 = 0x6F, F15 = 0x71, Help = 0x72, Home = 0x73, PageUp = 0x74, ForwardDelete = 0x75, F4 = 0x76,
                               End = 0x77, F2 = 0x78, PageDown = 0x79, F1 = 0x7A, LeftArrow = 0x7B, RightArrow = 0x7C,
                               DownArrow = 0x7D, UpArrow = 0x7E;
}  // namespace vk

// ---- CGEventFlags (CoreGraphics CGEventTypes.h) and the device-dependent bits (IOKit IOLLEvent.h NX_DEVICE*) that
// a physical keyboard sets as well; some apps tell left from right by them. -------------------------------------
namespace flag {
inline constexpr std::uint64_t AlphaShift = 0x00010000, Shift = 0x00020000, Control = 0x00040000, Option = 0x00080000,
                               Command = 0x00100000, NumericPad = 0x00200000, Help = 0x00400000, SecondaryFn = 0x00800000;
inline constexpr std::uint64_t DevLControl = 0x00000001, DevLShift = 0x00000002, DevRShift = 0x00000004,
                               DevLCommand = 0x00000008, DevRCommand = 0x00000010, DevLOption = 0x00000020,
                               DevROption = 0x00000040, DevRControl = 0x00002000;
// Carbon modifier bits (Events.h shiftKey / optionKey ...) as UCKeyTranslate wants them: (carbon >> 8) & 0xff.
inline constexpr std::uint32_t UcShift = 0x02, UcOption = 0x08, UcControl = 0x10, UcCapsLock = 0x04;
}  // namespace flag

// A layout-independent key.
struct SpecialKey {
    std::uint16_t vk = 0;
    std::uint64_t modifierFlags = 0;  // != 0: the key is a modifier; the flags it sets while held (incl. device bit)
    std::uint64_t extraFlags = 0;     // flags a physical key adds to its own events (keypad: NumericPad, arrows: Fn)
    bool lock = false;                // Caps Lock / Num Lock (Clear): never held, always tapped
};
std::optional<SpecialKey> specialKey(std::uint32_t keysym);

// The Unicode code point a character keysym stands for (0 = not a character keysym). Latin-1 keysyms are their
// code points, 0x01000000 + U is Unicode; the legacy keysym blocks (Latin-2..Greek...) are not mapped.
std::uint32_t keysymToCodepoint(std::uint32_t keysym);
// UTF-16 code units of a code point (empty for surrogates / out of range).
std::u16string utf16(std::uint32_t codepoint);

// ---- reverse layout map -----------------------------------------------------------------------------------------
// The modifier combinations a character may need, in order of preference.
enum class LayoutMods : std::uint8_t { None = 0, Shift = 1, Option = 2, ShiftOption = 3 };
std::uint64_t layoutModsFlags(LayoutMods m);       // CGEventFlags for the combination (left-hand keys)
std::uint32_t layoutModsCarbon(LayoutMods m);      // UCKeyTranslate modifierKeyState for the combination

struct Stroke {
    std::uint16_t vk = 0;
    LayoutMods mods = LayoutMods::None;
    bool operator==(const Stroke&) const = default;
};

// UCKeyTranslate stand-in: the characters key `vk` with `mods` types given the incoming dead-key state, and the
// dead-key state afterwards (non-zero = the key was a dead key and typed nothing yet).
struct Translation {
    std::u16string text;
    std::uint32_t deadState = 0;
};
using TranslateFn = std::function<Translation(std::uint16_t vk, LayoutMods mods, std::uint32_t deadState)>;

class LayoutMap {
public:
    // Probes every character key (virtual keys 0x00..0x7F except the layout-independent ones and the keypad,
    // which is probed last so the main block wins) with the four modifier combinations, then every dead key
    // followed by every key. Characters typed by one stroke always win over dead-key sequences; among equal
    // lengths the first found (fewer modifiers, lower key code) wins.
    static LayoutMap build(const TranslateFn& translate);
    // 1 stroke (direct), 2 strokes (dead key, then base key) or empty (not typeable on this layout).
    std::vector<Stroke> find(std::uint32_t codepoint) const;
    std::size_t size() const noexcept { return map_.size(); }

private:
    std::map<std::uint32_t, std::vector<Stroke>> map_;
};

// ---- planner ----------------------------------------------------------------------------------------------------
// One event to post: a key event (vk, down/up, flags) or a Unicode text event pair (down+up of key 0 carrying
// `text` via CGEventKeyboardSetUnicodeString).
struct KeyEvent {
    enum class Kind : std::uint8_t { Key, Text } kind = Kind::Key;
    std::uint16_t vk = 0;
    bool down = true;
    std::uint64_t flags = 0;
    std::u16string text;
    bool operator==(const KeyEvent&) const = default;
};

class KeyPlanner {
public:
    // Result: "" + events, or a protocol error token ("unsupported_key").
    struct Plan {
        std::string error;
        std::vector<KeyEvent> events;
    };
    Plan press(const seamless::KeyInput& in, const LayoutMap& layout);
    Plan release(const seamless::KeyInput& in);
    // Releases everything held: ordinary keys first, modifiers last.
    std::vector<KeyEvent> releaseAll();
    // Flags of the modifiers this planner holds right now.
    std::uint64_t heldFlags() const noexcept;
    std::size_t heldCount() const noexcept { return held_.size(); }

private:
    struct Held {
        std::uint32_t code = 0, keysym = 0;
        std::uint16_t vk = 0;
        std::uint64_t modifierFlags = 0, extraFlags = 0;
    };
    std::vector<Held> held_;
};

}  // namespace remotewm::host::mac
