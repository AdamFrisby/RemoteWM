#include "remotewm/input/encoders.h"

#include <algorithm>
#include <cstdlib>

#include "remotewm/input/keymap.h"

namespace remotewm::input {
namespace {

void pushUnicode(std::vector<RdpKeyEvent>& out, char32_t c, bool pressed) {
    if (c == 0 || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF))
        return;
    const std::uint16_t flags = pressed ? 0 : rdp::KbdFlagsRelease;
    if (c < 0x10000) {
        out.push_back({true, flags, static_cast<std::uint16_t>(c)});
    } else {
        const char32_t v = c - 0x10000;
        out.push_back({true, flags, static_cast<std::uint16_t>(0xD800 + (v >> 10))});
        out.push_back({true, flags, static_cast<std::uint16_t>(0xDC00 + (v & 0x3FF))});
    }
}

bool isPrintableKey(const KeyInfo* k) {
    return k && (k->flags & KeyPrintable);
}

std::uint16_t clampCoord(std::int32_t v) {
    return static_cast<std::uint16_t>(std::clamp(v, 0, 0xFFFF));
}

int wheelClicks(std::int32_t delta) {
    if (delta == 0)
        return 0;
    int n = std::abs(delta) / 120;
    if (n == 0)
        n = 1;
    return std::min(n, 16);
}

}  // namespace

std::vector<RdpKeyEvent> encodeRdpKey(const KeyEvent& ev, KeyboardMode mode) {
    std::vector<RdpKeyEvent> out;
    if (ev.usage == kNoUsage) {  // committed text
        if (mode == KeyboardMode::Physical)
            return out;
        if (ev.pressed) {
            pushUnicode(out, ev.unicode, true);
            pushUnicode(out, ev.unicode, false);
        }
        return out;
    }
    const KeyInfo* k = keyInfo(ev.usage);
    if (mode == KeyboardMode::Text && isPrintableKey(k) && !(ev.modifiers & kCommandModMask)) {
        if (ev.deadKey || ev.unicode < 0x20 || ev.unicode == 0x7F)
            return out;  // composed text arrives separately
        pushUnicode(out, ev.unicode, ev.pressed);
        return out;
    }
    const auto sc = usageToRdpScancode(ev.usage);
    if (!sc) {
        if (mode != KeyboardMode::Physical && ev.unicode >= 0x20)
            pushUnicode(out, ev.unicode, ev.pressed);
        return out;
    }
    std::uint16_t state = 0;
    if (!ev.pressed)
        state = rdp::KbdFlagsRelease;
    else if (ev.repeat)
        state = rdp::KbdFlagsDown;
    if (sc->extended1) {
        out.push_back({false, static_cast<std::uint16_t>(state | rdp::KbdFlagsExtended1), 0x1D});
        out.push_back({false, state, sc->code});
        return out;
    }
    out.push_back({false, static_cast<std::uint16_t>(state | (sc->extended ? rdp::KbdFlagsExtended : 0)), sc->code});
    return out;
}

std::uint16_t rdpWheelRotation(std::int32_t delta) noexcept {
    const std::int32_t d = std::clamp(delta, -255, 255);
    return static_cast<std::uint16_t>(static_cast<std::uint32_t>(d) & rdp::WheelRotationMask);
}

std::vector<RdpPointerEvent> encodeRdpPointer(const PointerEvent& ev, bool relative) {
    using Kind = RdpPointerEvent::Kind;
    std::vector<RdpPointerEvent> out;
    switch (ev.kind) {
        case PointerEvent::Kind::Move:
            if (relative)
                out.push_back({Kind::Relative, rdp::PtrFlagsMove, ev.dx, ev.dy});
            else
                out.push_back({Kind::Mouse, rdp::PtrFlagsMove, ev.x, ev.y});
            break;
        case PointerEvent::Kind::Button: {
            std::uint16_t f = 0;
            Kind kind = Kind::Mouse;
            switch (ev.button) {
                case PointerButton::Left:
                    f = rdp::PtrFlagsButton1;
                    break;
                case PointerButton::Right:
                    f = rdp::PtrFlagsButton2;
                    break;
                case PointerButton::Middle:
                    f = rdp::PtrFlagsButton3;
                    break;
                case PointerButton::Back:
                    f = rdp::PtrXFlagsButton1;
                    kind = Kind::ExtendedMouse;
                    break;
                case PointerButton::Forward:
                    f = rdp::PtrXFlagsButton2;
                    kind = Kind::ExtendedMouse;
                    break;
                case PointerButton::None:
                    return out;
            }
            if (ev.pressed)
                f = static_cast<std::uint16_t>(f | rdp::PtrFlagsDown);  // same bit as PtrXFlagsDown
            if (relative && kind == Kind::Mouse)
                out.push_back({Kind::Relative, f, 0, 0});
            else
                out.push_back({kind, f, ev.x, ev.y});
            break;
        }
        case PointerEvent::Kind::Wheel: {
            auto emit = [&](std::int32_t delta, std::uint16_t base) {
                while (delta != 0) {
                    const std::int32_t step = std::clamp(delta, -255, 255);
                    out.push_back({Kind::Mouse, static_cast<std::uint16_t>(base | rdpWheelRotation(step)), ev.x, ev.y});
                    delta -= step;
                    if (out.size() >= 32)
                        break;
                }
            };
            emit(ev.wheelY, rdp::PtrFlagsWheel);
            emit(ev.wheelX, rdp::PtrFlagsHWheel);
            break;
        }
    }
    return out;
}

