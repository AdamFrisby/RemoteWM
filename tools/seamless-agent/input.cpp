#include "input.h"

#include <unistd.h>
#include <xcb/xtest.h>

using namespace rws::seamless;

namespace rws::agent {

namespace {
constexpr std::uint32_t kShiftL = 0xffe1, kShiftR = 0xffe2, kControlL = 0xffe3, kControlR = 0xffe4, kAltL = 0xffe9,
                        kAltR = 0xffea, kSuperL = 0xffeb, kSuperR = 0xffec;
constexpr std::size_t kMaxPressedKeys = 64;

std::pair<std::uint32_t, std::uint32_t> modifierKeysyms(std::uint32_t bit) {
    switch (bit) {
        case kModShift: return {kShiftL, kShiftR};
        case kModControl: return {kControlL, kControlR};
        case kModAlt: return {kAltL, kAltR};
        default: return {kSuperL, kSuperR};
    }
}
}  // namespace

Input::Input(X& x) : x_(x) {
    const auto* ext = xcb_get_extension_data(x_.c, &xcb_test_id);
    if (!ext || !ext->present) return;
    auto v = own(xcb_test_get_version_reply(x_.c, xcb_test_get_version(x_.c, 2, 2), nullptr));
    available_ = v != nullptr;
}

void Input::fake(std::uint8_t type, std::uint8_t detail, std::int16_t x, std::int16_t y) {
    xcb_test_fake_input(x_.c, type, detail, XCB_CURRENT_TIME, type == XCB_MOTION_NOTIFY ? x_.root : XCB_NONE, x, y, 0);
}

bool Input::waitUntil(int timeoutMs, const std::function<bool()>& pred) {
    const std::uint64_t until = nowMs() + static_cast<std::uint64_t>(timeoutMs);
    for (;;) {
        xcb_flush(x_.c);
        if (pred()) return true;
        if (nowMs() >= until) return false;
        usleep(8000);
    }
}

void Input::loadMapping() {
    mapStale_ = false;
    const xcb_setup_t* setup = xcb_get_setup(x_.c);
    minCode_ = setup->min_keycode;
    maxCode_ = setup->max_keycode;
    syms_.clear();
    perCode_ = 0;
    auto r = own(xcb_get_keyboard_mapping_reply(
        x_.c, xcb_get_keyboard_mapping(x_.c, minCode_, static_cast<std::uint8_t>(maxCode_ - minCode_ + 1)), nullptr));
    if (!r) return;
    perCode_ = r->keysyms_per_keycode;
    const xcb_keysym_t* k = xcb_get_keyboard_mapping_keysyms(r.get());
    syms_.assign(k, k + xcb_get_keyboard_mapping_keysyms_length(r.get()));
}

bool Input::lookup(std::uint32_t keysym, KeyRef& out) {
    if (mapStale_) loadMapping();
    if (perCode_ == 0) return false;
    const std::size_t codes = syms_.size() / perCode_;
    for (int level = 0; level < 2 && level < perCode_; ++level)
        for (std::size_t i = 0; i < codes; ++i)
            if (syms_[i * perCode_ + static_cast<std::size_t>(level)] == keysym) {
                out.code = static_cast<xcb_keycode_t>(minCode_ + i);
                // Level 1 needs Shift unless both levels carry the same symbol.
                out.shift = level == 1 && syms_[i * perCode_] != keysym;
                return true;
            }
    // X core rule: a keycode that only lists a lowercase letter also produces the uppercase letter with Shift.
    if (keysym >= 'A' && keysym <= 'Z') {
        KeyRef lower;
        if (lookup(keysym + 0x20, lower) && !lower.shift) { out = {lower.code, true}; return true; }
    }
    return false;
}

// Binds `keysym` to an otherwise unused keycode (the way xdotool types symbols the layout lacks).
bool Input::mapSpare(std::uint32_t keysym, KeyRef& out) {
    if (mapStale_) loadMapping();
    if (perCode_ == 0) return false;
    if (spare_ == 0) {
        const std::size_t codes = syms_.size() / perCode_;
        for (std::size_t i = codes; i-- > 0;) {
            bool empty = true;
            for (std::size_t j = 0; j < perCode_; ++j) empty = empty && syms_[i * perCode_ + j] == XCB_NO_SYMBOL;
            if (empty) { spare_ = static_cast<xcb_keycode_t>(minCode_ + i); break; }
        }
        if (spare_ == 0) return false;
    }
    for (const auto& [_, code] : pressedKeys_)
        if (code == spare_) return false;  // still held for another symbol
    std::vector<xcb_keysym_t> row(perCode_, XCB_NO_SYMBOL);
    row[0] = keysym;
    if (perCode_ > 1) row[1] = keysym;
    xcb_change_keyboard_mapping(x_.c, 1, spare_, perCode_, row.data());
    spareMapped_ = true;
    // Round trip so the server has applied the mapping (and queued MappingNotify to clients) before the key event.
    (void)own(xcb_get_input_focus_reply(x_.c, xcb_get_input_focus(x_.c), nullptr));
    mapStale_ = true;
    out = {spare_, false};
    return true;
}

xcb_keycode_t Input::modifierKeycode(std::uint32_t bit) {
    KeyRef k;
    return lookup(modifierKeysyms(bit).first, k) ? k.code : static_cast<xcb_keycode_t>(0);
}

bool Input::modifierHeld(std::uint32_t bit) const {
    const auto [l, r] = modifierKeysyms(bit);
    return pressedKeys_.contains(l) || pressedKeys_.contains(r);
}

std::string Input::pointer(const RemoteWindow& w, const PointerInput& in, int desktopW, int desktopH) {
    if (!available_) return "unsupported";
    if (in.x < 0 || in.y < 0 || in.x >= w.rect.w || in.y >= w.rect.h) return "out_of_bounds";
    const int rx = w.rect.x + in.x, ry = w.rect.y + in.y;
    // The X pointer cannot leave the screen: a point of a window that hangs off-screen is visible in the
    // per-window stream but cannot be clicked until the window is moved.
    if (rx < 0 || ry < 0 || rx >= desktopW || ry >= desktopH) return "off_screen";
    const auto win = static_cast<xcb_window_t>(w.id);
    const bool act = in.action != PointerInput::Action::Move && in.action != PointerInput::Action::ButtonUp;
    fake(XCB_MOTION_NOTIFY, 0, static_cast<std::int16_t>(rx), static_cast<std::int16_t>(ry));
    if (!w.state.overrideRedirect && in.action != PointerInput::Action::ButtonUp) {
        const xcb_window_t top = x_.topLevelOf(win);
        if (top == 0) return "not_found";
        auto onTop = [&] {
            auto q = own(xcb_query_pointer_reply(x_.c, xcb_query_pointer(x_.c, x_.root), nullptr));
            return q && q->child == top;
        };
        if (!onTop()) {
            x_.raise(win);
            // A click must not land on whatever covers the window; a hover is best effort.
            if (act && !waitUntil(400, onTop)) return "occluded";
        }
        if (in.action == PointerInput::Action::ButtonDown && !x_.isActive(win) && x_.activate(win))
            waitUntil(300, [&] { return x_.isActive(win); });  // some windows refuse focus (WM_HINTS): still clickable
    }
    switch (in.action) {
        case PointerInput::Action::Move: break;
        case PointerInput::Action::ButtonDown:
            fake(XCB_BUTTON_PRESS, in.button);
            pressedButtons_ |= 1u << in.button;
            break;
        case PointerInput::Action::ButtonUp:
            fake(XCB_BUTTON_RELEASE, in.button);
            pressedButtons_ &= ~(1u << in.button);
            break;
        case PointerInput::Action::Wheel: {
            auto steps = [&](std::int32_t n, std::uint8_t neg, std::uint8_t pos) {
                const std::uint8_t b = n < 0 ? neg : pos;
                for (std::int32_t i = 0; i < (n < 0 ? -n : n); ++i) { fake(XCB_BUTTON_PRESS, b); fake(XCB_BUTTON_RELEASE, b); }
            };
            steps(in.wheelY, 4, 5);
            steps(in.wheelX, 6, 7);
            break;
        }
    }
    xcb_flush(x_.c);
    return {};
}

std::string Input::key(const RemoteWindow& w, const KeyInput& in) {
    if (!available_) return "unsupported";
    if (!in.down) {
        auto it = pressedKeys_.find(in.keysym);
        if (it == pressedKeys_.end()) return {};  // never pressed by us (e.g. the press was refused): nothing to undo
        fake(XCB_KEY_RELEASE, it->second);
        pressedKeys_.erase(it);
        xcb_flush(x_.c);
        return {};
    }
    const auto win = static_cast<xcb_window_t>(w.id);
    if (!w.state.overrideRedirect && !x_.isActive(win)) {
        if (!x_.activate(win)) return "unsupported";
        if (!waitUntil(500, [&] { return x_.isActive(win); })) return "focus_failed";  // never type into another window
    }
    if (auto it = pressedKeys_.find(in.keysym); it != pressedKeys_.end()) {  // auto-repeat: press again
        fake(XCB_KEY_PRESS, it->second);
        xcb_flush(x_.c);
        return {};
    }
    if (pressedKeys_.size() >= kMaxPressedKeys) return "too_many_keys";
    KeyRef k;
    if (!lookup(in.keysym, k) && !mapSpare(in.keysym, k)) return "unknown_keysym";
    std::vector<xcb_keycode_t> temporary;
    auto hold = [&](std::uint32_t bit) {
        if (modifierHeld(bit)) return;
        if (const xcb_keycode_t code = modifierKeycode(bit)) { fake(XCB_KEY_PRESS, code); temporary.push_back(code); }
    };
    for (std::uint32_t bit : {kModControl, kModAlt, kModSuper, kModShift})
        if ((in.modifiers & bit) || (bit == kModShift && k.shift)) hold(bit);
    fake(XCB_KEY_PRESS, k.code);
    pressedKeys_[in.keysym] = k.code;
    for (auto it = temporary.rbegin(); it != temporary.rend(); ++it) fake(XCB_KEY_RELEASE, *it);
    xcb_flush(x_.c);
    return {};
}

void Input::releaseAll() {
    if (!available_) return;
    for (const auto& [_, code] : pressedKeys_) fake(XCB_KEY_RELEASE, code);
    pressedKeys_.clear();
    for (std::uint8_t b = 1; b < 10; ++b)
        if (pressedButtons_ & (1u << b)) fake(XCB_BUTTON_RELEASE, b);
    pressedButtons_ = 0;
    if (spareMapped_ && spare_ != 0 && perCode_ != 0) {
        const std::vector<xcb_keysym_t> row(perCode_, XCB_NO_SYMBOL);
        xcb_change_keyboard_mapping(x_.c, 1, spare_, perCode_, row.data());
        spareMapped_ = false;
        mapStale_ = true;
    }
    xcb_flush(x_.c);
}

}  // namespace rws::agent
