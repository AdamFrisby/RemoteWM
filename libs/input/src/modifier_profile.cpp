#include "remotewm/input/modifier_profile.h"

#include <initializer_list>
#include <iterator>

namespace remotewm::input {
namespace {
constexpr Usage kFirstMod = key::LeftCtrl;
int modIndex(Usage u) {
    return (u >= key::LeftCtrl && u <= key::RightGui) ? static_cast<int>(u - kFirstMod) : -1;
}

std::vector<KeyStroke> chord(std::initializer_list<Usage> keys) {
    std::vector<KeyStroke> s;
    for (Usage u : keys)
        s.push_back({u, true});
    for (auto it = std::rbegin(keys); it != std::rend(keys); ++it)
        s.push_back({*it, false});
    return s;
}
}  // namespace

Usage ModifierProfile::translateUsage(Usage usage) const noexcept {
    const int i = modIndex(usage);
    return i < 0 ? usage : map[static_cast<std::size_t>(i)];
}

std::uint32_t ModifierProfile::translateModifiers(std::uint32_t mods) const noexcept {
    std::uint32_t out = mods & ~(ModCtrl | ModShift | ModAlt | ModSuper);
    // Logical bits are side-agnostic; use the left-hand key of each class as representative.
    static constexpr Usage reps[] = {key::LeftCtrl, key::LeftShift, key::LeftAlt, key::LeftGui};
    for (Usage rep : reps)
        if (mods & modifierBitFor(rep))
            out |= modifierBitFor(translateUsage(rep));
    return out;
}

KeyEvent ModifierProfile::translate(const KeyEvent& ev) const noexcept {
    KeyEvent out = ev;
    out.modifiers = translateModifiers(ev.modifiers);
    if (ev.usage == key::RightAlt && keepRightAltAsAltGr && (ev.modifiers & ModAltGr))
        return out;
    out.usage = translateUsage(ev.usage);
    if (out.usage != ev.usage)
        out.platformScancode = 0;
    return out;
}

void ModifierProfile::remap(Usage from, Usage to) noexcept {
    const int i = modIndex(from);
    if (i < 0 || modIndex(to) < 0)
        return;
    map[static_cast<std::size_t>(i)] = to;
    preset = ModifierPreset::Custom;
}

ModifierProfile makeModifierProfile(ModifierPreset preset, TargetOs target) {
    ModifierProfile p;
    switch (preset) {
        case ModifierPreset::Physical:
        case ModifierPreset::NativeTarget:
        case ModifierPreset::Custom:
            break;  // HID GUI is Command/Super/Windows on the respective target: identity
        case ModifierPreset::MacFromPc:
            if (target == TargetOs::MacOs) {
                p.remap(key::LeftAlt, key::LeftGui);
                p.remap(key::LeftGui, key::LeftAlt);
                p.remap(key::RightAlt, key::RightGui);
                p.remap(key::RightGui, key::RightAlt);
            }
            break;
        case ModifierPreset::MacFromPcCtrlAsCommand:
            if (target == TargetOs::MacOs) {
                p.remap(key::LeftCtrl, key::LeftGui);
                p.remap(key::RightCtrl, key::RightGui);
                p.remap(key::LeftGui, key::LeftCtrl);
                p.remap(key::RightGui, key::RightCtrl);
            }
            break;
        case ModifierPreset::PcFromMac:
            break;  // Command is HID GUI -> Windows/Super; Option is HID Alt -> Alt
        case ModifierPreset::PcFromMacCommandAsCtrl:
            if (target != TargetOs::MacOs) {
                p.remap(key::LeftGui, key::LeftCtrl);
                p.remap(key::RightGui, key::RightCtrl);
                p.remap(key::LeftCtrl, key::LeftGui);
                p.remap(key::RightCtrl, key::RightGui);
            }
            break;
    }
    p.preset = preset;
    return p;
}

Result<SpecialKeySequence> specialKeySequence(SpecialKey k, TargetOs os, Protocol protocol, int arg) {
    using namespace key;
    const bool mac = os == TargetOs::MacOs, win = os == TargetOs::Windows, lin = os == TargetOs::Linux;
    auto ok = [](std::vector<KeyStroke> s, std::string note = {}) -> Result<SpecialKeySequence> {
        return SpecialKeySequence{std::move(s), std::move(note)};
    };
    switch (k) {
        case SpecialKey::CtrlAltDelete:
            if (mac)
                return fail(ErrorCode::Unsupported,
                            "macOS has no Ctrl+Alt+Delete; use Command+Option+Esc or Lock screen");
            if (win && protocol == Protocol::Rfb)
                return ok(chord({LeftCtrl, LeftAlt, Delete}),
                          "secure attention over VNC works only if the VNC server runs as a service that injects SAS");
            return ok(chord({LeftCtrl, LeftAlt, Delete}));
        case SpecialKey::CtrlAltBackspace:
            if (!lin)
                return fail(ErrorCode::Unsupported, "Ctrl+Alt+Backspace is only meaningful on Linux/X11 targets");
            return ok(chord({LeftCtrl, LeftAlt, Backspace}), "terminates the X server if the endpoint enables it");
        case SpecialKey::SuperKey:
            return ok(chord({LeftGui}));
        case SpecialKey::AltTab:
            if (mac)
                return ok(chord({LeftGui, Tab}), "sent as Command+Tab on macOS");
            return ok(chord({LeftAlt, Tab}));
        case SpecialKey::AltF4:
            if (mac)
                return ok(chord({LeftGui, Q}), "sent as Command+Q on macOS");
            return ok(chord({LeftAlt, F4}));
        case SpecialKey::CtrlEsc:
            if (mac)
                return fail(ErrorCode::Unsupported, "Ctrl+Esc has no function on macOS");
            return ok(chord({LeftCtrl, Escape}));
        case SpecialKey::CtrlShiftEsc:
            if (!win)
                return fail(ErrorCode::Unsupported, "Ctrl+Shift+Esc (Task Manager) is Windows-only");
            return ok(chord({LeftCtrl, LeftShift, Escape}));
        case SpecialKey::PrintScreen:
            if (mac)
                return ok(chord({LeftGui, LeftShift, Digit3}), "sent as Command+Shift+3 on macOS");
            return ok(chord({PrintScreen}));
        case SpecialKey::AltPrintScreen:
            if (mac)
                return ok(chord({LeftGui, LeftShift, Digit4}), "sent as Command+Shift+4 on macOS");
            return ok(chord({LeftAlt, PrintScreen}));
        case SpecialKey::Pause:
            if (mac)
                return fail(ErrorCode::Unsupported, "macOS has no Pause key");
            return ok(chord({Pause}));
        case SpecialKey::Break:
            if (mac)
                return fail(ErrorCode::Unsupported, "macOS has no Break key");
            return ok(chord({LeftCtrl, Pause}));
        case SpecialKey::LockScreen:
            if (mac)
                return ok(chord({LeftCtrl, LeftGui, Q}));
            if (win)
                return ok(chord({LeftGui, L}));
            return ok(chord({LeftGui, L}), "depends on the endpoint desktop environment's lock shortcut");
        case SpecialKey::CommandSpace:
        case SpecialKey::CommandTab:
        case SpecialKey::CommandOptionEsc:
            if (!mac)
                return fail(ErrorCode::Unsupported, "Command combinations apply to macOS targets only");
            if (k == SpecialKey::CommandSpace)
                return ok(chord({LeftGui, Space}));
            if (k == SpecialKey::CommandTab)
                return ok(chord({LeftGui, Tab}));
            return ok(chord({LeftGui, LeftAlt, Escape}));
        case SpecialKey::FunctionKey:
            if (arg >= 1 && arg <= 12)
                return ok(chord({hidKey(static_cast<std::uint16_t>(0x3A + arg - 1))}));
            if (arg >= 13 && arg <= 24)
                return ok(chord({hidKey(static_cast<std::uint16_t>(0x68 + arg - 13))}));
            return fail(ErrorCode::InvalidArgument, "function key must be 1..24");
        case SpecialKey::CtrlAltFunctionKey:
            if (!lin)
                return fail(ErrorCode::Unsupported, "virtual terminal switching is Linux-only");
            if (arg < 1 || arg > 12)
                return fail(ErrorCode::InvalidArgument, "function key must be 1..12");
            return ok(chord({LeftCtrl, LeftAlt, hidKey(static_cast<std::uint16_t>(0x3A + arg - 1))}),
                      "only effective when the remote session owns the physical console");
    }
    return fail(ErrorCode::InvalidArgument, "unknown special key");
}

std::vector<KeyEvent> strokesToKeyEvents(const std::vector<KeyStroke>& strokes, std::uint64_t timeNs) {
    std::vector<KeyEvent> out;
    int counts[4] = {0, 0, 0, 0};  // ctrl, shift, alt, super
    auto idx = [](std::uint32_t bit) { return bit == ModCtrl ? 0 : bit == ModShift ? 1 : bit == ModAlt ? 2 : 3; };
    static constexpr std::uint32_t bits[4] = {ModCtrl, ModShift, ModAlt, ModSuper};
    for (const auto& s : strokes) {
        const std::uint32_t bit = modifierBitFor(s.usage);
        if (bit && s.pressed)
            ++counts[idx(bit)];
        if (bit && !s.pressed && counts[idx(bit)] > 0)
            --counts[idx(bit)];
        KeyEvent ev;
        ev.usage = s.usage;
        ev.pressed = s.pressed;
        ev.timeNs = timeNs;
        for (int i = 0; i < 4; ++i)
            if (counts[i] > 0)
                ev.modifiers |= bits[i];
        out.push_back(ev);
    }
    return out;
}

}  // namespace remotewm::input
