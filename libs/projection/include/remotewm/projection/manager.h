// ProjectionManager: orchestrates publish/start/stop/rebind/revalidate of Desktop
// Projections against one endpoint's IVirtualDesktopProvider (§5.15, §14.8, §37.11).
// Not thread-safe; provider calls are synchronous.
#pragma once
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "remotewm/projection/identity.h"
#include "remotewm/projection/provider.h"
#include "remotewm/projection/state_machine.h"

namespace remotewm::projection {

// §8.13 Desktop Projection (durable binding descriptor → RemoteWM surface).
struct DesktopProjection {
    ProjectionId id;
    std::string alias;                                   // "<endpoint> / Build"
    EndpointId endpoint;
    std::string provider;
    SourceSelector selector;
    RebindPolicy rebindPolicy = RebindPolicy::StableIdOrMarker;
    DesktopProjectionMode requestedMode = DesktopProjectionMode::Unsupported;
    DesktopProjectionMode negotiatedMode = DesktopProjectionMode::Unsupported;
    PixelSize canonicalSize;
    float scale = 1.0f;
    ProjectionInputPolicy inputPolicy = ProjectionInputPolicy::Full;
    std::string graphicalSession;
    bool changesPhysicalConsole = false;                 // drives the persistent indicator
    std::optional<VirtualDesktopId> boundSource;         // current enumeration handle, if proven
    std::optional<ProjectionHandle> handle;              // present while Starting/Live
    ProjectionState state = ProjectionState::Unavailable;
    std::string stateReason;
    bool shielded = false;                               // controller or endpoint lock (VDESK-011)
    bool inputEnabled = false;
    std::optional<SurfaceId> surface;
    std::optional<WorkspaceId> workspace;
    std::optional<TileId> tile;
};

struct PublishRequest {
    std::string alias;
    VirtualDesktopId source;            // chosen by the user from the last enumerate()
    DesktopProjectionMode requestedMode = DesktopProjectionMode::Unsupported;  // Unsupported == use descriptor's
    PixelSize canonicalSize{1920, 1080};
    float scale = 1.0f;
    ProjectionInputPolicy inputPolicy = ProjectionInputPolicy::Full;
    RebindPolicy rebindPolicy = RebindPolicy::StableIdOrMarker;
};

struct StartOptions {
    bool confirmConsoleImpact = false;   // REQUIRED for ActiveOnly (VDESK-006)
    bool switchExistingActiveOnly = false;  // demote the live active-only projection instead of rejecting
};

class ProjectionManager {
public:
    using StateObserver = std::function<void(const DesktopProjection&, ProjectionState previous)>;

    ProjectionManager(EndpointId endpoint, IVirtualDesktopProvider& provider);

    void setObserver(StateObserver o) { observer_ = std::move(o); }

    // Enumerate through the provider and cache the result (§5.15 step 2).
    Result<std::vector<VirtualDesktopDescriptor>> refreshDescriptors();
    const std::vector<VirtualDesktopDescriptor>& descriptors() const noexcept { return descriptors_; }

    // Create a projection (§5.15 step 5). Does not touch the endpoint.
    Result<ProjectionId> publish(const PublishRequest&);
    // Re-create a persisted projection after controller restart; starts Unavailable.
    Result<ProjectionId> restore(DesktopProjection persisted);

    Status start(ProjectionId, const StartOptions& = {});
    // Default: closes only the transport. Never deletes desktops or closes applications
    // unless options.destroyVirtualOutput is set explicitly.
    Status stop(ProjectionId, const StopOptions& = {});
    // Forget the projection (stops transport first). Endpoint desktop is untouched.
    Status remove(ProjectionId);

    // Re-enumerate and re-prove the source (VDESK-013). Bound → Ready/ReadyButInactive
    // (never auto-activates, never auto-starts); otherwise Unbound/PermissionRequired/Unavailable.
    Result<RebindResult> rebind(ProjectionId);
    // Explicit user choice after NeedsConfirmation/Unbound: adopts a new selector.
    Status confirmRebind(ProjectionId, VirtualDesktopId chosen);

    // Events.
    void onTransportLost(ProjectionId);                  // Live → Stale
    Status onReconnected(ProjectionId);                  // revalidate; see rebind()
    void onProviderLost();                               // companion gone: everything Unavailable
    void onPermissionRevoked();                          // → PermissionRequired
    void onFirstFrame(ProjectionId);                     // Starting → Live
    void setControllerLocked(bool);                      // shield + disable input
    void setEndpointLocked(bool);                        // shield + disable input, Live → Suspended

    const DesktopProjection* find(ProjectionId) const;
    std::vector<DesktopProjection> projections() const;
    // The live/starting active-only projection of a graphical session, if any.
    std::optional<ProjectionId> liveActiveOnly(const std::string& graphicalSession) const;

private:
    DesktopProjection* get(ProjectionId);
    void setState(DesktopProjection&, ProjectionState, std::string reason);
    void applyShield(DesktopProjection&);
    const VirtualDesktopDescriptor* descriptor(VirtualDesktopId) const;
    void releaseTransport(DesktopProjection&, const StopOptions&);
    void adoptBinding(DesktopProjection&, const VirtualDesktopDescriptor&);

    EndpointId endpoint_;
    IVirtualDesktopProvider& provider_;
    std::vector<VirtualDesktopDescriptor> descriptors_;
    std::vector<DesktopProjection> projections_;
    StateObserver observer_;
    bool controllerLocked_ = false, endpointLocked_ = false;
};

}  // namespace remotewm::projection
