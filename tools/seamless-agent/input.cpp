#include "input.h"

#include <unistd.h>
#include <xcb/xtest.h>

#include <algorithm>

using namespace remotewm::seamless;

namespace remotewm::agent {

namespace {
constexpr std::uint32_t kShiftL = 0xffe1, kShiftR = 0xffe2, kControlL = 0xffe3, kControlR = 0xffe4, kCapsLock = 0xffe5,
                        kAltL = 0xffe9, kAltR = 0xffea, kSuperL = 0xffeb, kSuperR = 0xffec, kNumLock = 0xff7f,
                        kLevel3Shift = 0xfe03;
constexpr std::size_t kMaxPressedKeys = 64;
constexpr std::size_t kMaxSpares = 16;
constexpr std::uint64_t kSpareIdleMs = 2000;  // a spare keycode is restored after this long without a key from the pool
constexpr std::uint64_t kSpareReuseMs =
    150;  // a client must have looked the previous symbol up before a slot is rebound

std::pair<std::uint32_t, std::uint32_t> modifierKeysyms(std::uint32_t bit) {
    switch (bit) {
        case kModShift:
            return {kShiftL, kShiftR};
        case kModControl:
            return {kControlL, kControlR};
        case kModAlt:
            return {kAltL, kAltR};
        default:
            return {kSuperL, kSuperR};
    }
}
bool isLowerLetter(std::uint32_t k) {
    return (k >= 'a' && k <= 'z') || (k >= 0xe0 && k <= 0xfe && k != 0xf7);
}
bool isUpperLetter(std::uint32_t k) {
    return (k >= 'A' && k <= 'Z') || (k >= 0xc0 && k <= 0xde && k != 0xd7);
}
// Shift, Control, Caps/Shift lock, Meta, Alt, Super, Hyper, ISO level shifts/latches/locks, Mode_switch, Num_Lock.
bool isModifierKeysym(std::uint32_t k) {
    return (k >= 0xffe1 && k <= 0xffee) || (k >= 0xfe01 && k <= 0xfe13) || k == 0xff7e || k == kNumLock;
}
// Keysyms that stand for a character (Latin-1, the legacy character sets, Unicode keysyms) as opposed to
// function / editing / keypad / modifier keys. For characters the keysym alone decides Shift and AltGr.
bool isCharacterKeysym(std::uint32_t k) {
    return (k >= 0x20 && k < 0xfd00) || k >= 0x01000000;
}
bool isKeypadKeysym(std::uint32_t k) {
    return k >= 0xff80 && k <= 0xffbd;
}
}  // namespace

Input::Input(X& x) : x_(x) {
    const auto* ext = xcb_get_extension_data(x_.c, &xcb_test_id);
    if (!ext || !ext->present)
        return;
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
        if (pred())
            return true;
        if (nowMs() >= until)
            return false;
        usleep(8000);
    }
}

// Round trip: when this returns the server has processed everything injected so far, so a "result" sent to
// the controller means the events are in the server, not merely in our output buffer.
void Input::sync() {
    (void)own(xcb_get_input_focus_reply(x_.c, xcb_get_input_focus(x_.c), nullptr));
}

