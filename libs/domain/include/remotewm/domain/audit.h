// Audit events (design §32.6): metadata, never content. There is deliberately no
// field that could carry keystrokes, screen contents, passwords or clipboard
// payloads; free-form detail is restricted to an allow-list of metadata keys.
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"

namespace remotewm::domain {

enum class AuditEventType {
    ControllerLocked,
    ControllerUnlocked,
    EndpointWake,
    SessionConnected,
    SessionDisconnected,
    SessionReconnected,
    AuthenticationFailure,
    IdentityFirstSeen,
    IdentityChanged,
    IdentityAccepted,
    ProtectedFocusEntered,
    ClipboardCrossedTrustZone,
    FileTransfer,
    PowerCommand,
    ProjectionPermissionGranted,
    ProjectionPermissionRevoked,
    ProjectionStarted,
    ProjectionStopped,
    ProjectionRebound,
    ProjectionFailed,
    ActiveOnlyDesktopActivated,
    PolicyChanged,
};
std::string_view toString(AuditEventType) noexcept;  // stable dotted name, e.g. "identity.changed"
std::optional<AuditEventType> auditEventTypeFromString(std::string_view) noexcept;

enum class AuditOutcome { Success, Failure, Denied };
std::string_view toString(AuditOutcome) noexcept;

struct AuditEvent {
    AuditEventType type = AuditEventType::PolicyChanged;
    std::int64_t timestampUnixMs = 0;
    AuditOutcome outcome = AuditOutcome::Success;
    std::optional<EndpointId> endpointId;
    std::optional<SessionId> sessionId;
    std::optional<ProjectionId> projectionId;
    // Metadata only; keys must be in the allow-list (see auditDetailKeyAllowed).
    std::map<std::string, std::string> detail;
    bool operator==(const AuditEvent&) const = default;
};

// Allowed keys: reason, source_zone, target_zone, format, byte_count, file_count,
// direction, power_action, policy, old_value, new_value, fingerprint,
// previous_fingerprint, command_source, profile, mechanism, mode.
bool auditDetailKeyAllowed(std::string_view key) noexcept;
inline constexpr std::size_t kMaxAuditDetailValue = 256;

// InvalidArgument when a detail key is not allow-listed or a value is oversized.
Status validate(const AuditEvent&);
// Adds detail after checking the allow-list; rejected keys are not stored.
Status addDetail(AuditEvent&, std::string_view key, std::string_view value);

nlohmann::json toJson(const AuditEvent&);
Result<AuditEvent> auditEventFromJson(const nlohmann::json&);

// Convenience constructors for the common shapes.
AuditEvent makeAuditEvent(AuditEventType, std::int64_t timestampUnixMs, AuditOutcome = AuditOutcome::Success);
AuditEvent clipboardCrossingEvent(std::int64_t timestampUnixMs, const EndpointId& target, std::string_view sourceZone,
                                  std::string_view targetZone, std::string_view format, std::uint64_t byteCount,
                                  AuditOutcome outcome);
AuditEvent identityChangedEvent(std::int64_t timestampUnixMs, const EndpointId&, std::string_view previousFingerprint,
                                std::string_view fingerprint);
AuditEvent powerCommandEvent(std::int64_t timestampUnixMs, const EndpointId&, std::string_view action,
                             AuditOutcome outcome);

}  // namespace remotewm::domain
