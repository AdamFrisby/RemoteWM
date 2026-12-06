// Pure protocol encoders (design §12.8, §26.7): KeyEvent/PointerEvent -> RDP / RFB wire-level values.
#pragma once
#include <cstdint>
#include <vector>

#include "remotewm/input/types.h"

namespace remotewm::input {

// ---- RDP (MS-RDPBCGR fast-path/slow-path input flag values) ----
namespace rdp {
constexpr std::uint16_t KbdFlagsExtended = 0x0100, KbdFlagsExtended1 = 0x0200, KbdFlagsDown = 0x4000,
                        KbdFlagsRelease = 0x8000;
constexpr std::uint16_t PtrFlagsHWheel = 0x0400, PtrFlagsWheel = 0x0200, PtrFlagsWheelNegative = 0x0100,
                        WheelRotationMask = 0x01FF, PtrFlagsMove = 0x0800, PtrFlagsDown = 0x8000,
                        PtrFlagsButton1 = 0x1000 /*left*/, PtrFlagsButton2 = 0x2000 /*right*/,
                        PtrFlagsButton3 = 0x4000 /*middle*/;
constexpr std::uint16_t PtrXFlagsDown = 0x8000, PtrXFlagsButton1 = 0x0001 /*back*/, PtrXFlagsButton2 = 0x0002;
}  // namespace rdp

struct RdpKeyEvent {
    bool unicode = false;     // true: TS_UNICODE_KEYBOARD_EVENT (code = UTF-16 unit); false: scancode event
    std::uint16_t flags = 0;  // rdp::KbdFlags*
    std::uint16_t code = 0;
    bool operator==(const RdpKeyEvent&) const = default;
};
// Physical: scancode events (first press: no DOWN flag; repeat: DOWN; release: RELEASE); committed text dropped.
// Text: printable keys without Ctrl/Alt/Super that carry a unicode scalar -> unicode events; dead keys dropped.
// Combined: keys with a usage -> scancode; committed text (usage==0) -> unicode.
// Empty result = nothing to send (unsupported key or intentionally suppressed).
std::vector<RdpKeyEvent> encodeRdpKey(const KeyEvent& ev, KeyboardMode mode);

struct RdpPointerEvent {
    enum class Kind : std::uint8_t { Mouse, ExtendedMouse, Relative };
    Kind kind = Kind::Mouse;
    std::uint16_t flags = 0;
    std::int32_t x = 0, y = 0;  // absolute position, or delta for Relative
    bool operator==(const RdpPointerEvent&) const = default;
};
// relative=true encodes Move as a relative-mouse event (requires server capability; caller checks).
std::vector<RdpPointerEvent> encodeRdpPointer(const PointerEvent& ev, bool relative = false);
// 9-bit two's complement wheel rotation incl. sign flag, clamped to [-255, 255].
std::uint16_t rdpWheelRotation(std::int32_t delta) noexcept;

// ---- RFB (RFC 6143) ----
struct RfbKeyEvent {
    std::uint32_t keysym = 0;
    bool down = false;
    bool operator==(const RfbKeyEvent&) const = default;
};
struct RfbKeyOptions {
    bool rightAltIsAltGr = false;  // send ISO_Level3_Shift (0xFE03) instead of Alt_R for layouts with AltGr
};
// RFB carries keysyms only. Non-printable keys use the key table; printable keys use the unicode scalar
// (US-layout fallback when absent or when it is a control char, e.g. Ctrl+C). Committed text (usage==0) is
// sent in Text/Combined mode as a keysym tap on press; dead keys are sent as XK_dead_* only in Physical mode.
// The caller must release with the same KeyEvent contents used for the press (InputRouter guarantees this).
std::vector<RfbKeyEvent> encodeRfbKey(const KeyEvent& ev, KeyboardMode mode, const RfbKeyOptions& opt = {});

namespace rfb {
constexpr std::uint8_t MaskLeft = 1, MaskMiddle = 2, MaskRight = 4, MaskWheelUp = 8, MaskWheelDown = 16,
                       MaskWheelLeft = 32, MaskWheelRight = 64, MaskBack = 128;
}
struct RfbPointerEvent {
    std::uint8_t buttonMask = 0;
    std::uint16_t x = 0, y = 0;
    bool operator==(const RfbPointerEvent&) const = default;
};
struct RfbPointerResult {
    std::vector<RfbPointerEvent> events;
    std::uint8_t heldMask = 0;  // button mask to pass to the next call
};
// Wheel notches become press+release pulses of buttons 4-7 (max 16 pulses per event). Forward button is
// not representable in the 8-bit mask and is ignored.
RfbPointerResult encodeRfbPointer(const PointerEvent& ev, std::uint8_t heldMask);

}  // namespace remotewm::input