void Input::loadMapping() {
    mapStale_ = false;
    const xcb_setup_t* setup = xcb_get_setup(x_.c);
    minCode_ = setup->min_keycode;
    maxCode_ = setup->max_keycode;
    syms_.clear();
    perCode_ = 0;
    level3Code_ = 0;
    numLockMask_ = 0;
    lockIsCaps_ = false;
    auto r = own(xcb_get_keyboard_mapping_reply(
        x_.c, xcb_get_keyboard_mapping(x_.c, minCode_, static_cast<std::uint8_t>(maxCode_ - minCode_ + 1)), nullptr));
    if (!r || r->keysyms_per_keycode == 0)
        return;
    perCode_ = r->keysyms_per_keycode;
    const xcb_keysym_t* k = xcb_get_keyboard_mapping_keysyms(r.get());
    syms_.assign(k, k + xcb_get_keyboard_mapping_keysyms_length(r.get()));
    // Which modifier bits are Num Lock / AltGr, and is Lock a Caps Lock.
    if (auto m = own(xcb_get_modifier_mapping_reply(x_.c, xcb_get_modifier_mapping(x_.c), nullptr))) {
        const xcb_keycode_t* codes = xcb_get_modifier_mapping_keycodes(m.get());
        const std::size_t per = m->keycodes_per_modifier;
        const std::size_t total = static_cast<std::size_t>(xcb_get_modifier_mapping_keycodes_length(m.get()));
        for (std::size_t mod = 0; mod < 8 && (mod + 1) * per <= total; ++mod)
            for (std::size_t i = 0; i < per; ++i) {
                const xcb_keycode_t code = codes[mod * per + i];
                if (code < minCode_ || code > maxCode_)
                    continue;
                for (std::size_t col = 0; col < perCode_; ++col) {
                    const xcb_keysym_t sym = symAt(static_cast<std::size_t>(code - minCode_), col);
                    if (sym == kNumLock)
                        numLockMask_ = static_cast<std::uint16_t>(1u << mod);
                    else if (sym == kLevel3Shift && level3Code_ == 0 && mod >= 3)
                        level3Code_ = code;
                    else if (sym == kCapsLock && mod == 1)
                        lockIsCaps_ = true;
                }
            }
    }
    // A spare whose mapping somebody else replaced is no longer ours.
    for (Spare& s : spares_)
        if (s.keysym != 0 && symAt(static_cast<std::size_t>(s.code - minCode_), 0) != s.keysym)
            s.keysym = 0;
}

xcb_keysym_t Input::symAt(std::size_t codeIndex, std::size_t column) const {
    if (column >= perCode_)
        return XCB_NO_SYMBOL;
    const std::size_t i = codeIndex * perCode_ + column;
    return i < syms_.size() ? syms_[i] : static_cast<xcb_keysym_t>(XCB_NO_SYMBOL);
}

Input::Spare* Input::spareFor(xcb_keycode_t code) {
    for (Spare& s : spares_)
        if (s.code == code)
            return &s;
    return nullptr;
}

// Finds the keysym in the current keymap. Core keyboard-mapping columns of an XKB server are
// group1/level1, group1/level2, group2/level1, group2/level2, group1/level3, group1/level4: columns 0,1 are
// plain / Shift, columns 4,5 are AltGr / AltGr+Shift. Lower levels win; group 2 is not used.
bool Input::lookup(std::uint32_t keysym, KeyRef& out) {
    if (mapStale_)
        loadMapping();
    if (perCode_ == 0)
        return false;
    const std::size_t codes = syms_.size() / perCode_;
    for (std::size_t col : {std::size_t{0}, std::size_t{1}, std::size_t{4}, std::size_t{5}}) {
        if (col >= perCode_ || (col >= 4 && level3Code_ == 0))
            continue;
        for (std::size_t i = 0; i < codes; ++i) {
            if (symAt(i, col) != keysym)
                continue;
            const std::size_t base = col & ~std::size_t{1};
            const xcb_keysym_t s0 = symAt(i, base);
            xcb_keysym_t s1 = symAt(i, base + 1);
            // X core rule: a keycode that only lists a lowercase letter produces the uppercase letter with Shift.
            if (s1 == XCB_NO_SYMBOL)
                s1 = isLowerLetter(s0) ? s0 - 0x20 : s0;
            KeyRef k;
            k.code = static_cast<xcb_keycode_t>(minCode_ + i);
            k.shift = (col & 1) != 0 && s0 != keysym;
            k.level3 = col >= 4;
            k.shiftMatters = s0 != s1;
            k.alpha = isLowerLetter(s0) && s1 == s0 - 0x20;
            k.keypad = isKeypadKeysym(s0) || isKeypadKeysym(s1);
            k.spare = spareFor(k.code) != nullptr;
            out = k;
            return true;
        }
    }
    if (isUpperLetter(keysym)) {  // the implicit uppercase of a single-symbol letter key (see above)
        for (std::size_t i = 0; i < codes; ++i)
            if (symAt(i, 0) == keysym + 0x20 && symAt(i, 1) == XCB_NO_SYMBOL) {
                KeyRef k;
                k.code = static_cast<xcb_keycode_t>(minCode_ + i);
                k.shift = k.shiftMatters = k.alpha = true;
                out = k;
                return true;
            }
    }
    return false;
}

