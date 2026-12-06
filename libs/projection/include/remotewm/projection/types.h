// Virtual Desktop Projection value types (design §8.13, §9.7, §23.1).
#pragma once
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"

namespace remotewm::projection {

enum class DesktopProjectionMode : std::uint8_t { Unsupported, ActiveOnly, Independent, DedicatedVirtualOutput };
const char* toString(DesktopProjectionMode) noexcept;

enum class ProviderType : std::uint8_t {
    WindowsVirtualDesktop, LinuxWorkspace, MacOsSpace, CompanionVirtualOutput, Other
};
enum class PermissionState : std::uint8_t { Granted, Required, Denied, Unknown };
const char* toString(PermissionState) noexcept;

// How far the provider's identity for a source can be trusted (§8.13 identity rules).
enum class IdentityStability : std::uint8_t {
    None,             // ordinal only: can never be auto-rebound
    CompanionMarker,  // companion-managed marker; confirmation required after ambiguity
    AcrossReconnect,  // stable provider id while the graphical session lives
    AcrossReboot,     // stable provider id across reboot
};
const char* toString(IdentityStability) noexcept;

enum class ProjectionTransportKind : std::uint8_t { None, RdpNative, Rfb, CompanionTunnelledRfb };
const char* toString(ProjectionTransportKind) noexcept;

struct PixelSize {
    std::uint32_t width = 0, height = 0;
    bool operator==(const PixelSize&) const = default;
};
inline constexpr std::uint32_t kMaxProjectionDimension = 16384;
bool isValidCanonicalSize(PixelSize) noexcept;

// §23.1 VirtualDesktopDescriptor, extended with the §8.13 required fields.
struct VirtualDesktopDescriptor {
    VirtualDesktopId id;                 // RemoteWM handle for this enumeration; NOT an identity proof
    EndpointId endpoint;
    std::string providerStableId;        // opaque OS/provider id; empty when unavailable
    std::string companionMarker;         // companion-managed marker; empty when none
    std::string displayName;
    std::string provider;                // provider name, e.g. "xvnc-virtual-output"
    ProviderType providerType = ProviderType::Other;
    std::int32_t ordinalHint = -1;       // display only; never an identity
    DesktopProjectionMode mode = DesktopProjectionMode::Unsupported;
    std::optional<bool> active;          // nullopt when not observable
    bool changesPhysicalConsole = false;
    bool supportsMultipleProjections = false;
    PermissionState permission = PermissionState::Unknown;
    IdentityStability identityStability = IdentityStability::None;
    bool stableAcrossReboot = false;
    std::string graphicalSession;        // endpoint graphical-session key (ActiveOnly exclusivity scope)
    std::chrono::system_clock::time_point lastObserved{};
};

enum class ProjectionInputPolicy : std::uint8_t { Full, ViewOnly };

struct ProjectionRequest {
    ProjectionId projection;
    VirtualDesktopId source;
    PixelSize canonicalSize;
    DesktopProjectionMode requestedMode = DesktopProjectionMode::Unsupported;
    ProjectionInputPolicy inputPolicy = ProjectionInputPolicy::Full;
};

// Where the controller's normal RDP/VNC worker attaches. An Rfb transport is ALWAYS
// loopback-only on the endpoint and must be reached through an authenticated tunnel
// (VDESK-010). oneTimePassword is a secret: never log it.
struct ProjectionTransport {
    ProjectionTransportKind kind = ProjectionTransportKind::None;
    std::string host;                // "127.0.0.1" for RFB providers
    std::uint16_t port = 0;
    bool loopbackOnly = false;
    bool requiresAuthenticatedTunnel = true;
    std::string oneTimePassword;     // secret
    std::string passwordFile;        // 0600 obfuscated VNC password file, when applicable
};

struct ProjectionHandle {
    ProjectionId projection;
    VirtualDesktopId source;
    DesktopProjectionMode negotiatedMode = DesktopProjectionMode::Unsupported;
    PixelSize actualSize;
    ProjectionTransport transport;
    std::string display;             // e.g. X display ":51" for virtual outputs
};

// §9.7 "Capabilities MUST separately report".
struct ProjectionCapabilities {
    DesktopProjectionMode bestMode = DesktopProjectionMode::Unsupported;
    std::string unsupportedReason;   // honest explanation when bestMode == Unsupported
    bool canEnumerate = false, canCreate = false, canDelete = false, canRename = false;
    IdentityStability identityQuality = IdentityStability::None;
    std::uint32_t simultaneousProjectionLimit = 0;
    bool inputIsolation = false;
    bool changesPhysicalConsole = false;
    std::vector<PixelSize> supportedSizes;     // empty == arbitrary within limits
    std::vector<float> supportedScales;
    PermissionState capturePermission = PermissionState::Unknown;
    PermissionState controlPermission = PermissionState::Unknown;
    bool survivesEndpointLock = false, survivesReorder = false, survivesReconnect = false;
    bool survivesLogout = false, survivesReboot = false;
    ProjectionTransportKind transport = ProjectionTransportKind::None;
};

// Capability merge with provenance (§9.7 last paragraph).
enum class CapabilitySource : std::uint8_t { ConnectionProfile, NativeAdapter, Companion };
const char* toString(CapabilitySource) noexcept;

struct SourcedCapabilities {
    CapabilitySource source = CapabilitySource::ConnectionProfile;
    std::string sourceName;          // e.g. "rdp-profile", "companion 1.4"
    ProjectionCapabilities capabilities;
};

struct MergedCapabilities {
    ProjectionCapabilities effective;                 // capabilities of the winning source
    std::optional<CapabilitySource> provenance;       // nullopt when nothing supports projection
    std::string provenanceName;
    std::vector<SourcedCapabilities> contributions;   // everything that was offered, for display
    bool supported() const noexcept { return effective.bestMode != DesktopProjectionMode::Unsupported; }
};
// Picks the strongest mode (DedicatedVirtualOutput/Independent > ActiveOnly > Unsupported);
// ties prefer Companion > NativeAdapter > ConnectionProfile. Fields are never mixed across
// sources: a capability is only claimed by the source that proved it.
MergedCapabilities mergeCapabilities(std::vector<SourcedCapabilities> sources);

}  // namespace remotewm::projection
