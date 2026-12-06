// Provider interface from design §23.1. Deviation from the sketch: fallible calls return
// remotewm::Result/Status (module convention: no exceptions across boundaries) and stopProjection
// takes explicit options so that anything beyond closing the transport must be asked for.
#pragma once
#include <vector>

#include "remotewm/projection/types.h"

namespace remotewm::projection {

struct StopOptions {
    // Default (false): close only the projection transport; endpoint desktop, virtual output
    // and applications keep running (§5.15 step 10, VDESK-008).
    bool destroyVirtualOutput = false;
};

class IVirtualDesktopProvider {
public:
    virtual ~IVirtualDesktopProvider() = default;
    virtual Result<std::vector<VirtualDesktopDescriptor>> enumerate() = 0;
    virtual Result<ProjectionHandle> startProjection(const ProjectionRequest&) = 0;
    virtual Status stopProjection(ProjectionId, const StopOptions& = {}) = 0;
    virtual Status activateForActiveOnly(VirtualDesktopId) = 0;
    virtual ProjectionCapabilities capabilities() const = 0;
};

}  // namespace remotewm::projection
