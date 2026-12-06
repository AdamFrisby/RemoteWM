// Portable (Linux-testable) pointer model of the macOS remotewm-host backend.
//
// CGEventCreateMouseEvent needs the right CGEventType for what the buttons are doing: a move while a button is
// held must be a *Dragged event (else text selection and window drags do nothing), and every down/up must carry
// kCGMouseEventClickState (1, 2, 3...) or double clicks are never recognised (Cocoa reads -[NSEvent clickCount]
// from it). The X11 agent and Windows get both for free from the OS; on macOS the injector has to compute them.
#pragma once
#include <cstdint>
#include <optional>

#include "remotewm/seamless/protocol.h"
#include "window_model.h"

namespace remotewm::host::mac {

// CGEventType values (CGEventTypes.h) and CGMouseButton numbers.
enum class MouseType : std::uint32_t {
    LeftDown = 1, LeftUp = 2, RightDown = 3, RightUp = 4, Moved = 5, LeftDragged = 6, RightDragged = 7,
    OtherDown = 25, OtherUp = 26, OtherDragged = 27,
};
inline constexpr std::uint32_t kCgLeft = 0, kCgRight = 1, kCgCenter = 2;

struct MouseEventSpec {
    MouseType type = MouseType::Moved;
    std::uint32_t cgButton = kCgLeft;  // CGMouseButton (0 left, 1 right, 2 centre, 3 back, 4 forward)
};

// Protocol button (1 left, 2 middle, 3 right, 8 back, 9 forward) -> CGMouseButton; nullopt for anything else.
std::optional<std::uint32_t> cgButton(std::uint8_t protocolButton);
// The event for a pointer action. `heldMask`: protocol button bits (1 << button) held BEFORE this action.
// Moves while buttons are held are drags of the lowest held CG button (left, then right, then the others).
std::optional<MouseEventSpec> mouseEvent(seamless::PointerInput::Action action, std::uint8_t button, std::uint32_t heldMask);

// Click counting like the window server does for a physical mouse: a down of the same button within the
// double-click interval and within `slop` points of the previous down continues the sequence.
class ClickTracker {
public:
    // Returns the click count for this button-down (1, 2, 3, ...).
    std::int64_t down(std::uint32_t cgButton, PointD at, std::uint64_t nowMs, std::uint64_t intervalMs, double slop = 4.0);
    // The click count the matching button-up carries (the count of the last down of that button, 1 if none).
    std::int64_t up(std::uint32_t cgButton) const;
    // A move further than `slop` from the last down ends the sequence for the NEXT down (a drag is not a double
    // click); the pending up still carries the count of its down (double-click-drag selects words).
    void moved(PointD at, double slop = 4.0);

private:
    std::uint32_t button_ = 0xffffffffu;
    PointD at_;
    std::uint64_t atMs_ = 0;
    std::int64_t count_ = 0;
    bool continuable_ = false;
};

// Wheel steps (protocol: positive = right / down) -> CGEventCreateScrollWheelEvent2 line deltas
// (wheel1 = vertical, positive = up; wheel2 = horizontal, positive = left). Clamped to +-64 lines.
struct ScrollLines {
    std::int32_t wheel1 = 0, wheel2 = 0;
};
ScrollLines scrollLines(std::int32_t wheelX, std::int32_t wheelY);

}  // namespace remotewm::host::mac
