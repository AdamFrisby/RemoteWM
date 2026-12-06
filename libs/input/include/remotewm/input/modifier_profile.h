// Platform modifier profiles (§12.9) and special key sequences (§12.10).
// Mapping happens after Leader interception and before protocol encoding.
#pragma once
#include <array>
#include <string>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/input/types.h"

namespace remotewm::input {

enum class ModifierPreset : std::uint8_t {
    Physical,                // preserve key positions (identity)
    NativeTarget,            // local Super -> Command (macOS) / Super (Linux) / Windows key: HID GUI on every target
    MacFromPc,               // PC keyboard driving macOS: Alt (next to space) -> Command, Super/Win -> Option
    MacFromPcCtrlAsCommand,  // PC keyboard driving macOS, shortcut-preserving: Ctrl <-> Command (Ctrl+C acts as
                             // Command+C; the Windows key becomes Control, Alt stays Option)
    PcFromMac,               // Mac keyboard driving Windows/Linux: Command -> Windows/Super, Option -> Alt
    PcFromMacCommandAsCtrl,  // variant: Command -> Ctrl, Ctrl -> Super, Option -> Alt (Cmd+C acts as Ctrl+C)
    Custom,
};

// Order: LeftCtrl, LeftShift, LeftAlt, LeftGui, RightCtrl, RightShift, RightAlt, RightGui (HID 0xE0..0xE7).
struct ModifierProfile {
    ModifierPreset preset = ModifierPreset::Physical;
    std::array<Usage, 8> map{key::LeftCtrl,  key::LeftShift,  key::LeftAlt,  key::LeftGui,
                             key::RightCtrl, key::RightShift, key::RightAlt, key::RightGui};
    bool keepRightAltAsAltGr = true;  // never remap RightAlt when the event carries ModAltGr

    Usage translateUsage(Usage usage) const noexcept;
    std::uint32_t translateModifiers(std::uint32_t mods) const noexcept;
    // Translate usage + modifier mask; platformScancode is cleared when the usage changes.
    KeyEvent translate(const KeyEvent& ev) const noexcept;
    void remap(Usage from, Usage to) noexcept;  // custom mapping; marks preset Custom
};

ModifierProfile makeModifierProfile(ModifierPreset preset, TargetOs target);

// ---- Send Special Key (§12.10) ----
enum class SpecialKey : std::uint8_t {
    CtrlAltDelete,  // secure attention
    CtrlAltBackspace,
    SuperKey,  // Windows / Super / Command tap
    AltTab,
    AltF4,
    CtrlEsc,
    CtrlShiftEsc,
    PrintScreen,
    AltPrintScreen,
    Pause,
    Break,  // Ctrl+Pause
    LockScreen,
    CommandSpace,
    CommandTab,
    CommandOptionEsc,
    FunctionKey,         // arg = 1..24
    CtrlAltFunctionKey,  // Linux VT switch, arg = 1..12
};

struct KeyStroke {
    Usage usage = kNoUsage;
    bool pressed = false;
    bool operator==(const KeyStroke&) const = default;
};

struct SpecialKeySequence {
    std::vector<KeyStroke> strokes;  // balanced: every press has a later release
    std::string note;                // caveat to disclose in the palette (may be empty)
};

// Returns ErrorCode::Unsupported with an explanation when the combination has no meaning / mechanism for the
// target OS + protocol (the palette must show it disabled with that explanation).
Result<SpecialKeySequence> specialKeySequence(SpecialKey k, TargetOs os, Protocol protocol, int arg = 0);
// Expand strokes into KeyEvents with running modifier masks.
std::vector<KeyEvent> strokesToKeyEvents(const std::vector<KeyStroke>& strokes, std::uint64_t timeNs = 0);

}  // namespace remotewm::input
