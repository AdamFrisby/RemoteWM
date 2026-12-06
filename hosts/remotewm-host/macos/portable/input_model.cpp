#include "input_model.h"

#include <algorithm>
#include <cmath>

namespace remotewm::host::mac {

using Action = seamless::PointerInput::Action;

std::optional<std::uint32_t> cgButton(std::uint8_t b) {
    switch (b) {
        case 1: return kCgLeft;
        case 2: return kCgCenter;
        case 3: return kCgRight;
        case 8: return 3u;
        case 9: return 4u;
        default: return std::nullopt;
    }
}

std::optional<MouseEventSpec> mouseEvent(Action action, std::uint8_t button, std::uint32_t held) {
    switch (action) {
        case Action::Move: {
            if (held & (1u << 1)) return MouseEventSpec{MouseType::LeftDragged, kCgLeft};
            if (held & (1u << 3)) return MouseEventSpec{MouseType::RightDragged, kCgRight};
            for (const std::uint8_t b : {std::uint8_t{2}, std::uint8_t{8}, std::uint8_t{9}})
                if (held & (1u << b)) return MouseEventSpec{MouseType::OtherDragged, *cgButton(b)};
            return MouseEventSpec{MouseType::Moved, kCgLeft};
        }
        case Action::ButtonDown:
        case Action::ButtonUp: {
            const auto cg = cgButton(button);
            if (!cg) return std::nullopt;
            const bool down = action == Action::ButtonDown;
            if (*cg == kCgLeft) return MouseEventSpec{down ? MouseType::LeftDown : MouseType::LeftUp, *cg};
            if (*cg == kCgRight) return MouseEventSpec{down ? MouseType::RightDown : MouseType::RightUp, *cg};
            return MouseEventSpec{down ? MouseType::OtherDown : MouseType::OtherUp, *cg};
        }
        case Action::Wheel: return std::nullopt;
    }
    return std::nullopt;
}

std::int64_t ClickTracker::down(std::uint32_t b, PointD at, std::uint64_t nowMs, std::uint64_t intervalMs, double slop) {
    const bool continues = count_ > 0 && continuable_ && b == button_ && nowMs >= atMs_ && nowMs - atMs_ <= intervalMs &&
                           std::fabs(at.x - at_.x) <= slop && std::fabs(at.y - at_.y) <= slop;
    count_ = continues ? count_ + 1 : 1;
    continuable_ = true;
    button_ = b;
    at_ = at;
    atMs_ = nowMs;
    return count_;
}

std::int64_t ClickTracker::up(std::uint32_t b) const { return b == button_ && count_ > 0 ? count_ : 1; }

void ClickTracker::moved(PointD at, double slop) {
    if (count_ > 0 && (std::fabs(at.x - at_.x) > slop || std::fabs(at.y - at_.y) > slop)) continuable_ = false;
}

ScrollLines scrollLines(std::int32_t wheelX, std::int32_t wheelY) {
    return ScrollLines{std::clamp(-wheelY, -64, 64), std::clamp(-wheelX, -64, 64)};
}

}  // namespace remotewm::host::mac