// Binds `keysym` to an otherwise unused keycode (the way xdotool types symbols the layout lacks). The
// binding stays until the pool has been idle for kSpareIdleMs (idle()) or the slot is needed for another
// symbol: restoring it right after the key event would race with the client, which fetches the keymap only
// when it processes the MappingNotify and would then no longer find the symbol.
bool Input::mapSpare(std::uint32_t keysym, KeyRef& out) {
    if (mapStale_)
        loadMapping();
    if (perCode_ == 0)
        return false;
    Spare* slot = nullptr;
    for (Spare& s : spares_)
        if (s.keysym == 0) {
            slot = &s;
            break;
        }
    if (!slot && spares_.size() < kMaxSpares) {
        const std::size_t codes = syms_.size() / perCode_;
        for (std::size_t i = codes; i-- > 0 && !slot;) {
            const auto code = static_cast<xcb_keycode_t>(minCode_ + i);
            bool empty = spareFor(code) == nullptr;
            for (std::size_t j = 0; j < perCode_ && empty; ++j)
                empty = symAt(i, j) == XCB_NO_SYMBOL;
            if (empty) {
                spares_.push_back(Spare{code, 0, 0});
                slot = &spares_.back();
            }
        }
    }
    if (!slot) {  // every slot is bound: take the one used longest ago that is not held down
        for (Spare& s : spares_)
            if (!codeDown(s.code) && (!slot || s.lastUsed < slot->lastUsed))
                slot = &s;
        if (!slot)
            return false;
        const std::uint64_t now = nowMs();
        if (now < slot->lastUsed + kSpareReuseMs) {
            xcb_flush(x_.c);
            usleep(static_cast<useconds_t>((slot->lastUsed + kSpareReuseMs - now) * 1000));
        }
    }
    const std::vector<xcb_keysym_t> row(perCode_, keysym);  // every level: no modifier can change the symbol
    xcb_change_keyboard_mapping(x_.c, 1, slot->code, perCode_, row.data());
    // Round trip so the server has applied the mapping (and queued MappingNotify to clients) before the key event.
    (void)own(xcb_get_input_focus_reply(x_.c, xcb_get_input_focus(x_.c), nullptr));
    slot->keysym = keysym;
    slot->lastUsed = nowMs();
    loadMapping();
    slot = spareFor(slot->code);
    if (!slot || slot->keysym != keysym)
        return false;  // the server did not take the mapping
    KeyRef k;
    k.code = slot->code;
    k.spare = true;
    out = k;
    return true;
}

void Input::restoreSpares() {
    if (perCode_ == 0)
        return;
    const std::vector<xcb_keysym_t> row(perCode_, XCB_NO_SYMBOL);
    for (Spare& s : spares_) {
        if (s.keysym == 0)
            continue;
        if (codeDown(s.code))
            releaseCode(s.code);
        xcb_change_keyboard_mapping(x_.c, 1, s.code, perCode_, row.data());
        s.keysym = 0;
        mapStale_ = true;
    }
    xcb_flush(x_.c);
}

void Input::idle(std::uint64_t now) {
    if (timeoutMs(now) == 0)
        restoreSpares();
}

int Input::timeoutMs(std::uint64_t now) const {
    std::uint64_t last = 0;
    bool mapped = false;
    for (const Spare& s : spares_) {
        if (s.keysym == 0)
            continue;
        if (codeDown(s.code))
            return -1;  // still held: nothing to restore yet
        mapped = true;
        last = std::max(last, s.lastUsed);
    }
    if (!mapped)
        return -1;
    return now >= last + kSpareIdleMs ? 0 : static_cast<int>(last + kSpareIdleMs - now);
}

