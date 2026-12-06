// Plain persistence records (design §8 field lists, §29.1 tables). Storage owns these
// so it does not depend on libs/domain; domain enums are stored as integers and policy
// bundles as versioned JSON text (`*Json` members, validated with json_valid()).
// NO record carries secret material: credentials hold only a sealed-secret locator (§29.2).
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/base/ids.h"

namespace remotewm::storage {

struct EndpointRecord {  // §8.2
    EndpointId id;
    std::string displayName;
    std::optional<std::string> presentationAlias;  // unique when set
    std::int32_t osFamily = 0;                     // domain OsFamily (0 = Unknown)
    std::optional<std::string> trustZone;
    std::optional<std::int32_t> directSlot;  // unique when set (§12.3)
    std::optional<std::string> notes;
    std::string tagsJson = "[]";
    std::optional<std::string> hostColor;  // "#RRGGBB" host colour (ADR 0009)
    std::int32_t seamlessMode = 0;         // seamless-window preference: 0 default, 1 preferred, 2 disabled
    std::string seamlessPrefsJson = "{}";
    std::optional<CompanionId> companionId;
    std::optional<std::string> lastIdentityFingerprint;
    std::int32_t lastStatus = 0;
    std::string projectionCapabilityJson = "{}";
    std::int64_t createdAt = 0;
    std::int64_t updatedAt = 0;
    bool operator==(const EndpointRecord&) const = default;
};

struct EndpointAddressRecord {
    Uuid id;
    EndpointId endpointId;
    std::string address;
    std::optional<std::int32_t> portHint;
    std::int32_t networkScope = 0;
    std::int32_t priority = 0;
    std::optional<std::int64_t> lastSuccessAt;
    bool operator==(const EndpointAddressRecord&) const = default;
};

struct WakeProfileRecord {  // §18
    Uuid id;
    EndpointId endpointId;
    std::string macAddress;  // "aa:bb:cc:dd:ee:ff"
    std::optional<RelayId> relayId;
    std::string settingsJson = "{}";
    bool operator==(const WakeProfileRecord&) const = default;
};

struct CredentialProfileRecord {  // §8.10: metadata + locator only
    CredentialId id;
    std::string label;
    std::optional<std::string> username;
    std::optional<std::string> domain;
    std::int32_t authType = 0;
    std::string sealedSecretLocator;  // opaque vault locator; never the secret
    std::string policyJson = "{}";    // re-authorisation policy
    std::string allowedEndpointsJson = "[]";
    std::optional<std::int64_t> lastValidatedAt;
    std::optional<std::int64_t> expiresAt;
    bool operator==(const CredentialProfileRecord&) const = default;
};

struct ConnectionProfileRecord {  // §8.3
    ConnectionProfileId id;
    EndpointId endpointId;
    std::string name;
    std::int32_t protocol = 0;
    std::int32_t sessionMode = 0;  // Session / ConsoleMirror / CurrentSessionShare / Unknown
    std::optional<std::int32_t> port;
    std::string settingsJson = "{}";
    std::optional<CredentialId> credentialRef;
    std::string peerIdentityPolicyJson = "{}";
    std::string lifecyclePolicyJson = "{}";
    std::string displayPolicyJson = "{}";
    bool operator==(const ConnectionProfileRecord&) const = default;
};

struct TopologyProfileRecord {  // §8.8
    TopologyProfileId id;
    std::string name;
    std::string fingerprintJson = "{}";
    std::string matchPolicyJson = "{}";
    std::int64_t createdAt = 0;
    std::int64_t updatedAt = 0;
    bool operator==(const TopologyProfileRecord&) const = default;
};

struct WorkspaceRecord {  // §8.7
    WorkspaceId id;
    std::string name;                        // unique
    std::optional<std::int32_t> directSlot;  // unique when set
    std::optional<TopologyProfileId> topologyId;
    std::string policyJson = "{}";
    bool privacyMode = false;
    bool protectedLayout = false;
    std::int64_t createdAt = 0;
    std::int64_t updatedAt = 0;
    bool operator==(const WorkspaceRecord&) const = default;
};

struct ZoneRecord {  // §8.9: normalised coordinates relative to displayRef
    ZoneId id;
    WorkspaceId workspaceId;
    std::optional<TopologyProfileId> topologyId;
    std::string name;
    std::string displayRef;
    double x = 0, y = 0, width = 1, height = 1;
    std::int32_t ordinal = 0;
    bool operator==(const ZoneRecord&) const = default;
};

struct TileRecord {  // §8.6: presentation state only
    TileId id;
    WorkspaceId workspaceId;
    std::optional<ZoneId> zoneId;
    std::optional<EndpointId> endpointId;
    std::optional<ConnectionProfileId> profileId;
    std::optional<ProjectionId> projectionId;
    double x = 0, y = 0, width = 1, height = 1;
    std::int32_t zOrder = 0;
    std::int32_t fitMode = 0;
    std::int32_t visibilityTier = 0;
    bool audioPinned = false;
    bool labelVisible = true;
    bool inputEligible = true;
    bool layoutLocked = false;
    std::string settingsJson = "{}";
    bool operator==(const TileRecord&) const = default;
};

struct RelayRecord {  // §8.11
    RelayId id;
    std::string name;  // unique
    std::string address;
    std::int32_t port = 0;
    std::optional<std::string> identityFingerprint;
    std::string settingsJson = "{}";
    std::optional<std::int64_t> lastSeenAt;
    bool operator==(const RelayRecord&) const = default;
};

struct CompanionRecord {  // §8.12
    CompanionId id;
    EndpointId endpointId;
    std::optional<std::string> identityFingerprint;
    std::optional<std::string> address;
    std::optional<std::int32_t> port;
    std::string capabilitiesJson = "{}";
    std::optional<std::int64_t> lastSeenAt;
    bool operator==(const CompanionRecord&) const = default;
};

struct VirtualDesktopDescriptorRecord {  // §8.13
    VirtualDesktopId id;
    EndpointId endpointId;
    std::optional<std::string> providerId;
    std::string name;
    std::int32_t providerType = 0;
    std::int32_t ordinal = 0;  // display only; never an identity
    std::optional<bool> active;
    std::int32_t capabilityMode = 0;
    bool changesPhysicalConsole = false;
    bool multipleProjections = false;
    std::int32_t permissionState = 0;
    std::int32_t identityStability = 0;
    std::int64_t lastObservedAt = 0;
    bool operator==(const VirtualDesktopDescriptorRecord&) const = default;
};

struct ProjectionRecord {  // §8.13 desktop_projections
    ProjectionId id;
    EndpointId endpointId;
    std::string displayName;
    std::optional<std::string> alias;  // unique when set
    std::int32_t providerType = 0;
    std::optional<std::string> providerSourceId;
    std::string sourceSelectorJson = "{}";
    std::int32_t requestedMode = 0;
    std::optional<std::int32_t> negotiatedMode;
    std::optional<ConnectionProfileId> transportProfileId;
    std::string displayPolicyJson = "{}";
    std::string lifecyclePolicyJson = "{}";
    std::string permissionPolicyJson = "{}";
    std::optional<std::int64_t> lastBoundAt;
    std::int32_t state = 0;
    bool operator==(const ProjectionRecord&) const = default;
};

enum class IdentityState : std::int32_t { Observed = 0, Pinned = 1, Rejected = 2, Superseded = 3 };

struct KnownIdentityRecord {  // peer_identities: pinned certificate / host-key fingerprints (§15.7)
    Uuid id;
    ConnectionProfileId profileId;
    std::int32_t identityType = 0;
    std::string fingerprint;  // e.g. "sha256:<hex>"
    std::int64_t firstSeenAt = 0;
    std::int64_t lastSeenAt = 0;
    IdentityState state = IdentityState::Observed;
    bool operator==(const KnownIdentityRecord&) const = default;
};

enum class AuditEventType : std::int32_t {  // §32.6 — metadata only, never content
    Unknown = 0,
    ControllerLock = 1,
    ControllerUnlock = 2,
    EndpointWake = 10,
    Connect = 20,
    Disconnect = 21,
    Reconnect = 22,
    AuthenticationFailure = 30,
    IdentityFirstSeen = 40,
    IdentityChanged = 41,
    IdentityAccepted = 42,
    ProtectedFocusEnter = 50,
    ClipboardCrossZone = 60,
    FileTransfer = 70,
    PowerCommand = 80,
    ProjectionPermissionGrant = 90,
    ProjectionPermissionRevoke = 91,
    ProjectionStart = 92,
    ProjectionStop = 93,
    ProjectionRebind = 94,
    ProjectionFailure = 95,
    ActiveOnlyDesktopActivation = 100,
    PolicyChange = 110,
    AppLaunch = 120,      // desktop mode: launch by catalogue id on an endpoint (endpoint, app id)
    RemoteConsole = 130,  // ADR 0014: the endpoint console changed (lock / logon screen / secure desktop / user)
};

struct AuditEventRecord {
    Uuid id;                     // generated on append when nil
    std::int64_t timestamp = 0;  // filled on append when 0
    AuditEventType type = AuditEventType::Unknown;
    std::optional<EndpointId> endpointId;  // not a foreign key: audit outlives the endpoint
    std::optional<SessionId> sessionId;
    std::string metadataJson = "{}";
    bool operator==(const AuditEventRecord&) const = default;
};

struct SettingRecord {
    std::string key;
    std::string valueJson = "null";
    std::int64_t updatedAt = 0;
    bool operator==(const SettingRecord&) const = default;
};

// Desktop mode (ADR 0010 §5): where THIS controller last presented a remote window. Local presentation
// state only; nothing here is ever sent to the endpoint except an explicitly applied size.
struct WindowPlacementRecord {
    Uuid id;  // generated on put when nil
    EndpointId endpointId;
    std::string appKey;        // desktop file / WM_CLASS derived key
    std::string titleKey;      // role or normalised title ("" = any)
    std::int32_t ordinal = 0;  // n-th window with the same (app, title) key
    std::string topology;      // display-topology fingerprint
    std::string displayId;
    std::int32_t x = 0, y = 0, width = 0, height = 0;
    std::int32_t desktop = 0;  // virtual desktop index
    std::string snap;          // snap slot ("" = none)
    bool minimised = false;
    bool maximised = false;
    std::int64_t lastUsedAt = 0;  // filled on put when 0
    bool operator==(const WindowPlacementRecord&) const = default;
};

struct DesktopStateRecord {  // one JSON document per display topology (virtual desktops, pinned apps, taskbar)
    std::string topology;
    std::string stateJson = "{}";
    std::int64_t updatedAt = 0;
    bool operator==(const DesktopStateRecord&) const = default;
};

struct WorkspaceBundle {  // saved/loaded atomically
    WorkspaceRecord workspace;
    std::vector<ZoneRecord> zones;
    std::vector<TileRecord> tiles;
    bool operator==(const WorkspaceBundle&) const = default;
};

}  // namespace remotewm::storage
