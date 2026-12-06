#include "remotewm/input/pointer.h"

namespace remotewm::input {

void HoverFocusPolicy::onPointer(std::optional<SessionId> over, std::optional<SessionId> focused, bool buttonsDown,
                                 bool captured, std::uint64_t nowNs) {
    buttonsDown_ = buttonsDown;
    if (!config_.enabled || captured || buttonsDown || !over || over == focused) {
        candidate_.reset();  // disabled, dragging, captured, moved back, or over chrome
        return;
    }
    if (candidate_ != over) {
        candidate_ = over;
        since_ = nowNs;
    }
}

std::optional<SessionId> HoverFocusPolicy::poll(std::uint64_t nowNs) {
    if (!candidate_ || buttonsDown_ || nowNs - since_ < config_.dwellNs)
        return std::nullopt;
    auto out = candidate_;
    candidate_.reset();
    return out;
}

Status PointerModeState::enterCapture(bool relative, bool targetSupportsRelative) {
    if (relative && !targetSupportsRelative)
        return fail(ErrorCode::Unsupported, "target protocol does not support relative pointer mode");
    captured_ = true;
    mode_ = relative ? PointerMode::Relative : PointerMode::Absolute;
    return {};
}

}  // namespace remotewm::input
