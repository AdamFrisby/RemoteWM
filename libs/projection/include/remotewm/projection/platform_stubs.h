// Windows/macOS capability adapters: honest Unsupported with the §9.7 posture as reason.
// They never call private/undocumented OS interfaces (VDESK-012).
#pragma once
#include <memory>
#include <string>

#include "remotewm/projection/provider.h"

namespace remotewm::projection {

extern const char* const kWindowsUnsupportedReason;
extern const char* const kMacOsUnsupportedReason;

class UnsupportedPlatformProvider : public IVirtualDesktopProvider {
public:
    UnsupportedPlatformProvider(ProviderType type, std::string reason);
    Result<std::vector<VirtualDesktopDescriptor>> enumerate() override;  // Unsupported
    Result<ProjectionHandle> startProjection(const ProjectionRequest&) override;
    Status stopProjection(ProjectionId, const StopOptions& = {}) override;
    Status activateForActiveOnly(VirtualDesktopId) override;
    ProjectionCapabilities capabilities() const override;
    const std::string& reason() const noexcept { return reason_; }
    ProviderType type() const noexcept { return type_; }

private:
    ProviderType type_;
    std::string reason_;
};

std::unique_ptr<UnsupportedPlatformProvider> makeWindowsProvider();
std::unique_ptr<UnsupportedPlatformProvider> makeMacOsProvider();

}  // namespace remotewm::projection