std::vector<RfbKeyEvent> encodeRfbKey(const KeyEvent& ev, KeyboardMode mode, const RfbKeyOptions& opt) {
    std::vector<RfbKeyEvent> out;
    if (ev.usage == kNoUsage) {
        if (mode == KeyboardMode::Physical || !ev.pressed)
            return out;
        if (const auto ks = unicodeToKeysym(ev.unicode)) {
            out.push_back({ks, true});
            out.push_back({ks, false});
        }
        return out;
    }
    if (ev.deadKey) {
        if (mode != KeyboardMode::Physical)
            return out;  // composed result arrives as committed text
        if (const auto ks = combiningMarkToDeadKeysym(ev.unicode))
            out.push_back({ks, ev.pressed});
        return out;
    }
    if (ev.usage == key::RightAlt && opt.rightAltIsAltGr) {
        out.push_back({0xFE03, ev.pressed});
        return out;
    }
    const KeyInfo* k = keyInfo(ev.usage);
    std::uint32_t ks = 0;
    if (k && k->keysym != 0) {
        ks = k->keysym;
    } else if (ev.unicode >= 0x20 && ev.unicode != 0x7F) {
        ks = unicodeToKeysym(ev.unicode);
    } else if (isPrintableKey(k)) {
        ks = unicodeToKeysym(usLayoutChar(ev.usage, (ev.modifiers & ModShift) != 0));
    }
    if (ks)
        out.push_back({ks, ev.pressed});
    return out;
}

RfbPointerResult encodeRfbPointer(const PointerEvent& ev, std::uint8_t heldMask) {
    RfbPointerResult r;
    r.heldMask = heldMask;
    const std::uint16_t x = clampCoord(ev.x), y = clampCoord(ev.y);
    switch (ev.kind) {
        case PointerEvent::Kind::Move:
            r.events.push_back({r.heldMask, x, y});
            break;
        case PointerEvent::Kind::Button: {
            std::uint8_t bit = 0;
            switch (ev.button) {
                case PointerButton::Left:
                    bit = rfb::MaskLeft;
                    break;
                case PointerButton::Middle:
                    bit = rfb::MaskMiddle;
                    break;
                case PointerButton::Right:
                    bit = rfb::MaskRight;
                    break;
                case PointerButton::Back:
                    bit = rfb::MaskBack;
                    break;
                default:
                    return r;
            }
            r.heldMask = static_cast<std::uint8_t>(ev.pressed ? (r.heldMask | bit) : (r.heldMask & ~bit));
            r.events.push_back({r.heldMask, x, y});
            break;
        }
        case PointerEvent::Kind::Wheel: {
            auto pulse = [&](std::int32_t delta, std::uint8_t pos, std::uint8_t neg) {
                const std::uint8_t bit = delta > 0 ? pos : neg;
                for (int i = 0, n = wheelClicks(delta); i < n; ++i) {
                    r.events.push_back({static_cast<std::uint8_t>(r.heldMask | bit), x, y});
                    r.events.push_back({r.heldMask, x, y});
                }
            };
            pulse(ev.wheelY, rfb::MaskWheelUp, rfb::MaskWheelDown);
            pulse(ev.wheelX, rfb::MaskWheelRight, rfb::MaskWheelLeft);
            break;
        }
    }
    return r;
}

}  // namespace remotewm::input