xcb_keycode_t Input::plainKeycode(std::uint32_t keysym) {
    if (mapStale_)
        loadMapping();
    if (perCode_ == 0)
        return 0;
    const std::size_t codes = syms_.size() / perCode_;
    for (std::size_t i = 0; i < codes; ++i)
        if (symAt(i, 0) == keysym)
            return static_cast<xcb_keycode_t>(minCode_ + i);
    return 0;
}

bool Input::codeDown(xcb_keycode_t code) const {
    if (code == 0)
        return false;
    for (const Press& p : pressed_)
        if (p.code == code)
            return true;
    return false;
}

bool Input::keysymDown(std::uint32_t a, std::uint32_t b) const {
    for (const Press& p : pressed_)
        if (p.code != 0 && (p.keysym == a || p.keysym == b))
            return true;
    return false;
}

void Input::releaseCode(xcb_keycode_t code) {
    if (code == 0)
        return;
    fake(XCB_KEY_RELEASE, code);
    std::erase_if(pressed_, [&](const Press& p) { return p.code == code; });
}

void Input::releaseKeys() {
    // Ordinary keys first, modifiers last: nothing is ever seen without the modifiers it was typed with.
    for (int pass = 0; pass < 2; ++pass)
        for (const Press& p : pressed_)
            if (p.code != 0 && isModifierKeysym(p.keysym) == (pass == 1))
                fake(XCB_KEY_RELEASE, p.code);
    pressed_.clear();
}

std::uint16_t Input::serverModifiers() {
    auto q = own(xcb_query_pointer_reply(x_.c, xcb_query_pointer(x_.c, x_.root), nullptr));
    return q ? q->mask : std::uint16_t{0};
}

void Input::takeKeyboard(int client) {
    if (keyClient_ != client && !pressed_.empty())
        releaseKeys();  // nothing of the previous client's leaks into this one's input
    keyClient_ = client;
}

void Input::releaseButtons() {
    for (std::uint8_t b = 1; b < 10; ++b)
        if (pressedButtons_ & (1u << b))
            fake(XCB_BUTTON_RELEASE, b);
    pressedButtons_ = 0;
}

void Input::releaseHeldButtons() {
    if (!available_)
        return;
    releaseButtons();
    buttonClient_ = 0;
    sync();
}

void Input::clientGone(int client) {
    if (!available_)
        return;
    if (keyClient_ == client) {
        releaseKeys();
        keyTarget_ = 0;
        keyClient_ = 0;
    }
    if (buttonClient_ == client) {
        releaseButtons();
        buttonClient_ = 0;
    }
    sync();
}

std::string Input::pointer(int client, const RemoteWindow& w, const PointerInput& in, int desktopW, int desktopH) {
    if (!available_)
        return "unsupported";
    if (pressedButtons_ != 0 && buttonClient_ != client) {
        // Another client is in the middle of a click / drag.
        if (in.action == PointerInput::Action::ButtonUp)
            return {};  // its press was already released at the takeover
        if (in.action != PointerInput::Action::ButtonDown)
            return "pointer_busy";
        releaseButtons();
    }
    if (in.x < 0 || in.y < 0 || in.x >= w.rect.w || in.y >= w.rect.h)
        return "out_of_bounds";
    const int rx = w.rect.x + in.x, ry = w.rect.y + in.y;
    // The X pointer cannot leave the screen: a point of a window that hangs off-screen is visible in the
    // per-window stream but cannot be clicked until the window is moved.
    if (rx < 0 || ry < 0 || rx >= desktopW || ry >= desktopH)
        return "off_screen";
    const auto win = static_cast<xcb_window_t>(w.id);
    const bool act = in.action != PointerInput::Action::Move && in.action != PointerInput::Action::ButtonUp;
    fake(XCB_MOTION_NOTIFY, 0, static_cast<std::int16_t>(rx), static_cast<std::int16_t>(ry));
    if (!w.state.overrideRedirect && in.action != PointerInput::Action::ButtonUp) {
        const xcb_window_t top = x_.topLevelOf(win);
        if (top == 0)
            return "not_found";
        auto onTop = [&] {
            auto q = own(xcb_query_pointer_reply(x_.c, xcb_query_pointer(x_.c, x_.root), nullptr));
            return q && q->child == top;
        };
        if (!onTop()) {
            x_.raise(win);
            // A click must not land on whatever covers the window; a hover is best effort.
            if (act && !waitUntil(400, onTop))
                return "occluded";
        }
        if (in.action == PointerInput::Action::ButtonDown && !x_.isActive(win) && x_.activate(win))
            waitUntil(300, [&] { return x_.isActive(win); });  // some windows refuse focus (WM_HINTS): still clickable
    }
    switch (in.action) {
        case PointerInput::Action::Move:
            break;
        case PointerInput::Action::ButtonDown:
            takeKeyboard(client);  // a click must not be modified by keys another client holds
            buttonClient_ = client;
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
                for (std::int32_t i = 0; i < (n < 0 ? -n : n); ++i) {
                    fake(XCB_BUTTON_PRESS, b);
                    fake(XCB_BUTTON_RELEASE, b);
                }
            };
            steps(in.wheelY, 4, 5);
            steps(in.wheelX, 6, 7);
            break;
        }
    }
    if (in.action == PointerInput::Action::Move)
        xcb_flush(x_.c);
    else
        sync();
    return {};
}

