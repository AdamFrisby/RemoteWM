// Session capability object (design §9.5, §23.1) with JSON matching the §9.5
// example, per-source merge with provenance (§9.7) and honest "not supported"
// answers (PROD-007: disabled and explained, never simulated).
#pragma once
#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/domain/model.h"

namespace remotewm::domain {

struct VideoCapabilities {
    bool dynamicResolution = false;
    bool multiMonitor = false;
    bool remoteCursor = false;
    bool relativePointer = false;
    std::int32_t maxWidth = 0;
    std::int32_t maxHeight = 0;
    bool operator==(const VideoCapabilities&) const = default;
};
struct InputCapabilities {
    bool unicodeText = false;
    bool physicalScancodes = false;
    std::string secureAttentionSequence = "unsupported";  // "brokered" | "direct" | "unsupported"
    bool operator==(const InputCapabilities&) const = default;
};
struct ClipboardCapabilities {
    bool text = false, html = false, images = false, files = false;
    bool operator==(const ClipboardCapabilities&) const = default;
};
struct AudioCapabilities {
    bool playback = false, capture = false;
    bool operator==(const AudioCapabilities&) const = default;
};
struct PersistenceCapabilities {                 // JSON key "session"
    std::string serverSidePersistence = "none";  // "none" | "policy-dependent" | "yes"
    bool suppressOutput = false;
    bool operator==(const PersistenceCapabilities&) const = default;
};
struct VirtualDesktopCapabilities {  // JSON key "virtual_desktops"
    bool enumerate = false;
    std::vector<DesktopProjectionMode> projectionModes;
    bool multipleSimultaneous = false;
    std::string stableIdentity = "none";
    bool requiresCompanion = false;
    bool changesPhysicalConsole = false;
    bool operator==(const VirtualDesktopCapabilities&) const = default;
};
struct SecurityCapabilities {  // JSON key "identity"
    bool encryptedTransport = false;
    bool peerVerified = false;
    bool operator==(const SecurityCapabilities&) const = default;
};

// Defaults are fail-closed: everything absent until a source reports it.
struct RemoteSessionCapabilities {
    std::string sessionId;
    Protocol protocol = Protocol::Unknown;
    SessionMode mode = SessionMode::Unknown;
    VideoCapabilities video;
    InputCapabilities input;
    ClipboardCapabilities clipboard;
    AudioCapabilities audio;
    VirtualDesktopCapabilities virtualDesktops;
    SecurityCapabilities security;
    PersistenceCapabilities persistence;
    bool operator==(const RemoteSessionCapabilities&) const = default;
};

nlohmann::json toJson(const RemoteSessionCapabilities&);
// Missing keys keep fail-closed defaults; wrong types are InvalidArgument.
Result<RemoteSessionCapabilities> capabilitiesFromJson(const nlohmann::json&);
Result<RemoteSessionCapabilities> capabilitiesFromJsonText(std::string_view text);

enum class Feature {
    DynamicResolution,
    MultiMonitor,
    RemoteCursor,
    RelativePointer,
    UnicodeText,
    PhysicalScancodes,
    SecureAttentionSequence,
    ClipboardText,
    ClipboardHtml,
    ClipboardImages,
    ClipboardFiles,
    AudioPlayback,
    AudioCapture,
    OutputSuppression,
    ServerSidePersistence,
    VirtualDesktopEnumerate,
    ProjectionActiveOnly,
    ProjectionIndependent,
    ProjectionDedicatedVirtualOutput,
    MultipleSimultaneousProjections,
    EncryptedTransport,
    PeerVerified,
};
std::string_view featureName(Feature) noexcept;  // human label, e.g. "Rich clipboard (files)"
std::string_view featureKey(Feature) noexcept;   // dotted JSON path, e.g. "clipboard.files"

bool has(const RemoteSessionCapabilities&, Feature) noexcept;
// Ok when supported; otherwise ErrorCode::Unsupported with a user-presentable
// reason such as "Audio playback is not supported by this endpoint mode (vnc, ConsoleMirror)".
Status supports(const RemoteSessionCapabilities&, Feature);
// Empty when supported, else the same reason string.
std::string unsupportedReason(const RemoteSessionCapabilities&, Feature);

// ---- merge by source (§9.7 last paragraph) ---------------------------------
// Later (higher) sources override earlier ones on a per-leaf basis.
enum class CapabilitySource { Default, ProfileDeclared, ProtocolNegotiated, Companion, ObservedTest, UserOverride };
std::string_view toString(CapabilitySource) noexcept;

struct CapabilityLayer {
    CapabilitySource source = CapabilitySource::Default;
    nlohmann::json partial;  // any subset of the §9.5 object
};

struct MergedCapabilities {
    RemoteSessionCapabilities capabilities;
    // Dotted leaf path ("audio.playback") -> source that supplied the effective value.
    std::map<std::string, CapabilitySource> provenance;
    CapabilitySource sourceOf(Feature) const noexcept;  // Default when no layer set it
};

// Layers are applied in ascending source order (stable for equal sources),
// regardless of the order given.
Result<MergedCapabilities> mergeCapabilities(std::vector<CapabilityLayer> layers);

// Features that were supported in `before` and are not in `after`; used to
// disable invalid actions after a reconnect (§9.5 last line).
std::vector<Feature> lostFeatures(const RemoteSessionCapabilities& before, const RemoteSessionCapabilities& after);

}  // namespace remotewm::domain
