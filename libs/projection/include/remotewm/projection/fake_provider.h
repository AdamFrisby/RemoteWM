// Deterministic IVirtualDesktopProvider test double: all four modes + failure injection.
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "remotewm/projection/provider.h"

namespace remotewm::projection {

class FakeProvider : public IVirtualDesktopProvider {
public:
    explicit FakeProvider(EndpointId endpoint = EndpointId::generate());

    // Scripted endpoint state.
    VirtualDesktopDescriptor& addDesktop(std::string name, DesktopProjectionMode mode, std::string stableId = {},
                                         std::string marker = {});
    void removeDesktop(const std::string& name);
    void reorder(const std::vector<std::string>& namesInNewOrder);  // rewrites ordinals only
    // Simulates reboot/compositor restart: every enumeration handle (VirtualDesktopId) changes;
    // stable ids survive only for descriptors with stableAcrossReboot.
    void simulateRestart();
    void setActive(const std::string& name);
    std::optional<std::string> activeDesktopName() const;
    VirtualDesktopDescriptor* desktop(const std::string& name);
    std::vector<VirtualDesktopDescriptor>& desktops() noexcept { return desktops_; }
    ProjectionCapabilities& caps() noexcept { return caps_; }

    // Failure injection: the next call of that kind fails with the given error (once).
    std::optional<Error> failEnumerate, failStart, failStop, failActivate;

    // Observations.
    struct Calls {
        int enumerate = 0, start = 0, stop = 0, activate = 0, destroyed = 0;
    };
    Calls calls;
    std::vector<VirtualDesktopId> activations;
    std::vector<ProjectionId> liveProjections;
    std::vector<std::string> log;

    Result<std::vector<VirtualDesktopDescriptor>> enumerate() override;
    Result<ProjectionHandle> startProjection(const ProjectionRequest&) override;
    Status stopProjection(ProjectionId, const StopOptions& = {}) override;
    Status activateForActiveOnly(VirtualDesktopId) override;
    ProjectionCapabilities capabilities() const override { return caps_; }

private:
    EndpointId endpoint_;
    std::vector<VirtualDesktopDescriptor> desktops_;
    ProjectionCapabilities caps_;
    std::uint16_t nextPort_ = 5950;
};

}  // namespace remotewm::projection
