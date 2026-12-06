#include "remotewm/input/keymap.h"

#include <array>

namespace remotewm::input {
namespace {

constexpr std::uint8_t E = KeyExtended, P = KeyPrintable, KP = KeyKeypad, M = KeyModifier;
constexpr std::uint32_t XF86 = 0x1008FF00u;

#define K(id) hidKey(id)
#define C(id) hidConsumer(id)
// usage, evdev, set1, flags, keysym, base, shifted, name
constexpr KeyInfo kTable[] = {
    {K(0x04), 30, 0x1E, P, 0, 'a', 'A', "A"},
    {K(0x05), 48, 0x30, P, 0, 'b', 'B', "B"},
    {K(0x06), 46, 0x2E, P, 0, 'c', 'C', "C"},
    {K(0x07), 32, 0x20, P, 0, 'd', 'D', "D"},
    {K(0x08), 18, 0x12, P, 0, 'e', 'E', "E"},
    {K(0x09), 33, 0x21, P, 0, 'f', 'F', "F"},
    {K(0x0A), 34, 0x22, P, 0, 'g', 'G', "G"},
    {K(0x0B), 35, 0x23, P, 0, 'h', 'H', "H"},
    {K(0x0C), 23, 0x17, P, 0, 'i', 'I', "I"},
    {K(0x0D), 36, 0x24, P, 0, 'j', 'J', "J"},
    {K(0x0E), 37, 0x25, P, 0, 'k', 'K', "K"},
    {K(0x0F), 38, 0x26, P, 0, 'l', 'L', "L"},
    {K(0x10), 50, 0x32, P, 0, 'm', 'M', "M"},
    {K(0x11), 49, 0x31, P, 0, 'n', 'N', "N"},
    {K(0x12), 24, 0x18, P, 0, 'o', 'O', "O"},
    {K(0x13), 25, 0x19, P, 0, 'p', 'P', "P"},
    {K(0x14), 16, 0x10, P, 0, 'q', 'Q', "Q"},
    {K(0x15), 19, 0x13, P, 0, 'r', 'R', "R"},
    {K(0x16), 31, 0x1F, P, 0, 's', 'S', "S"},
    {K(0x17), 20, 0x14, P, 0, 't', 'T', "T"},
    {K(0x18), 22, 0x16, P, 0, 'u', 'U', "U"},
    {K(0x19), 47, 0x2F, P, 0, 'v', 'V', "V"},
    {K(0x1A), 17, 0x11, P, 0, 'w', 'W', "W"},
    {K(0x1B), 45, 0x2D, P, 0, 'x', 'X', "X"},
    {K(0x1C), 21, 0x15, P, 0, 'y', 'Y', "Y"},
    {K(0x1D), 44, 0x2C, P, 0, 'z', 'Z', "Z"},
    {K(0x1E), 2, 0x02, P, 0, '1', '!', "1"},
    {K(0x1F), 3, 0x03, P, 0, '2', '@', "2"},
    {K(0x20), 4, 0x04, P, 0, '3', '#', "3"},
    {K(0x21), 5, 0x05, P, 0, '4', '$', "4"},
    {K(0x22), 6, 0x06, P, 0, '5', '%', "5"},
    {K(0x23), 7, 0x07, P, 0, '6', '^', "6"},
    {K(0x24), 8, 0x08, P, 0, '7', '&', "7"},
    {K(0x25), 9, 0x09, P, 0, '8', '*', "8"},
    {K(0x26), 10, 0x0A, P, 0, '9', '(', "9"},
    {K(0x27), 11, 0x0B, P, 0, '0', ')', "0"},
    {K(0x28), 28, 0x1C, 0, 0xFF0D, 0, 0, "Enter"},
    {K(0x29), 1, 0x01, 0, 0xFF1B, 0, 0, "Esc"},
    {K(0x2A), 14, 0x0E, 0, 0xFF08, 0, 0, "Backspace"},
    {K(0x2B), 15, 0x0F, 0, 0xFF09, 0, 0, "Tab"},
    {K(0x2C), 57, 0x39, P, 0, ' ', ' ', "Space"},
    {K(0x2D), 12, 0x0C, P, 0, '-', '_', "Minus"},
    {K(0x2E), 13, 0x0D, P, 0, '=', '+', "Equal"},
    {K(0x2F), 26, 0x1A, P, 0, '[', '{', "LeftBracket"},
    {K(0x30), 27, 0x1B, P, 0, ']', '}', "RightBracket"},
    {K(0x31), 43, 0x2B, P, 0, '\\', '|', "Backslash"},
    {K(0x32), 43, 0x2B, P, 0, '#', '~', "NonUsHash"},  // shares position code with Backslash (ISO)
    {K(0x33), 39, 0x27, P, 0, ';', ':', "Semicolon"},
    {K(0x34), 40, 0x28, P, 0, '\'', '"', "Apostrophe"},
    {K(0x35), 41, 0x29, P, 0, '`', '~', "Backtick"},
    {K(0x36), 51, 0x33, P, 0, ',', '<', "Comma"},
    {K(0x37), 52, 0x34, P, 0, '.', '>', "Period"},
    {K(0x38), 53, 0x35, P, 0, '/', '?', "Slash"},
    {K(0x39), 58, 0x3A, 0, 0xFFE5, 0, 0, "CapsLock"},
    {K(0x3A), 59, 0x3B, 0, 0xFFBE, 0, 0, "F1"},
    {K(0x3B), 60, 0x3C, 0, 0xFFBF, 0, 0, "F2"},
    {K(0x3C), 61, 0x3D, 0, 0xFFC0, 0, 0, "F3"},
    {K(0x3D), 62, 0x3E, 0, 0xFFC1, 0, 0, "F4"},
    {K(0x3E), 63, 0x3F, 0, 0xFFC2, 0, 0, "F5"},
    {K(0x3F), 64, 0x40, 0, 0xFFC3, 0, 0, "F6"},
    {K(0x40), 65, 0x41, 0, 0xFFC4, 0, 0, "F7"},
    {K(0x41), 66, 0x42, 0, 0xFFC5, 0, 0, "F8"},
    {K(0x42), 67, 0x43, 0, 0xFFC6, 0, 0, "F9"},
    {K(0x43), 68, 0x44, 0, 0xFFC7, 0, 0, "F10"},
    {K(0x44), 87, 0x57, 0, 0xFFC8, 0, 0, "F11"},
    {K(0x45), 88, 0x58, 0, 0xFFC9, 0, 0, "F12"},
    {K(0x46), 99, 0x37, E, 0xFF61, 0, 0, "PrintScreen"},
    {K(0x47), 70, 0x46, 0, 0xFF14, 0, 0, "ScrollLock"},
    {K(0x48), 119, 0x45, KeyExtended1, 0xFF13, 0, 0, "Pause"},
    {K(0x49), 110, 0x52, E, 0xFF63, 0, 0, "Insert"},
    {K(0x4A), 102, 0x47, E, 0xFF50, 0, 0, "Home"},
    {K(0x4B), 104, 0x49, E, 0xFF55, 0, 0, "PageUp"},
    {K(0x4C), 111, 0x53, E, 0xFFFF, 0, 0, "Delete"},
    {K(0x4D), 107, 0x4F, E, 0xFF57, 0, 0, "End"},
    {K(0x4E), 109, 0x51, E, 0xFF56, 0, 0, "PageDown"},
    {K(0x4F), 106, 0x4D, E, 0xFF53, 0, 0, "Right"},
    {K(0x50), 105, 0x4B, E, 0xFF51, 0, 0, "Left"},
    {K(0x51), 108, 0x50, E, 0xFF54, 0, 0, "Down"},
    {K(0x52), 103, 0x48, E, 0xFF52, 0, 0, "Up"},
    {K(0x53), 69, 0x45, KP, 0xFF7F, 0, 0, "NumLock"},
    {K(0x54), 98, 0x35, KP | E, 0xFFAF, '/', '/', "KpDivide"},
    {K(0x55), 55, 0x37, KP, 0xFFAA, '*', '*', "KpMultiply"},
    {K(0x56), 74, 0x4A, KP, 0xFFAD, '-', '-', "KpMinus"},
    {K(0x57), 78, 0x4E, KP, 0xFFAB, '+', '+', "KpPlus"},
    {K(0x58), 96, 0x1C, KP | E, 0xFF8D, 0, 0, "KpEnter"},
    {K(0x59), 79, 0x4F, KP, 0xFFB1, '1', '1', "Kp1"},
    {K(0x5A), 80, 0x50, KP, 0xFFB2, '2', '2', "Kp2"},
    {K(0x5B), 81, 0x51, KP, 0xFFB3, '3', '3', "Kp3"},
    {K(0x5C), 75, 0x4B, KP, 0xFFB4, '4', '4', "Kp4"},
    {K(0x5D), 76, 0x4C, KP, 0xFFB5, '5', '5', "Kp5"},
    {K(0x5E), 77, 0x4D, KP, 0xFFB6, '6', '6', "Kp6"},
    {K(0x5F), 71, 0x47, KP, 0xFFB7, '7', '7', "Kp7"},
    {K(0x60), 72, 0x48, KP, 0xFFB8, '8', '8', "Kp8"},
    {K(0x61), 73, 0x49, KP, 0xFFB9, '9', '9', "Kp9"},
    {K(0x62), 82, 0x52, KP, 0xFFB0, '0', '0', "Kp0"},
    {K(0x63), 83, 0x53, KP, 0xFFAE, '.', '.', "KpDecimal"},
    {K(0x64), 86, 0x56, P, 0, '<', '>', "NonUsBackslash"},  // ISO 102nd key
    {K(0x65), 127, 0x5D, E, 0xFF67, 0, 0, "Menu"},
    {K(0x66), 116, 0x5E, E, XF86 | 0x2A, 0, 0, "Power"},
    {K(0x67), 117, 0x59, KP, 0xFFBD, '=', '=', "KpEqual"},
    {K(0x68), 183, 0x64, 0, 0xFFCA, 0, 0, "F13"},
    {K(0x69), 184, 0x65, 0, 0xFFCB, 0, 0, "F14"},
    {K(0x6A), 185, 0x66, 0, 0xFFCC, 0, 0, "F15"},
    {K(0x6B), 186, 0x67, 0, 0xFFCD, 0, 0, "F16"},
    {K(0x6C), 187, 0x68, 0, 0xFFCE, 0, 0, "F17"},
    {K(0x6D), 188, 0x69, 0, 0xFFCF, 0, 0, "F18"},
    {K(0x6E), 189, 0x6A, 0, 0xFFD0, 0, 0, "F19"},
    {K(0x6F), 190, 0x6B, 0, 0xFFD1, 0, 0, "F20"},
    {K(0x70), 191, 0x6C, 0, 0xFFD2, 0, 0, "F21"},
    {K(0x71), 192, 0x6D, 0, 0xFFD3, 0, 0, "F22"},
    {K(0x72), 193, 0x6E, 0, 0xFFD4, 0, 0, "F23"},
    {K(0x73), 194, 0x76, 0, 0xFFD5, 0, 0, "F24"},
    {K(0x7F), 113, 0x20, E, XF86 | 0x12, 0, 0, "Mute"},
    {K(0x80), 115, 0x30, E, XF86 | 0x13, 0, 0, "VolumeUp"},
    {K(0x81), 114, 0x2E, E, XF86 | 0x11, 0, 0, "VolumeDown"},
    {K(0x87), 89, 0x73, P, 0, '\\', '_', "IntlRo"},
    {K(0x88), 93, 0x70, 0, 0xFF27, 0, 0, "KanaMode"},  // Hiragana_Katakana
    {K(0x89), 124, 0x7D, P, 0, '\\', '|', "IntlYen"},
    {K(0x8A), 92, 0x79, 0, 0xFF23, 0, 0, "Henkan"},  // Henkan_Mode
    {K(0x8B), 94, 0x7B, 0, 0xFF22, 0, 0, "Muhenkan"},
    {K(0x90), 122, 0x72, 0, 0xFF31, 0, 0, "Lang1"},  // Hangul
    {K(0x91), 123, 0x71, 0, 0xFF34, 0, 0, "Lang2"},  // Hangul_Hanja
    {K(0xE0), 29, 0x1D, M, 0xFFE3, 0, 0, "LeftCtrl"},
    {K(0xE1), 42, 0x2A, M, 0xFFE1, 0, 0, "LeftShift"},
    {K(0xE2), 56, 0x38, M, 0xFFE9, 0, 0, "LeftAlt"},
    {K(0xE3), 125, 0x5B, M | E, 0xFFEB, 0, 0, "LeftSuper"},
    {K(0xE4), 97, 0x1D, M | E, 0xFFE4, 0, 0, "RightCtrl"},
    {K(0xE5), 54, 0x36, M, 0xFFE2, 0, 0, "RightShift"},
    {K(0xE6), 100, 0x38, M | E, 0xFFEA, 0, 0, "RightAlt"},
    {K(0xE7), 126, 0x5C, M | E, 0xFFEC, 0, 0, "RightSuper"},
    {C(0xCD), 164, 0x22, E, XF86 | 0x14, 0, 0, "MediaPlayPause"},
    {C(0xB7), 166, 0x24, E, XF86 | 0x15, 0, 0, "MediaStop"},
    {C(0xB5), 163, 0x19, E, XF86 | 0x17, 0, 0, "MediaNext"},
    {C(0xB6), 165, 0x10, E, XF86 | 0x16, 0, 0, "MediaPrev"},
    {C(0xE2), 113, 0x20, E, XF86 | 0x12, 0, 0, "ConsumerMute"},
    {C(0xE9), 115, 0x30, E, XF86 | 0x13, 0, 0, "ConsumerVolumeUp"},
    {C(0xEA), 114, 0x2E, E, XF86 | 0x11, 0, 0, "ConsumerVolumeDown"},
    {C(0x223), 172, 0x32, E, XF86 | 0x18, 0, 0, "BrowserHome"},
    {C(0x224), 158, 0x6A, E, XF86 | 0x26, 0, 0, "BrowserBack"},
    {C(0x225), 159, 0x69, E, XF86 | 0x27, 0, 0, "BrowserForward"},
    {C(0x227), 173, 0x67, E, XF86 | 0x29, 0, 0, "BrowserRefresh"},
    {C(0x221), 217, 0x65, E, XF86 | 0x1B, 0, 0, "BrowserSearch"},
    {C(0x18A), 155, 0x6C, E, XF86 | 0x19, 0, 0, "LaunchMail"},
    {C(0x192), 140, 0x21, E, XF86 | 0x1D, 0, 0, "LaunchCalculator"},
};
#undef K
#undef C

}  // namespace

std::span<const KeyInfo> keyTable() noexcept {
    return kTable;
}

const KeyInfo* keyInfo(Usage usage) noexcept {
    for (const auto& k : kTable)
        if (k.usage == usage)
            return &k;
    return nullptr;
}

std::uint32_t modifierBitFor(Usage usage) noexcept {
    switch (usage) {
        case key::LeftCtrl:
        case key::RightCtrl:
            return ModCtrl;
        case key::LeftShift:
        case key::RightShift:
            return ModShift;
        case key::LeftAlt:
        case key::RightAlt:
            return ModAlt;
        case key::LeftGui:
        case key::RightGui:
            return ModSuper;
        default:
            return 0;
    }
}

std::optional<std::uint16_t> usageToEvdev(Usage usage) noexcept {
    if (const auto* k = keyInfo(usage))
        return k->evdev;
    return std::nullopt;
}
Usage evdevToUsage(std::uint16_t evdev) noexcept {
    for (const auto& k : kTable)
        if (k.evdev == evdev)
            return k.usage;  // first entry is canonical for shared codes
    return kNoUsage;
}
std::optional<std::uint32_t> usageToXkbKeycode(Usage usage) noexcept {
    if (auto e = usageToEvdev(usage))
        return *e + kXkbEvdevOffset;
    return std::nullopt;
}
Usage xkbKeycodeToUsage(std::uint32_t keycode) noexcept {
    if (keycode < kXkbEvdevOffset || keycode - kXkbEvdevOffset > 0xFFFF)
        return kNoUsage;
    return evdevToUsage(static_cast<std::uint16_t>(keycode - kXkbEvdevOffset));
}
std::optional<std::uint32_t> usageToQtNativeScancodeLinux(Usage usage) noexcept {
    return usageToXkbKeycode(usage);
}
Usage qtNativeScancodeLinuxToUsage(std::uint32_t scancode) noexcept {
    return xkbKeycodeToUsage(scancode);
}

std::optional<RdpScancode> usageToRdpScancode(Usage usage) noexcept {
    const auto* k = keyInfo(usage);
    if (!k || k->rdpScancode == 0)
        return std::nullopt;
    return RdpScancode{k->rdpScancode, (k->flags & KeyExtended) != 0, (k->flags & KeyExtended1) != 0};
}
Usage rdpScancodeToUsage(std::uint8_t code, bool extended) noexcept {
    if (code == 0)
        return kNoUsage;
    for (const auto& k : kTable)
        if (k.rdpScancode == code && ((k.flags & KeyExtended) != 0) == extended && !(k.flags & KeyExtended1))
            return k.usage;
    return kNoUsage;
}

std::uint32_t usageToKeysym(Usage usage) noexcept {
    const auto* k = keyInfo(usage);
    return k ? k->keysym : 0;
}
Usage keysymToUsage(std::uint32_t keysym) noexcept {
    if (keysym == 0)
        return kNoUsage;
    for (const auto& k : kTable)
        if (k.keysym == keysym)
            return k.usage;
    return kNoUsage;
}

std::uint32_t unicodeToKeysym(char32_t c) noexcept {
    if ((c >= 0x20 && c <= 0x7E) || (c >= 0xA0 && c <= 0xFF))
        return c;
    switch (c) {
        case 0x08:
            return 0xFF08;
        case 0x09:
            return 0xFF09;
        case 0x0A:
        case 0x0D:
            return 0xFF0D;
        case 0x1B:
            return 0xFF1B;
        case 0x7F:
            return 0xFFFF;
        default:
            break;
    }
    if (c < 0x100)
        return 0;  // other C0/C1 controls
    if (c >= 0xD800 && c <= 0xDFFF)
        return 0;  // surrogates
    if (c > 0x10FFFF)
        return 0;
    return 0x01000000u | c;
}

std::uint32_t combiningMarkToDeadKeysym(char32_t m) noexcept {
    switch (m) {
        case 0x0300:
            return 0xFE50;  // dead_grave
        case 0x0301:
            return 0xFE51;  // dead_acute
        case 0x0302:
            return 0xFE52;  // dead_circumflex
        case 0x0303:
            return 0xFE53;  // dead_tilde
        case 0x0304:
            return 0xFE54;  // dead_macron
        case 0x0306:
            return 0xFE55;  // dead_breve
        case 0x0307:
            return 0xFE56;  // dead_abovedot
        case 0x0308:
            return 0xFE57;  // dead_diaeresis
        case 0x030A:
            return 0xFE58;  // dead_abovering
        case 0x030B:
            return 0xFE59;  // dead_doubleacute
        case 0x030C:
            return 0xFE5A;  // dead_caron
        case 0x0327:
            return 0xFE5B;  // dead_cedilla
        case 0x0328:
            return 0xFE5C;  // dead_ogonek
        default:
            return 0;
    }
}

char32_t usLayoutChar(Usage usage, bool shift) noexcept {
    const auto* k = keyInfo(usage);
    if (!k || !(k->flags & KeyPrintable))
        return 0;
    return static_cast<char32_t>(static_cast<unsigned char>(shift ? k->shifted : k->base));
}

}  // namespace remotewm::input