void Input::keyUp(const KeyInput& in) {
    auto it = pressed_.end();
    // 1. the press with the same physical key identity, 2. the press of the same keysym, 3. a held keycode that
    // carries this keysym on some level ('>' was pressed, Shift was released first, '.' is released).
    if (in.code != 0)
        it = std::find_if(pressed_.begin(), pressed_.end(), [&](const Press& p) { return p.id == in.code; });
    if (it == pressed_.end())
        it = std::find_if(pressed_.begin(), pressed_.end(), [&](const Press& p) { return p.keysym == in.keysym; });
    if (it == pressed_.end() && !isModifierKeysym(in.keysym)) {
        if (mapStale_)
            loadMapping();
        it = std::find_if(pressed_.begin(), pressed_.end(), [&](const Press& p) {
            if (p.code == 0 || p.code < minCode_ || isModifierKeysym(p.keysym))
                return false;
            for (std::size_t col = 0; col < perCode_; ++col)
                if (symAt(static_cast<std::size_t>(p.code - minCode_), col) == in.keysym)
                    return true;
            return false;
        });
    }
    if (it == pressed_.end())
        return;  // never pressed by us (e.g. the press was refused): nothing to undo
    if (it->code != 0)
        fake(XCB_KEY_RELEASE, it->code);
    pressed_.erase(it);
    sync();
}

