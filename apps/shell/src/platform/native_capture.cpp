#include "platform/native_capture.h"

namespace remotewm::shell::platform {

const char* toString(CapturePhase p) noexcept {
    switch (p) {
        case CapturePhase::Off:
            return "off";
        case CapturePhase::Requested:
            return "requested";
        case CapturePhase::Active:
            return "active";
    }
    return "?";
}

#if !REMOTEWM_SHELL_HAVE_WAYLAND
// Built without wayland-client / wayland-scanner: the Wayland component does not exist in this binary.
bool waylandCaptureCompiledIn() noexcept {
    return false;
}
std::unique_ptr<NativeCaptureBackend> createWaylandCaptureBackend() {
    return nullptr;
}
#endif

}  // namespace remotewm::shell::platform
