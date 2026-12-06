// Domain value types (design §8). Qt-free, no secrets: credential profiles carry
// only a secret-store locator, never plaintext material (§8.10).
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"

namespace remotewm::domain {

// ---- enums -----------------------------------------------------------------
enum class OsFamily { Unknown, Windows, Linux, MacOs };
enum class Protocol { Unknown, Rdp, Vnc };
// §8.3 / §23.1. Unknown is allowed only during setup.
enum class SessionMode { Session, ConsoleMirror, CurrentSessionShare, Unknown };
// §14.3 / §23.1 (+ Disconnected row of the §14.3 table).
enum class VisibilityTier { Focused, Visible, Thumbnail, HiddenPersistent, Shielded, Disconnected };
// §11.7 remote display stability policies.
enum class DisplayPolicy { StableCanvas, AdaptiveFocus, WorkspaceBound, ExplicitMultiMonitor };
// §11.8.
enum class FitMode { Contain, Cover, OneToOne, Stretch, SmartPan };
// §14.2.
enum class PersistencePolicy {
    Manual,
    WhileVisible,
    WhileWorkspaceActive,
    MaintainWhileControllerLoggedIn,  // recommended default
    AlwaysConnectedWhileAppRuns,
    SensitiveDisconnectOnLock,
    NeverAutoConnect,
};
// §14.6.
enum class ControllerLockPolicy { ShieldedPersistence, DisconnectSensitive, DisconnectAll };
// §15.7: no "accept anything" value exists on purpose.
enum class FingerprintPolicy { Pin, TrustOnFirstUse, CaValidated, PromptAlways };
enum class AddressScope { Unknown, Lan, Overlay, Public };
enum class AuthType { None, Password, Nla, VncPassword, Certificate };
enum class ReauthPolicy { Never, Biometric, Passphrase };
enum class PolicyRule { Allow, Prompt, Deny };
enum class AudioPlaybackPolicy { Off, FollowFocus, Pinned, Always };
enum class Orientation { Landscape, Portrait };
// §9.7.
enum class DesktopProjectionMode { Unsupported, ActiveOnly, Independent, DedicatedVirtualOutput };
// §8.13.
enum class DesktopProviderType {
    Other,
    WindowsVirtualDesktop,
    LinuxWorkspace,
    MacosSpace,
    CompanionVirtualOutput,
    EndpointCompanion,
};
enum class PermissionState { Unknown, NotRequired, Required, Granted, Denied, Revoked };
enum class IdentityStability { None, ProviderSession, AcrossReconnect, AcrossReboot };
enum class ProjectionState {
    Unavailable,
    PermissionRequired,
    Ready,
    ReadyButInactive,
    Starting,
    Live,
    Suspended,
    Stale,
    Error,
    Unbound,
    Stopped,
};
enum class ProjectionRoute { RdpNative, Rfb, AuthenticatedCompanionTunnel };
enum class AmbiguousSourcePolicy { Unbound, Prompt };
// §10.4 status labels.
enum class EndpointStatus {
    Offline,
    Sleeping,
    Waking,
    Probing,
    Authenticating,
    Connecting,
    Live,
    Background,
    OutputPaused,
    Reconnecting,
    AuthRequired,
    IdentityChanged,
    Error,
};

// snake_case names used by export/import (Appendix A). fromString is lenient:
// case-insensitive, ignores '_', '-' and spaces ("StableCanvas" == "stable_canvas").
#define REMOTEWM_DOMAIN_ENUM(E)            \
    std::string_view toString(E) noexcept; \
    bool fromString(std::string_view, E&) noexcept;
REMOTEWM_DOMAIN_ENUM(OsFamily)
REMOTEWM_DOMAIN_ENUM(Protocol)
REMOTEWM_DOMAIN_ENUM(SessionMode)
REMOTEWM_DOMAIN_ENUM(VisibilityTier)
REMOTEWM_DOMAIN_ENUM(DisplayPolicy)
REMOTEWM_DOMAIN_ENUM(FitMode)
REMOTEWM_DOMAIN_ENUM(PersistencePolicy)
REMOTEWM_DOMAIN_ENUM(ControllerLockPolicy)
REMOTEWM_DOMAIN_ENUM(FingerprintPolicy)
REMOTEWM_DOMAIN_ENUM(AddressScope)
REMOTEWM_DOMAIN_ENUM(AuthType)
REMOTEWM_DOMAIN_ENUM(ReauthPolicy)
REMOTEWM_DOMAIN_ENUM(PolicyRule)
REMOTEWM_DOMAIN_ENUM(AudioPlaybackPolicy)
REMOTEWM_DOMAIN_ENUM(Orientation)
REMOTEWM_DOMAIN_ENUM(DesktopProjectionMode)
REMOTEWM_DOMAIN_ENUM(DesktopProviderType)
REMOTEWM_DOMAIN_ENUM(PermissionState)
REMOTEWM_DOMAIN_ENUM(IdentityStability)
REMOTEWM_DOMAIN_ENUM(ProjectionState)
REMOTEWM_DOMAIN_ENUM(ProjectionRoute)
REMOTEWM_DOMAIN_ENUM(AmbiguousSourcePolicy)
REMOTEWM_DOMAIN_ENUM(EndpointStatus)
#undef REMOTEWM_DOMAIN_ENUM

// PascalCase spelling used by the capability object (§9.5: "mode": "Session").
std::string_view toPascalString(SessionMode) noexcept;
std::string_view toPascalString(DesktopProjectionMode) noexcept;
// User-facing §10.4 label ("Output paused", "Identity changed", ...).
std::string_view statusLabel(EndpointStatus) noexcept;

// ---- small value types -----------------------------------------------------
struct PixelSize {
    std::int32_t width = 0;
    std::int32_t height = 0;
    bool operator==(const PixelSize&) const = default;
};

// Normalised rectangle relative to the parent display / display group (§8.9).
struct NormRect {
    double x = 0.0, y = 0.0, w = 1.0, h = 1.0;
    bool operator==(const NormRect&) const = default;
};

// Endpoint host colour: used for window / tile borders so the owning machine of
// any surface is identifiable at a glance. Auto-assigned deterministically from
// the endpoint ID; user-overridable.
struct Rgb {
    std::uint8_t r = 0, g = 0, b = 0;
    bool operator==(const Rgb&) const = default;
    std::string toHex() const;                             // "#rrggbb"
    static std::optional<Rgb> parseHex(std::string_view);  // "#rrggbb" or "rrggbb"
};
inline constexpr std::size_t kHostColorPaletteSize = 12;
Rgb hostColorPaletteEntry(std::size_t index) noexcept;  // index taken modulo palette size
Rgb autoHostColor(const EndpointId&) noexcept;          // stable for a given ID

struct TrustZone {
    std::string name;  // "work", "personal", "production"
    std::string displayName;
    bool protectedZone = false;  // focus entry is audited (§32.6)
    PolicyRule clipboardInbound = PolicyRule::Prompt;
    PolicyRule clipboardOutbound = PolicyRule::Prompt;
    bool operator==(const TrustZone&) const = default;
};

struct NetworkAddress {
    std::string value;
    AddressScope scope = AddressScope::Unknown;
    int priority = 0;
    bool operator==(const NetworkAddress&) const = default;
};

struct WakeIdentity {
    std::string mac;    // "00:11:22:33:44:55"
    std::string relay;  // relay reference (name or id); empty = direct wake
    int timeoutSeconds = 120;
    bool operator==(const WakeIdentity&) const = default;
};

struct ReconnectSettings {
    bool enabled = true;
    int maxAttempts = 0;  // 0 = unbounded attempts (delay stays bounded)
    int stableResetSeconds = 30;
    bool newSessionAfterRemoteLogout = false;
    bool operator==(const ReconnectSettings&) const = default;
};

struct DisplaySettings {
    DisplayPolicy policy = DisplayPolicy::StableCanvas;
    std::int32_t width = 0;  // 0 = negotiate
    std::int32_t height = 0;
    FitMode fit = FitMode::Contain;
    bool operator==(const DisplaySettings&) const = default;
};

struct SecuritySettings {
    bool nlaRequired = false;
    FingerprintPolicy certificate = FingerprintPolicy::TrustOnFirstUse;
    bool operator==(const SecuritySettings&) const = default;
};

struct ClipboardSettings {
    PolicyRule text = PolicyRule::Allow;
    PolicyRule crossZone = PolicyRule::Prompt;
    bool operator==(const ClipboardSettings&) const = default;
};

struct AudioSettings {
    AudioPlaybackPolicy playback = AudioPlaybackPolicy::Off;
    bool operator==(const AudioSettings&) const = default;
};

// §8.3.
struct ConnectionProfile {
    ConnectionProfileId id;
    std::string name;
    Protocol protocol = Protocol::Unknown;
    std::string protocolVersion;
    SessionMode mode = SessionMode::Unknown;
    std::uint16_t port = 0;  // 0 = protocol default
    std::string gateway;     // gateway / tunnel profile reference
    std::string credentialRef;
    PersistencePolicy lifecycle = PersistencePolicy::MaintainWhileControllerLoggedIn;
    bool sensitive = false;  // production / sensitive: see ControllerLockPolicy::DisconnectSensitive
    DisplaySettings display;
    SecuritySettings security;
    ClipboardSettings clipboard;
    AudioSettings audio;
    ReconnectSettings reconnect;
    std::string keyboardMapping;
    std::map<std::string, std::string> protocolSettings;  // non-secret only
    bool operator==(const ConnectionProfile&) const = default;
};
std::uint16_t defaultPort(Protocol) noexcept;  // rdp 3389, vnc 5900, else 0
std::uint16_t effectivePort(const ConnectionProfile&) noexcept;

// §8.10: metadata only.
struct CredentialProfile {
    CredentialId id;
    std::string name;
    std::string username;
    std::string domain;
    AuthType authType = AuthType::Password;
    std::string secretLocator;  // opaque reference into the vault; never the secret
    ReauthPolicy reauth = ReauthPolicy::Never;
    std::vector<EndpointId> allowedEndpoints;  // empty = none (fail closed)
    std::optional<std::int64_t> lastValidatedUnixMs;
    std::optional<std::int64_t> expiresUnixMs;
    bool operator==(const CredentialProfile&) const = default;
};
bool credentialAllowedFor(const CredentialProfile&, const EndpointId&) noexcept;

// §8.13 / §23.1.
struct VirtualDesktopDescriptor {
    VirtualDesktopId id;
    EndpointId endpointId;
    std::string providerId;  // opaque; may be empty when the platform has none
    std::string displayName;
    DesktopProviderType provider = DesktopProviderType::Other;
    std::int32_t ordinalHint = -1;  // display only; never an identity
    bool active = false;
    DesktopProjectionMode mode = DesktopProjectionMode::Unsupported;
    bool changesPhysicalConsole = false;
    bool multipleSimultaneous = false;
    PermissionState permission = PermissionState::Unknown;
    IdentityStability stability = IdentityStability::None;
    std::int64_t lastObservedUnixMs = 0;
    bool operator==(const VirtualDesktopDescriptor&) const = default;
};

struct ProjectionSource {
    std::string providerId;
    std::string fallbackName;
    bool allowOrdinalRebind = false;
    bool operator==(const ProjectionSource&) const = default;
};

struct DesktopProjection {
    ProjectionId id;
    std::string key;   // export slug, e.g. "windows-build-desktop"
    std::string name;  // user-visible alias
    EndpointId endpointId;
    DesktopProviderType provider = DesktopProviderType::EndpointCompanion;
    ProjectionSource source;
    DesktopProjectionMode requestedMode = DesktopProjectionMode::Unsupported;
    DesktopProjectionMode negotiatedMode = DesktopProjectionMode::Unsupported;
    DisplaySettings display;
    Protocol transportProtocol = Protocol::Vnc;
    ProjectionRoute route = ProjectionRoute::AuthenticatedCompanionTunnel;
    bool maintainWhileControllerLoggedIn = true;
    AmbiguousSourcePolicy onAmbiguousSource = AmbiguousSourcePolicy::Unbound;
    bool explicitPermission = true;
    bool shieldOnEndpointLock = true;
    ProjectionState state = ProjectionState::Unavailable;
    bool operator==(const DesktopProjection&) const = default;
};
// §8.13 lifecycle diagram (+ §14.8 ReadyButInactive).
bool projectionTransitionAllowed(ProjectionState from, ProjectionState to) noexcept;

// §8.2.
struct Endpoint {
    EndpointId id;
    std::string name;
    std::string presentationAlias;
    OsFamily osFamily = OsFamily::Unknown;
    std::string trustZone;
    std::optional<int> directSlot;  // 1..9
    std::vector<NetworkAddress> addresses;
    std::optional<WakeIdentity> wake;
    std::vector<ConnectionProfile> profiles;
    std::vector<DesktopProjection> projections;
    std::optional<CompanionId> companion;
    std::vector<std::string> tags;
    std::string notes;
    std::string lastKnownFingerprint;
    EndpointStatus lastKnownStatus = EndpointStatus::Offline;
    std::optional<Rgb> colorOverride;
    bool operator==(const Endpoint&) const = default;
};
Rgb hostColor(const Endpoint&) noexcept;  // override, else autoHostColor(id)
// Addresses ordered by descending priority (stable).
std::vector<NetworkAddress> orderedAddresses(const Endpoint&);

// §8.9.
struct Zone {
    ZoneId id;
    std::string name;     // "Centre/Main"
    std::string display;  // display alias or display-group alias
    NormRect rect;
    bool operator==(const Zone&) const = default;
};

struct DisplayRef {
    std::string alias;
    std::string identity;  // "vendor-product-serial"
    Orientation orientation = Orientation::Landscape;
    bool primary = false;
    bool operator==(const DisplayRef&) const = default;
};

// §8.8 reference type (matching/fingerprinting lives in libs/layout).
struct TopologyProfile {
    TopologyProfileId id;
    std::string name;
    double confidenceRequired = 0.80;
    std::vector<DisplayRef> displays;
    std::vector<Zone> zones;
    bool operator==(const TopologyProfile&) const = default;
};

// §8.6: presentation state only.
struct Tile {
    TileId id;
    std::string endpoint;  // endpoint reference (id or export slug)
    std::optional<ProjectionId> projection;
    std::string zone;                  // zone name
    std::optional<NormRect> geometry;  // overrides the zone rect when set
    int zOrder = 0;
    FitMode fit = FitMode::Contain;
    std::string visibilityPriority;  // "", "low", "high"
    bool pinnedAudio = false;
    bool labelVisible = true;
    bool layoutLocked = false;
    bool operator==(const Tile&) const = default;
};

// §8.7.
struct Workspace {
    WorkspaceId id;
    std::string name;
    std::optional<int> directSlot;  // 1..9
    std::string topology;           // intended topology profile name ("" = flexible)
    std::string focusOnActivate;
    bool privacyMode = false;
    bool layoutLocked = false;
    std::vector<Tile> tiles;
    bool operator==(const Workspace&) const = default;
};

// §8.11.
struct Relay {
    RelayId id;
    std::string name;
    std::string address;
    std::uint16_t port = 0;
    std::string identityFingerprint;
    bool operator==(const Relay&) const = default;
};

// §8.12.
struct Companion {
    CompanionId id;
    EndpointId endpointId;
    std::string identityFingerprint;
    std::string version;
    std::vector<std::string> grantedScopes;  // §31.3 permission scopes
    bool operator==(const Companion&) const = default;
};

// §8.1.
struct Controller {
    ControllerId id;
    std::string name;  // UI calls it "This computer"
    OsFamily osFamily = OsFamily::Unknown;
    ControllerLockPolicy lockPolicy = ControllerLockPolicy::ShieldedPersistence;
    std::vector<TopologyProfileId> topologyProfiles;
    bool syncEnrolled = false;
    bool operator==(const Controller&) const = default;
};

}  // namespace remotewm::domain
