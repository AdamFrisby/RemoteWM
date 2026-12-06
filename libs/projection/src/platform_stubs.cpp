#include "remotewm/projection/platform_stubs.h"

namespace remotewm::projection {

const char* const kWindowsUnsupportedReason =
    "Windows: the supported public virtual-desktop interface covers window membership/movement only; it does "
    "not provide full enumeration, arbitrary switching, or independent capture of inactive desktops. "
    "Undocumented Explorer interfaces are not used.";
const char* const kMacOsUnsupportedReason =
    "macOS: ScreenCaptureKit exposes displays, applications, and windows as capture sources; a Space is not a "
    "public independently capturable screen object. Private Space/virtual-display APIs are not used.";

UnsupportedPlatformProvider::UnsupportedPlatformProvider(ProviderType type, std::string reason)
    : type_(type), reason_(std::move(reason)) {}

Result<std::vector<VirtualDesktopDescriptor>> UnsupportedPlatformProvider::enumerate() {
    return fail(ErrorCode::Unsupported, reason_);
}
Result<ProjectionHandle> UnsupportedPlatformProvider::startProjection(const ProjectionRequest&) {
    return fail(ErrorCode::Unsupported, reason_);
}
Status UnsupportedPlatformProvider::stopProjection(ProjectionId, const StopOptions&) {
    return fail(ErrorCode::Unsupported, reason_);
}
Status UnsupportedPlatformProvider::activateForActiveOnly(VirtualDesktopId) {
    return fail(ErrorCode::Unsupported, reason_);
}
ProjectionCapabilities UnsupportedPlatformProvider::capabilities() const {
    ProjectionCapabilities c;
    c.bestMode = DesktopProjectionMode::Unsupported;
    c.unsupportedReason = reason_;
    return c;
}

std::unique_ptr<UnsupportedPlatformProvider> makeWindowsProvider() {
    return std::make_unique<UnsupportedPlatformProvider>(ProviderType::WindowsVirtualDesktop,
                                                         kWindowsUnsupportedReason);
}
std::unique_ptr<UnsupportedPlatformProvider> makeMacOsProvider() {
    return std::make_unique<UnsupportedPlatformProvider>(ProviderType::MacOsSpace, kMacOsUnsupportedReason);
}

}  // namespace remotewm::projection