std::string Input::key(int client, const RemoteWindow& w, const KeyInput& in) {
    if (!available_)
        return "unsupported";
    if (!in.down) {
        if (client == keyClient_)
            keyUp(in);  // else: released when the keyboard changed hands
        return {};
    }
    takeKeyboard(client);
    const auto win = static_cast<xcb_window_t>(w.id);
    if (keyTarget_ != win) {  // typing moves to another window: nothing held for the old one may leak into it
        releaseKeys();
        keyTarget_ = win;
        keyTargetManaged_ = !w.state.overrideRedirect;
    }
    if (!w.state.overrideRedirect && !x_.isActive(win)) {
        releaseKeys();
        if (!x_.activate(win))
            return "unsupported";
        if (!waitUntil(500, [&] { return x_.isActive(win); }))
            return "focus_failed";  // never type into another window
    }
    KeyRef k;
    if (!lookup(in.keysym, k) && !mapSpare(in.keysym, k))
        return "unknown_keysym";
    if (Spare* s = spareFor(k.code))
        s->lastUsed = nowMs();
    // A key that is still down (auto-repeat from the controller, or a release that never came) is released
    // first: the X server ignores a press of a key that is already down.
    if (codeDown(k.code))
        releaseCode(k.code);
    std::erase_if(pressed_, [&](const Press& p) { return p.keysym == in.keysym || (in.code != 0 && p.id == in.code); });
    if (pressed_.size() >= kMaxPressedKeys)
        return "too_many_keys";

    if (isModifierKeysym(in.keysym)) {  // the user's own modifier key: a plain key, held until its release
        fake(XCB_KEY_PRESS, k.code);
        pressed_.push_back(Press{in.keysym, in.code, k.code});
        sync();
        return {};
    }

    const bool character = isCharacterKeysym(in.keysym);
    const bool shiftDown = keysymDown(kShiftL, kShiftR);
    const bool level3Down = level3Code_ != 0 && codeDown(level3Code_);
    bool command = false;  // Control / Alt / Super involved: a shortcut, not text
    std::vector<xcb_keycode_t> pressedTemp, releasedTemp;
    auto press = [&](xcb_keycode_t code) {
        if (code == 0 || codeDown(code))
            return;
        fake(XCB_KEY_PRESS, code);
        pressedTemp.push_back(code);
    };
    auto release = [&](std::uint32_t a, std::uint32_t b) {
        for (const Press& p : pressed_)
            if (p.code != 0 && (p.keysym == a || p.keysym == b)) {
                fake(XCB_KEY_RELEASE, p.code);
                releasedTemp.push_back(p.code);
            }
    };
    for (std::uint32_t bit : {kModControl, kModAlt, kModSuper}) {
        const auto [l, r] = modifierKeysyms(bit);
        const bool held = keysymDown(l, r);
        command = command || held || (in.modifiers & bit) != 0;
        if ((in.modifiers & bit) != 0 && !held)
            press(plainKeycode(l));
    }
    if (!k.spare) {
        bool wantShift = k.shift;
        if ((k.alpha && lockIsCaps_) || (k.keypad && k.shiftMatters && numLockMask_ != 0)) {
            const std::uint16_t mask = serverModifiers();
            if (k.alpha && lockIsCaps_ && (mask & XCB_MOD_MASK_LOCK))
                wantShift = !wantShift;
            if (k.keypad && k.shiftMatters && (mask & numLockMask_))
                wantShift = !wantShift;
        }
        if (command && k.alpha) {
            // Ctrl+C vs Ctrl+Shift+C: with a command modifier the user's own Shift key decides, not the case of
            // the letter (which Caps Lock or the controller's toolkit may have changed).
        } else if (wantShift && !shiftDown) {
            press(plainKeycode(kShiftL) ? plainKeycode(kShiftL) : plainKeycode(kShiftR));
        } else if (!wantShift && shiftDown && character && k.shiftMatters && !command) {
            release(kShiftL, kShiftR);  // e.g. the local layout needs Shift for this character, the remote one does not
        } else if (!wantShift && !shiftDown && !character && (in.modifiers & kModShift) != 0) {
            press(plainKeycode(kShiftL));  // Shift+Tab, Shift+Left reported through the modifier mask only
        }
        if (k.level3 && !level3Down)
            press(level3Code_);
        else if (!k.level3 && level3Down && character && !command)
            release(kLevel3Shift, kLevel3Shift);
    }
    fake(XCB_KEY_PRESS, k.code);
    const bool synthesized = !pressedTemp.empty() || !releasedTemp.empty();
    if (synthesized) {
        // Tap: the key must not stay down without the modifiers that give it its meaning (server-side
        // auto-repeat would repeat another character). The controller's own repeats tap it again.
        fake(XCB_KEY_RELEASE, k.code);
        pressed_.push_back(Press{in.keysym, in.code, 0});
    } else {
        pressed_.push_back(Press{in.keysym, in.code, k.code});
    }
    for (auto it = pressedTemp.rbegin(); it != pressedTemp.rend(); ++it)
        fake(XCB_KEY_RELEASE, *it);
    for (xcb_keycode_t code : releasedTemp)
        fake(XCB_KEY_PRESS, code);
    sync();
    return {};
}

void Input::focusCheck() {
    if (!available_ || pressed_.empty() || keyTarget_ == 0 || !keyTargetManaged_)
        return;
    if (x_.isActive(keyTarget_))
        return;
    releaseKeys();
    sync();
}

void Input::releaseAll(bool restoreMapping) {
    if (!available_)
        return;
    releaseKeys();
    keyTarget_ = 0;
    releaseButtons();
    keyClient_ = buttonClient_ = 0;
    if (restoreMapping)
        restoreSpares();
    sync();
}

}  // namespace remotewm::agent
