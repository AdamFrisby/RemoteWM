#include "keymap.h"

#include <algorithm>
#include <array>

namespace remotewm::host::mac {

using seamless::kModAlt;
using seamless::kModControl;
using seamless::kModShift;
using seamless::kModSuper;

namespace {

constexpr std::uint64_t kFn = flag::SecondaryFn;
constexpr std::uint64_t kArrow = flag::NumericPad | flag::SecondaryFn;  // what a physical arrow key sets
constexpr std::uint64_t kPad = flag::NumericPad;

constexpr std::uint64_t kShiftL = flag::Shift | flag::DevLShift, kShiftR = flag::Shift | flag::DevRShift;
constexpr std::uint64_t kCtrlL = flag::Control | flag::DevLControl, kCtrlR = flag::Control | flag::DevRControl;
constexpr std::uint64_t kOptL = flag::Option | flag::DevLOption, kOptR = flag::Option | flag::DevROption;
constexpr std::uint64_t kCmdL = flag::Command | flag::DevLCommand, kCmdR = flag::Command | flag::DevRCommand;
constexpr std::uint64_t kAllShift = flag::Shift | flag::DevLShift | flag::DevRShift;

struct Entry {
    std::uint32_t keysym;
    SpecialKey key;
};

// X11 keysyms (X11/keysymdef.h) -> layout-independent macOS keys. Apple keyboards have no Insert / Print /
// Scroll Lock / Pause: Insert is the Help key position, Print/Scroll/Pause are F13/F14/F15 (as on Apple's extended
// keyboard), Num Lock is the keypad's Clear key.
constexpr Entry kSpecial[] = {
    {0x0020, {vk::Space, 0, 0, false}},
    {0xff08, {vk::Delete, 0, 0, false}},          // BackSpace
    {0xff09, {vk::Tab, 0, 0, false}},             // Tab
    {0xfe20, {vk::Tab, 0, 0, false}},             // ISO_Left_Tab (Shift+Tab; Shift comes from the modifiers)
    {0xff0d, {vk::Return, 0, 0, false}},          // Return
    {0xff1b, {vk::Escape, 0, 0, false}},          // Escape
    {0xffff, {vk::ForwardDelete, 0, kFn, false}}, // Delete
    {0xff50, {vk::Home, 0, kFn, false}},
    {0xff51, {vk::LeftArrow, 0, kArrow, false}},
    {0xff52, {vk::UpArrow, 0, kArrow, false}},
    {0xff53, {vk::RightArrow, 0, kArrow, false}},
    {0xff54, {vk::DownArrow, 0, kArrow, false}},
    {0xff55, {vk::PageUp, 0, kFn, false}},        // Prior
    {0xff56, {vk::PageDown, 0, kFn, false}},      // Next
    {0xff57, {vk::End, 0, kFn, false}},
    {0xff63, {vk::Help, 0, kFn, false}},          // Insert
    {0xff6a, {vk::Help, 0, kFn, false}},          // Help
    {0xff67, {vk::ContextualMenu, 0, 0, false}},  // Menu
    {0xff61, {vk::F13, 0, kFn, false}},           // Print
    {0xff14, {vk::F14, 0, kFn, false}},           // Scroll_Lock
    {0xff13, {vk::F15, 0, kFn, false}},           // Pause
    {0xff7f, {vk::ANSI_KeypadClear, 0, kPad, false}},  // Num_Lock -> Clear
    {0xff8d, {vk::ANSI_KeypadEnter, 0, kPad, false}},  // KP_Enter
    {0xff95, {vk::Home, 0, kFn, false}},          // KP_Home
    {0xff96, {vk::LeftArrow, 0, kArrow, false}},  // KP_Left
    {0xff97, {vk::UpArrow, 0, kArrow, false}},
    {0xff98, {vk::RightArrow, 0, kArrow, false}},
    {0xff99, {vk::DownArrow, 0, kArrow, false}},
    {0xff9a, {vk::PageUp, 0, kFn, false}},
    {0xff9b, {vk::PageDown, 0, kFn, false}},
    {0xff9c, {vk::End, 0, kFn, false}},
    {0xff9e, {vk::Help, 0, kFn, false}},          // KP_Insert
    {0xff9f, {vk::ForwardDelete, 0, kFn, false}}, // KP_Delete
    {0xffaa, {vk::ANSI_KeypadMultiply, 0, kPad, false}},
    {0xffab, {vk::ANSI_KeypadPlus, 0, kPad, false}},
    {0xffad, {vk::ANSI_KeypadMinus, 0, kPad, false}},
    {0xffae, {vk::ANSI_KeypadDecimal, 0, kPad, false}},
    {0xffaf, {vk::ANSI_KeypadDivide, 0, kPad, false}},
    {0xffbd, {vk::ANSI_KeypadEquals, 0, kPad, false}},
    // modifiers
    {0xffe1, {vk::Shift, kShiftL, 0, false}},
    {0xffe2, {vk::RightShift, kShiftR, 0, false}},
    {0xffe3, {vk::Control, kCtrlL, 0, false}},
    {0xffe4, {vk::RightControl, kCtrlR, 0, false}},
    {0xffe5, {vk::CapsLock, 0, 0, true}},
    {0xffe7, {vk::Command, kCmdL, 0, false}},     // Meta_L
    {0xffe8, {vk::RightCommand, kCmdR, 0, false}},
    {0xffe9, {vk::Option, kOptL, 0, false}},      // Alt_L
    {0xffea, {vk::RightOption, kOptR, 0, false}}, // Alt_R
    {0xffeb, {vk::Command, kCmdL, 0, false}},     // Super_L
    {0xffec, {vk::RightCommand, kCmdR, 0, false}},
    {0xfe03, {vk::RightOption, kOptR, 0, false}}, // ISO_Level3_Shift (AltGr)
    {0xff7e, {vk::RightOption, kOptR, 0, false}}, // Mode_switch
};

constexpr std::array<std::uint16_t, 10> kKeypadDigits = {vk::ANSI_Keypad0, vk::ANSI_Keypad1, vk::ANSI_Keypad2, vk::ANSI_Keypad3,
                                                         vk::ANSI_Keypad4, vk::ANSI_Keypad5, vk::ANSI_Keypad6, vk::ANSI_Keypad7,
                                                         vk::ANSI_Keypad8, vk::ANSI_Keypad9};
// F1..F20 in keysym order.
constexpr std::array<std::uint16_t, 20> kFunction = {vk::F1,  vk::F2,  vk::F3,  vk::F4,  vk::F5,  vk::F6,  vk::F7,
                                                     vk::F8,  vk::F9,  vk::F10, vk::F11, vk::F12, vk::F13, vk::F14,
                                                     vk::F15, vk::F16, vk::F17, vk::F18, vk::F19, vk::F20};

// Character keys of the main block (layout decides what they type) and of the keypad (probed last).
std::vector<std::uint16_t> mainBlock() {
    std::vector<std::uint16_t> v;
    for (std::uint16_t k = 0x00; k <= 0x32; ++k)
        if (k != vk::Return && k != vk::Tab) v.push_back(k);
    v.push_back(vk::JIS_Yen);
    v.push_back(vk::JIS_Underscore);
    return v;
}
constexpr std::uint16_t kKeypad[] = {vk::ANSI_KeypadDecimal, vk::ANSI_KeypadMultiply, vk::ANSI_KeypadPlus, vk::ANSI_KeypadDivide,
                                     vk::ANSI_KeypadMinus, vk::ANSI_KeypadEquals, vk::ANSI_Keypad0, vk::ANSI_Keypad1,
                                     vk::ANSI_Keypad2, vk::ANSI_Keypad3, vk::ANSI_Keypad4, vk::ANSI_Keypad5, vk::ANSI_Keypad6,
                                     vk::ANSI_Keypad7, vk::ANSI_Keypad8, vk::ANSI_Keypad9, vk::JIS_KeypadComma};
constexpr LayoutMods kModsOrder[] = {LayoutMods::None, LayoutMods::Shift, LayoutMods::Option, LayoutMods::ShiftOption};

// The single code point `text` consists of, 0 otherwise (also for control characters).
std::uint32_t singleCodepoint(const std::u16string& text) {
    std::uint32_t cp = 0;
    if (text.size() == 1) {
        cp = text[0];
        if (cp >= 0xD800 && cp <= 0xDFFF) return 0;
    } else if (text.size() == 2 && text[0] >= 0xD800 && text[0] <= 0xDBFF && text[1] >= 0xDC00 && text[1] <= 0xDFFF) {
        cp = 0x10000 + ((static_cast<std::uint32_t>(text[0]) - 0xD800) << 10) + (static_cast<std::uint32_t>(text[1]) - 0xDC00);
    } else {
        return 0;
    }
    if (cp < 0x20 || cp == 0x7f || (cp >= 0x80 && cp < 0xa0)) return 0;
    return cp;
}

}  // namespace

std::optional<SpecialKey> specialKey(std::uint32_t keysym) {
    for (const auto& e : kSpecial)
        if (e.keysym == keysym) return e.key;
    if (keysym >= 0xffb0 && keysym <= 0xffb9) return SpecialKey{kKeypadDigits[keysym - 0xffb0], 0, kPad, false};
    if (keysym >= 0xffbe && keysym <= 0xffd1) return SpecialKey{kFunction[keysym - 0xffbe], 0, kFn, false};
    return std::nullopt;
}

std::uint32_t keysymToCodepoint(std::uint32_t ks) {
    if ((ks >= 0x20 && ks <= 0x7e) || (ks >= 0xa0 && ks <= 0xff)) return ks;
    if ((ks & 0xff000000u) == 0x01000000u) {
        const std::uint32_t cp = ks & 0x00ffffffu;
        if (cp < 0x20 || (cp >= 0x7f && cp < 0xa0) || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return 0;
        return cp;
    }
    return 0;
}

std::u16string utf16(std::uint32_t cp) {
    if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return {};
    if (cp < 0x10000) return std::u16string(1, static_cast<char16_t>(cp));
    const std::uint32_t v = cp - 0x10000;
    return std::u16string{static_cast<char16_t>(0xD800 + (v >> 10)), static_cast<char16_t>(0xDC00 + (v & 0x3FF))};
}

std::uint64_t layoutModsFlags(LayoutMods m) {
    std::uint64_t f = 0;
    if (m == LayoutMods::Shift || m == LayoutMods::ShiftOption) f |= kShiftL;
    if (m == LayoutMods::Option || m == LayoutMods::ShiftOption) f |= kOptL;
    return f;
}

std::uint32_t layoutModsCarbon(LayoutMods m) {
    std::uint32_t f = 0;
    if (m == LayoutMods::Shift || m == LayoutMods::ShiftOption) f |= flag::UcShift;
    if (m == LayoutMods::Option || m == LayoutMods::ShiftOption) f |= flag::UcOption;
    return f;
}

LayoutMap LayoutMap::build(const TranslateFn& translate) {
    LayoutMap out;
    struct Dead {
        Stroke stroke;
        std::uint32_t state;
    };
    std::vector<Dead> dead;
    const std::vector<std::uint16_t> main = mainBlock();
    auto probe = [&](std::uint16_t key) {
        for (LayoutMods m : kModsOrder) {
            const Translation t = translate(key, m, 0);
            if (t.text.empty() && t.deadState != 0) {
                dead.push_back(Dead{Stroke{key, m}, t.deadState});
                continue;
            }
            if (const std::uint32_t cp = singleCodepoint(t.text)) out.map_.try_emplace(cp, std::vector<Stroke>{Stroke{key, m}});
        }
    };
    // Fewer modifiers first across the whole main block, then the keypad.
    for (LayoutMods m : kModsOrder)
        for (std::uint16_t key : main) {
            const Translation t = translate(key, m, 0);
            if (t.text.empty() && t.deadState != 0) {
                dead.push_back(Dead{Stroke{key, m}, t.deadState});
                continue;
            }
            if (const std::uint32_t cp = singleCodepoint(t.text)) out.map_.try_emplace(cp, std::vector<Stroke>{Stroke{key, m}});
        }
    for (std::uint16_t key : kKeypad) probe(key);
    // Dead key + base key compositions (é = ´ then e). Only characters no single stroke types.
    for (const Dead& d : dead)
        for (LayoutMods m : kModsOrder)
            for (std::uint16_t key : main) {
                const Translation t = translate(key, m, d.state);
                if (t.deadState != 0) continue;  // a second dead key: not followed (rare chains)
                if (const std::uint32_t cp = singleCodepoint(t.text))
                    out.map_.try_emplace(cp, std::vector<Stroke>{d.stroke, Stroke{key, m}});
            }
    return out;
}

std::vector<Stroke> LayoutMap::find(std::uint32_t cp) const {
    auto it = map_.find(cp);
    return it == map_.end() ? std::vector<Stroke>{} : it->second;
}

// ---- planner ----------------------------------------------------------------------------------------------------

std::uint64_t KeyPlanner::heldFlags() const noexcept {
    std::uint64_t f = 0;
    for (const auto& h : held_) f |= h.modifierFlags;
    return f;
}

namespace {

struct Mod {
    std::uint16_t vk;
    std::uint64_t flags;
};

// Synthesised modifier presses around one tapped key: downs with growing flags, the key, ups with shrinking flags.
void tapWith(std::vector<KeyEvent>& out, std::uint64_t base, const std::vector<Mod>& around, std::uint16_t key,
             std::uint64_t keyFlags) {
    std::uint64_t f = base;
    for (const Mod& m : around) {
        f |= m.flags;
        out.push_back(KeyEvent{KeyEvent::Kind::Key, m.vk, true, f, {}});
    }
    out.push_back(KeyEvent{KeyEvent::Kind::Key, key, true, keyFlags, {}});
    out.push_back(KeyEvent{KeyEvent::Kind::Key, key, false, keyFlags, {}});
    for (auto it = around.rbegin(); it != around.rend(); ++it) {
        f &= ~it->flags;
        f |= base;  // a modifier also held by the controller stays set
        out.push_back(KeyEvent{KeyEvent::Kind::Key, it->vk, false, f, {}});
    }
}

}  // namespace

KeyPlanner::Plan KeyPlanner::press(const seamless::KeyInput& in, const LayoutMap& layout) {
    Plan p;
    const std::uint64_t held = heldFlags();
    // Control / Alt / Super the controller reports as held but that are not down here: pressed around the key.
    std::vector<Mod> around;
    if ((in.modifiers & kModControl) && !(held & flag::Control)) around.push_back({vk::Control, kCtrlL});
    if ((in.modifiers & kModAlt) && !(held & flag::Option)) around.push_back({vk::Option, kOptL});
    if ((in.modifiers & kModSuper) && !(held & flag::Command)) around.push_back({vk::Command, kCmdL});

    if (auto sk = specialKey(in.keysym)) {
        if (sk->lock) {  // Caps Lock / Clear: a tap, never held
            p.events.push_back(KeyEvent{KeyEvent::Kind::Key, sk->vk, true, held | sk->extraFlags, {}});
            p.events.push_back(KeyEvent{KeyEvent::Kind::Key, sk->vk, false, held | sk->extraFlags, {}});
            return p;
        }
        if (sk->modifierFlags) {
            for (const auto& h : held_)
                if (h.vk == sk->vk) return p;  // auto-repeat of a held modifier: nothing to do
            p.events.push_back(KeyEvent{KeyEvent::Kind::Key, sk->vk, true, held | sk->modifierFlags, {}});
            held_.push_back(Held{in.code, in.keysym, sk->vk, sk->modifierFlags, 0});
            return p;
        }
        // Shift is honoured for non-character keys (Shift+Tab, Shift+Left).
        if ((in.modifiers & kModShift) && !(held & flag::Shift)) around.push_back({vk::Shift, kShiftL});
        if (around.empty()) {
            p.events.push_back(KeyEvent{KeyEvent::Kind::Key, sk->vk, true, held | sk->extraFlags, {}});
            held_.push_back(Held{in.code, in.keysym, sk->vk, 0, sk->extraFlags});
            return p;
        }
        std::uint64_t all = held;
        for (const Mod& m : around) all |= m.flags;
        tapWith(p.events, held, around, sk->vk, all | sk->extraFlags);
        return p;
    }

    const std::uint32_t cp = keysymToCodepoint(in.keysym);
    if (cp == 0) {
        p.error = "unsupported_key";
        return p;
    }
    const bool shortcut = (in.modifiers & (kModControl | kModAlt | kModSuper)) != 0 || (held & (flag::Control | flag::Command)) != 0;
    const std::vector<Stroke> strokes = layout.find(cp);
    if (strokes.empty()) {
        if (shortcut) {  // a shortcut on a character this layout cannot type
            p.error = "unsupported_key";
            return p;
        }
        p.events.push_back(KeyEvent{KeyEvent::Kind::Text, 0, true, 0, utf16(cp)});
        return p;
    }
    if (strokes.size() == 2) {
        if (shortcut) {
            p.error = "unsupported_key";
            return p;
        }
        // Dead key, then the base key; modifiers exactly as the layout needs them (held Shift / Option masked).
        const std::uint64_t base = held & ~(kAllShift | flag::Option | flag::DevLOption | flag::DevROption);
        for (const Stroke& s : strokes) {
            const std::uint64_t f = base | layoutModsFlags(s.mods);
            p.events.push_back(KeyEvent{KeyEvent::Kind::Key, s.vk, true, f, {}});
            p.events.push_back(KeyEvent{KeyEvent::Kind::Key, s.vk, false, f, {}});
        }
        return p;
    }
    const Stroke s = strokes.front();
    const std::uint64_t needed = layoutModsFlags(s.mods);
    const bool needShift = (needed & flag::Shift) != 0, needOption = (needed & flag::Option) != 0;
    // Shift: the character decides ('A' gets Shift, 'a' does not, whatever the controller holds).
    std::uint64_t base = held & ~kAllShift;
    if (needShift) {
        if (held & flag::Shift) base |= held & kAllShift;
        else around.push_back({vk::Shift, kShiftL});
    }
    if (needOption && !(held & flag::Option) && !(in.modifiers & kModAlt)) around.push_back({vk::Option, kOptL});
    const bool shiftConflict = (held & flag::Shift) && !needShift;
    std::uint64_t keyFlags = base;
    for (const Mod& m : around) keyFlags |= m.flags;
    if (around.empty() && !shiftConflict) {
        p.events.push_back(KeyEvent{KeyEvent::Kind::Key, s.vk, true, keyFlags, {}});
        held_.push_back(Held{in.code, in.keysym, s.vk, 0, 0});
        return p;
    }
    tapWith(p.events, base, around, s.vk, keyFlags);
    return p;
}

KeyPlanner::Plan KeyPlanner::release(const seamless::KeyInput& in) {
    Plan p;
    auto it = std::find_if(held_.begin(), held_.end(), [&](const Held& h) { return in.code ? h.code == in.code : h.keysym == in.keysym; });
    if (it == held_.end() && in.code)
        it = std::find_if(held_.begin(), held_.end(), [&](const Held& h) { return h.keysym == in.keysym; });
    if (it == held_.end()) return p;  // tapped keys hold nothing
    const Held h = *it;
    held_.erase(it);
    p.events.push_back(KeyEvent{KeyEvent::Kind::Key, h.vk, false, heldFlags() | h.extraFlags, {}});
    return p;
}

std::vector<KeyEvent> KeyPlanner::releaseAll() {
    std::stable_partition(held_.begin(), held_.end(), [](const Held& h) { return h.modifierFlags == 0; });
    std::vector<KeyEvent> out;
    while (!held_.empty()) {
        const Held h = held_.front();
        held_.erase(held_.begin());
        out.push_back(KeyEvent{KeyEvent::Kind::Key, h.vk, false, heldFlags() | h.extraFlags, {}});
    }
    return out;
}

}  // namespace remotewm::host::mac
