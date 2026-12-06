// Key identity tables: USB HID usage <-> evdev/XKB <-> Qt native scancode (Linux) <-> RDP scancode set 1
// <-> X11 keysym (RFB). Written from the public specs (USB HID Usage Tables 1.x, MS scancode set 1,
// RFC 6143 §7.5.4 / X11 keysymdef values).
#pragma once
#include <cstdint>
#include <optional>
#include <span>

#include "remotewm/input/types.h"

namespace remotewm::input {

enum KeyFlags : std::uint8_t {
    KeyExtended = 1,   // RDP/set-1 E0 prefix
    KeyExtended1 = 2,  // set-1 E1 prefix (Pause): sent as 0x1D with KBDFLAGS_EXTENDED1, then the code
    KeyPrintable = 4,  // produces text in a US layout (base/shifted valid)
    KeyKeypad = 8,
    KeyModifier = 16,
};

struct KeyInfo {
    Usage usage;
    std::uint16_t evdev;       // Linux input event code (KEY_*); XKB keycode = evdev + 8
    std::uint8_t rdpScancode;  // set 1 make code, 0 = none
    std::uint8_t flags;
    std::uint32_t keysym;      // X11 keysym for non-printable keys; 0 for printable keys
    char base;                 // US-layout character, unshifted (printable keys)
    char shifted;              // US-layout character, shifted
    const char* name;
};

std::span<const KeyInfo> keyTable() noexcept;
const KeyInfo* keyInfo(Usage usage) noexcept;

constexpr std::uint32_t kXkbEvdevOffset = 8;
std::optional<std::uint16_t> usageToEvdev(Usage usage) noexcept;
Usage evdevToUsage(std::uint16_t evdev) noexcept;  // kNoUsage if unknown
std::optional<std::uint32_t> usageToXkbKeycode(Usage usage) noexcept;
Usage xkbKeycodeToUsage(std::uint32_t keycode) noexcept;
// Qt QKeyEvent::nativeScanCode() on Linux (xcb and wayland) is the XKB keycode (evdev + 8).
std::optional<std::uint32_t> usageToQtNativeScancodeLinux(Usage usage) noexcept;
Usage qtNativeScancodeLinuxToUsage(std::uint32_t scancode) noexcept;

struct RdpScancode {
    std::uint8_t code = 0;
    bool extended = false;
    bool extended1 = false;
    bool operator==(const RdpScancode&) const = default;
};
std::optional<RdpScancode> usageToRdpScancode(Usage usage) noexcept;
Usage rdpScancodeToUsage(std::uint8_t code, bool extended) noexcept;

// Keysym of a non-printable key (function/navigation/keypad/modifier/media). 0 for printable or unknown keys.
std::uint32_t usageToKeysym(Usage usage) noexcept;
Usage keysymToUsage(std::uint32_t keysym) noexcept;  // non-printable keysyms only
// RFC 6143 rule: Latin-1 maps 1:1, other scalars are 0x01000000 | scalar; C0 controls map to their function keysyms.
// Returns 0 for invalid scalars (surrogates, > U+10FFFF, unmapped controls).
std::uint32_t unicodeToKeysym(char32_t scalar) noexcept;
// Dead keysym (XK_dead_*) for a combining mark, 0 if none.
std::uint32_t combiningMarkToDeadKeysym(char32_t mark) noexcept;
// US-layout fallback character for a printable key (0 if not printable).
char32_t usLayoutChar(Usage usage, bool shift) noexcept;

}  // namespace remotewm::input
