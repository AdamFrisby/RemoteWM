#include "remotewm/kwin/key_planner.h"

#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <cstring>

namespace remotewm::kwin {

namespace {
constexpr std::uint32_t kShiftL = 0xffe1, kShiftR = 0xffe2, kControlL = 0xffe3, kControlR = 0xffe4, kAltL = 0xffe9,
                        kAltR = 0xffea, kSuperL = 0xffeb, kSuperR = 0xffec, kMetaL = 0xffe7, kMetaR = 0xffe8,
                        kLevel3Shift = 0xfe03, kModeSwitch = 0xff7e;
constexpr std::size_t kMaxHeld = 64;
// 0 = a key of an ordinary PC keyboard (evdev 1..83, 86..88 = KEY_102ND/F11/F12, 96..127 = right-hand block, Meta,
// Compose), 1 = anything else (virtual <LVL3>/<MDSW> keys, multimedia keys such as KEY_EURO).
int keyRank(xkb_keycode_t kc) {
    const std::uint32_t ev = kc >= 8 ? kc - 8 : 0;
    return (ev >= 1 && ev <= 83) || (ev >= 86 && ev <= 88) || (ev >= 96 && ev <= 127) ? 0 : 1;
}
}  // namespace

bool isModifierKeysym(std::uint32_t k) noexcept {
    return (k >= 0xffe1 && k <= 0xffee) || (k >= 0xfe01 && k <= 0xfe13) || k == kModeSwitch || k == 0xff7f;
}
bool isCharacterKeysym(std::uint32_t k) noexcept {
    return (k >= 0x20 && k < 0xfd00) || k >= 0x01000000;
}

KeyPlanner::KeyPlanner() : ctx_(xkb_context_new(XKB_CONTEXT_NO_FLAGS)) {}
KeyPlanner::~KeyPlanner() {
    if (keymap_)
        xkb_keymap_unref(keymap_);
    if (ctx_)
        xkb_context_unref(ctx_);
}

bool KeyPlanner::setKeymap(const std::string& text) {
    if (!ctx_ || text.empty())
        return false;
    xkb_keymap* km = xkb_keymap_new_from_buffer(ctx_, text.data(), text.size(), XKB_KEYMAP_FORMAT_TEXT_V1,
                                                XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!km)
        return false;
    if (keymap_)
        xkb_keymap_unref(keymap_);
    keymap_ = km;
    return true;
}

bool KeyPlanner::setKeymapNames(const std::string& layout, const std::string& variant) {
    if (!ctx_)
        return false;
    xkb_rule_names names{};
    names.rules = "evdev";
    names.model = "pc105";
    names.layout = layout.c_str();
    names.variant = variant.empty() ? nullptr : variant.c_str();
    xkb_keymap* km = xkb_keymap_new_from_names(ctx_, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!km)
        return false;
    if (keymap_)
        xkb_keymap_unref(keymap_);
    keymap_ = km;
    return true;
}

std::optional<KeyStroke> KeyPlanner::strokeFor(std::uint32_t keycode, std::uint32_t level) const {
    xkb_mod_mask_t masks[8];
    const std::size_t n = xkb_keymap_key_get_mods_for_level(keymap_, keycode, layout_, level, masks, 8);
    if (n == 0 && level != 0)
        return std::nullopt;
    const xkb_mod_index_t shift = xkb_keymap_mod_get_index(keymap_, XKB_MOD_NAME_SHIFT);
    const xkb_mod_index_t lock = xkb_keymap_mod_get_index(keymap_, XKB_MOD_NAME_CAPS);
    const xkb_mod_index_t mod5 = xkb_keymap_mod_get_index(keymap_, "Mod5");
    const xkb_mod_index_t level3 = xkb_keymap_mod_get_index(keymap_, "LevelThree");
    auto bit = [](xkb_mod_index_t i) -> xkb_mod_mask_t { return i == XKB_MOD_INVALID ? 0u : (1u << i); };
    // Prefer the mask with the fewest modifiers that does not rely on Caps Lock.
    std::optional<KeyStroke> best;
    int bestBits = 99;
    for (std::size_t i = 0; i < (n == 0 ? 1 : n); ++i) {
        xkb_mod_mask_t m = n == 0 ? 0 : masks[i];
        if (m & bit(lock))
            continue;
        KeyStroke s;
        s.code = keycode >= 8 ? keycode - 8 : 0;
        s.shift = (m & bit(shift)) != 0;
        s.level3 = (m & (bit(mod5) | bit(level3))) != 0;
        m &= ~(bit(shift) | bit(mod5) | bit(level3));
        s.other = m != 0;
        const int bits = __builtin_popcount(n == 0 ? 0u : masks[i]) + (s.other ? 8 : 0);
        if (bits < bestBits) {
            best = s;
            bestBits = bits;
        }
    }
    if (best && best->code == 0)
        return std::nullopt;
    return best;
}

std::optional<KeyStroke> KeyPlanner::lookup(std::uint32_t keysym) const {
    if (!keymap_)
        return std::nullopt;
    const xkb_keycode_t minKc = xkb_keymap_min_keycode(keymap_), maxKc = xkb_keymap_max_keycode(keymap_);
    // Keys of an ordinary keyboard first (so AltGr+E beats the multimedia KEY_EURO, Right Alt beats the virtual
    // <LVL3> key), then level-major: an unshifted key wins over a shifted one, which wins over AltGr.
    for (int rank = 0; rank < 2; ++rank)
        for (std::uint32_t level = 0; level < 4; ++level) {
            std::optional<KeyStroke> found;
            for (xkb_keycode_t kc = minKc; kc <= maxKc && kc != 0; ++kc) {
                if (keyRank(kc) != rank || xkb_keymap_num_layouts_for_key(keymap_, kc) <= layout_)
                    continue;
                if (level >= xkb_keymap_num_levels_for_key(keymap_, kc, layout_))
                    continue;
                const xkb_keysym_t* syms = nullptr;
                const int count = xkb_keymap_key_get_syms_by_level(keymap_, kc, layout_, level, &syms);
                if (count != 1 || syms[0] != keysym)
                    continue;
                auto s = strokeFor(kc, level);
                if (s && !s->other)
                    return s;
                if (s && !found)
                    found = s;
            }
            if (found)
                return found;
        }
    return std::nullopt;
}

std::uint32_t KeyPlanner::plainCode(std::uint32_t keysym) const {
    if (!keymap_)
        return 0;
    const xkb_keycode_t minKc = xkb_keymap_min_keycode(keymap_), maxKc = xkb_keymap_max_keycode(keymap_);
    for (int rank = 0; rank < 2; ++rank)
        for (xkb_keycode_t kc = minKc; kc <= maxKc && kc != 0; ++kc) {
            if (keyRank(kc) != rank || xkb_keymap_num_layouts_for_key(keymap_, kc) <= layout_)
                continue;
            const xkb_keysym_t* syms = nullptr;
            if (xkb_keymap_key_get_syms_by_level(keymap_, kc, layout_, 0, &syms) == 1 && syms[0] == keysym)
                return kc >= 8 ? kc - 8 : 0;
        }
    return 0;
}

// ---- KeyInjector --------------------------------------------------------------------------------------------------

bool KeyInjector::modifierHeld(std::uint32_t evA, std::uint32_t evB) const {
    for (const Held& h : held_)
        if (h.modifier && h.release.kind == KeyAction::Kind::Key && (h.release.value == evA || h.release.value == evB))
            return true;
    return false;
}

std::vector<std::uint32_t> KeyInjector::heldCodes(std::uint32_t evA, std::uint32_t evB) const {
    std::vector<std::uint32_t> codes;
    for (const Held& h : held_)
        if (h.modifier && h.release.kind == KeyAction::Kind::Key && (h.release.value == evA || h.release.value == evB))
            codes.push_back(h.release.value);
    return codes;
}

std::string KeyInjector::key(const seamless::KeyInput& in, bool keysymFallback, std::vector<KeyAction>& out) {
    if (!in.down) {
        // Release what the matching key-down pressed: by physical code when the controller gave one, else keysym.
        auto it = std::find_if(held_.begin(), held_.end(), [&](const Held& h) {
            return in.code != 0 ? h.code == in.code : (h.code == 0 && h.keysym == in.keysym);
        });
        if (it == held_.end() && in.code != 0)  // a controller that sent no code with the press
            it = std::find_if(held_.begin(), held_.end(), [&](const Held& h) { return h.keysym == in.keysym; });
        if (it == held_.end())
            return {};
        const KeyAction r = it->release;  // down == false
        held_.erase(it);
        // Another held entry may still keep the same key down (pressed twice): then the key stays down.
        const bool stillDown = std::any_of(held_.begin(), held_.end(), [&](const Held& h) { return h.release == r; });
        if (!stillDown)
            out.push_back(r);
        return {};
    }
    if (held_.size() >= kMaxHeld)
        return "busy";
    const std::uint32_t sym = in.keysym;

    if (isModifierKeysym(sym)) {
        std::uint32_t code = planner_.plainCode(sym);
        if (code == 0 && (sym == kLevel3Shift || sym == kModeSwitch))
            code = kEvRightAlt;
        if (code == 0) {
            switch (sym) {
                case kShiftL:
                    code = kEvLeftShift;
                    break;
                case kShiftR:
                    code = kEvRightShift;
                    break;
                case kControlL:
                    code = kEvLeftCtrl;
                    break;
                case kControlR:
                    code = kEvRightCtrl;
                    break;
                case kAltL:
                case kMetaL:
                    code = kEvLeftAlt;
                    break;
                case kAltR:
                case kMetaR:
                    code = kEvRightAlt;
                    break;
                case kSuperL:
                    code = kEvLeftMeta;
                    break;
                case kSuperR:
                    code = kEvRightMeta;
                    break;
                default:
                    break;
            }
        }
        if (code == 0)
            return {};  // Caps/Num Lock and friends the layout lacks: nothing to do
        out.push_back({KeyAction::Kind::Key, code, true});
        held_.push_back({in.code, sym, {KeyAction::Kind::Key, code, false}, true});
        return {};
    }

    const auto stroke = planner_.lookup(sym);
    if (!stroke) {
        if (!keysymFallback)
            return "unmapped";
        out.push_back({KeyAction::Kind::Keysym, sym, true});
        held_.push_back({in.code, sym, {KeyAction::Kind::Keysym, sym, false}, false});
        return {};
    }
    const bool character = isCharacterKeysym(sym);
    const bool wantShift = stroke->shift || (!character && (in.modifiers & seamless::kModShift));
    const bool wantLevel3 = stroke->level3;

    std::vector<KeyAction> before, after;
    auto tap = [&](std::uint32_t code) {  // pressed for this key only
        before.push_back({KeyAction::Kind::Key, code, true});
        after.push_back({KeyAction::Kind::Key, code, false});
    };
    auto lift = [&](const std::vector<std::uint32_t>& codes) {  // held explicitly but unwanted for this character
        for (std::uint32_t c : codes) {
            before.push_back({KeyAction::Kind::Key, c, false});
            after.push_back({KeyAction::Kind::Key, c, true});
        }
    };
    if ((in.modifiers & seamless::kModControl) && !modifierHeld(kEvLeftCtrl, kEvRightCtrl))
        tap(kEvLeftCtrl);
    if ((in.modifiers & seamless::kModAlt) && !modifierHeld(kEvLeftAlt, kEvLeftAlt))
        tap(kEvLeftAlt);
    if ((in.modifiers & seamless::kModSuper) && !modifierHeld(kEvLeftMeta, kEvRightMeta))
        tap(kEvLeftMeta);
    const bool shiftHeld = modifierHeld(kEvLeftShift, kEvRightShift);
    if (wantShift && !shiftHeld)
        tap(planner_.plainCode(kShiftL) ? planner_.plainCode(kShiftL) : kEvLeftShift);
    else if (!wantShift && shiftHeld && character)
        lift(heldCodes(kEvLeftShift, kEvRightShift));
    const std::uint32_t l3 = planner_.plainCode(kLevel3Shift) ? planner_.plainCode(kLevel3Shift) : kEvRightAlt;
    const bool l3Held = modifierHeld(l3, l3);
    if (wantLevel3 && !l3Held)
        tap(l3);
    else if (!wantLevel3 && l3Held && character)
        lift(heldCodes(l3, l3));

    out.insert(out.end(), before.begin(), before.end());
    out.push_back({KeyAction::Kind::Key, stroke->code, true});
    // Temporary modifiers go up (and lifted ones down again) right after the press, in reverse order.
    out.insert(out.end(), after.rbegin(), after.rend());
    held_.push_back({in.code, sym, {KeyAction::Kind::Key, stroke->code, false}, false});
    return {};
}

void KeyInjector::releaseAll(std::vector<KeyAction>& out) {
    std::vector<KeyAction> seen;
    for (int pass = 0; pass < 2; ++pass)
        for (const Held& h : held_)
            if (h.modifier == (pass == 1) && std::find(seen.begin(), seen.end(), h.release) == seen.end()) {
                seen.push_back(h.release);
                KeyAction r = h.release;
                r.down = false;
                out.push_back(r);
            }
    held_.clear();
}

}  // namespace remotewm::kwin
