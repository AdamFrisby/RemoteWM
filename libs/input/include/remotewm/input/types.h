// Core input value types (design §23.3, §28.2). Qt-free.
#pragma once
#include <cstdint>
#include <optional>

#include "remotewm/base/ids.h"

namespace remotewm::input {

// Physical key identity: (HID usage page << 16) | usage id. 0 = no physical key (committed text / IME).
using Usage = std::uint32_t;
constexpr Usage kNoUsage = 0;
constexpr Usage hidKey(std::uint16_t id) { return 0x00070000u | id; }       // Keyboard/Keypad page 0x07
constexpr Usage hidConsumer(std::uint16_t id) { return 0x000C0000u | id; }  // Consumer page 0x0C

namespace key {
constexpr Usage A = hidKey(0x04), B = hidKey(0x05), C = hidKey(0x06), D = hidKey(0x07), E = hidKey(0x08),
                F = hidKey(0x09), G = hidKey(0x0A), H = hidKey(0x0B), I = hidKey(0x0C), J = hidKey(0x0D),
                K = hidKey(0x0E), L = hidKey(0x0F), M = hidKey(0x10), N = hidKey(0x11), O = hidKey(0x12),
                P = hidKey(0x13), Q = hidKey(0x14), R = hidKey(0x15), S = hidKey(0x16), T = hidKey(0x17),
                U = hidKey(0x18), V = hidKey(0x19), W = hidKey(0x1A), X = hidKey(0x1B), Y = hidKey(0x1C),
                Z = hidKey(0x1D);
constexpr Usage Digit1 = hidKey(0x1E), Digit2 = hidKey(0x1F), Digit3 = hidKey(0x20), Digit4 = hidKey(0x21),
                Digit5 = hidKey(0x22), Digit6 = hidKey(0x23), Digit7 = hidKey(0x24), Digit8 = hidKey(0x25),
                Digit9 = hidKey(0x26), Digit0 = hidKey(0x27);
constexpr Usage Enter = hidKey(0x28), Escape = hidKey(0x29), Backspace = hidKey(0x2A), Tab = hidKey(0x2B),
                Space = hidKey(0x2C), Minus = hidKey(0x2D), Equal = hidKey(0x2E), LeftBracket = hidKey(0x2F),
                RightBracket = hidKey(0x30), Backslash = hidKey(0x31), NonUsHash = hidKey(0x32),
                Semicolon = hidKey(0x33), Apostrophe = hidKey(0x34), Grave = hidKey(0x35), Comma = hidKey(0x36),
                Period = hidKey(0x37), Slash = hidKey(0x38), CapsLock = hidKey(0x39);
constexpr Usage F1 = hidKey(0x3A), F2 = hidKey(0x3B), F3 = hidKey(0x3C), F4 = hidKey(0x3D), F5 = hidKey(0x3E),
                F6 = hidKey(0x3F), F7 = hidKey(0x40), F8 = hidKey(0x41), F9 = hidKey(0x42), F10 = hidKey(0x43),
                F11 = hidKey(0x44), F12 = hidKey(0x45), F13 = hidKey(0x68), F24 = hidKey(0x73);
constexpr Usage PrintScreen = hidKey(0x46), ScrollLock = hidKey(0x47), Pause = hidKey(0x48),
                Insert = hidKey(0x49), Home = hidKey(0x4A), PageUp = hidKey(0x4B), Delete = hidKey(0x4C),
                End = hidKey(0x4D), PageDown = hidKey(0x4E), Right = hidKey(0x4F), Left = hidKey(0x50),
                Down = hidKey(0x51), Up = hidKey(0x52);
constexpr Usage NumLock = hidKey(0x53), KpDivide = hidKey(0x54), KpMultiply = hidKey(0x55),
                KpMinus = hidKey(0x56), KpPlus = hidKey(0x57), KpEnter = hidKey(0x58), Kp1 = hidKey(0x59),
                Kp0 = hidKey(0x62), KpDecimal = hidKey(0x63), NonUsBackslash = hidKey(0x64),
                Menu = hidKey(0x65), Power = hidKey(0x66);
constexpr Usage Mute = hidKey(0x7F), VolumeUp = hidKey(0x80), VolumeDown = hidKey(0x81);
constexpr Usage IntlRo = hidKey(0x87), KanaMode = hidKey(0x88), IntlYen = hidKey(0x89), Henkan = hidKey(0x8A),
                Muhenkan = hidKey(0x8B), Lang1 = hidKey(0x90), Lang2 = hidKey(0x91);
constexpr Usage LeftCtrl = hidKey(0xE0), LeftShift = hidKey(0xE1), LeftAlt = hidKey(0xE2), LeftGui = hidKey(0xE3),
                RightCtrl = hidKey(0xE4), RightShift = hidKey(0xE5), RightAlt = hidKey(0xE6),
                RightGui = hidKey(0xE7);
constexpr Usage MediaPlayPause = hidConsumer(0xCD), MediaStop = hidConsumer(0xB7), MediaNext = hidConsumer(0xB5),
                MediaPrev = hidConsumer(0xB6), ConsumerMute = hidConsumer(0xE2), ConsumerVolUp = hidConsumer(0xE9),
                ConsumerVolDown = hidConsumer(0xEA), BrowserHome = hidConsumer(0x223),
                BrowserBack = hidConsumer(0x224), BrowserForward = hidConsumer(0x225),
                BrowserRefresh = hidConsumer(0x227), BrowserSearch = hidConsumer(0x221),
                LaunchMail = hidConsumer(0x18A), LaunchCalculator = hidConsumer(0x192);
}  // namespace key

// Logical modifier bitmask (KeyboardEvent.active_modifiers).
enum Mod : std::uint32_t {
    ModNone = 0,
    ModShift = 1u << 0,
    ModCtrl = 1u << 1,
    ModAlt = 1u << 2,    // Alt / Option
    ModSuper = 1u << 3,  // Super / Windows / Command
    ModAltGr = 1u << 4,  // ISO Level3 (adapter normalises Windows Ctrl+Alt AltGr to this)
    ModCapsLock = 1u << 5,
    ModNumLock = 1u << 6,
};
constexpr std::uint32_t kChordModMask = ModShift | ModCtrl | ModAlt | ModSuper | ModAltGr;
constexpr std::uint32_t kCommandModMask = ModCtrl | ModAlt | ModSuper;  // modifiers that make a key a shortcut

// Modifier bit contributed by a modifier key usage (0 for non-modifier keys). RightAlt reports ModAlt.
std::uint32_t modifierBitFor(Usage usage) noexcept;
inline bool isModifierKey(Usage usage) noexcept { return modifierBitFor(usage) != 0; }

struct KeyEvent {
    Usage usage = kNoUsage;              // physical_usage; 0 for committed text (IME/dead-key result)
    std::uint32_t platformScancode = 0;  // controller-native scancode, informational
    char32_t unicode = 0;                // unicode_scalar produced by this key in the controller layout; 0 if none
    bool pressed = false;
    bool repeat = false;
    bool deadKey = false;                // key is a dead key; unicode holds the combining mark (e.g. U+0301)
    std::uint32_t modifiers = 0;         // Mod bitmask active for this event
    std::uint64_t timeNs = 0;            // monotonic
    bool operator==(const KeyEvent&) const = default;
};

enum class PointerButton : std::uint8_t { None = 0, Left, Middle, Right, Back, Forward };
constexpr std::uint32_t buttonBit(PointerButton b) { return b == PointerButton::None ? 0u : 1u << (static_cast<unsigned>(b) - 1); }

struct PointerEvent {
    enum class Kind : std::uint8_t { Move, Button, Wheel };
    Kind kind = Kind::Move;
    std::int32_t x = 0, y = 0;      // remote framebuffer pixel (after §13.2 transform by the layout module)
    std::int32_t dx = 0, dy = 0;    // relative motion (relative mode)
    PointerButton button = PointerButton::None;
    bool pressed = false;
    std::int32_t wheelX = 0, wheelY = 0;  // 120 units per notch; +Y = away from user (scroll up), +X = right
    std::optional<SessionId> over;        // session tile under the pointer; nullopt = local chrome / nothing
    bool insideContent = true;            // inside the tile's content rectangle (§13.2)
    std::uint64_t timeNs = 0;
    bool operator==(const PointerEvent&) const = default;
};

enum class TargetOs : std::uint8_t { Windows, Linux, MacOs };
enum class Protocol : std::uint8_t { Rdp, Rfb };
// §12.8. Combined: physical events for every key that has a usage, Unicode path for committed text (usage==0).
enum class KeyboardMode : std::uint8_t { Physical, Text, Combined };

}  // namespace remotewm::input
