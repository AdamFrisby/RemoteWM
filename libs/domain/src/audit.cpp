#include "remotewm/domain/audit.h"

#include <array>
#include <utility>

namespace remotewm::domain {
namespace {
using T = AuditEventType;
constexpr std::array<std::pair<T, std::string_view>, 22> kNames{{
    {T::ControllerLocked, "controller.locked"},
    {T::ControllerUnlocked, "controller.unlocked"},
    {T::EndpointWake, "endpoint.wake"},
    {T::SessionConnected, "session.connected"},
    {T::SessionDisconnected, "session.disconnected"},
    {T::SessionReconnected, "session.reconnected"},
    {T::AuthenticationFailure, "auth.failure"},
    {T::IdentityFirstSeen, "identity.first_seen"},
    {T::IdentityChanged, "identity.changed"},
    {T::IdentityAccepted, "identity.accepted"},
    {T::ProtectedFocusEntered, "focus.protected_entered"},
    {T::ClipboardCrossedTrustZone, "clipboard.crossed_trust_zone"},
    {T::FileTransfer, "file.transfer"},
    {T::PowerCommand, "power.command"},
    {T::ProjectionPermissionGranted, "projection.permission_granted"},
    {T::ProjectionPermissionRevoked, "projection.permission_revoked"},
    {T::ProjectionStarted, "projection.started"},
    {T::ProjectionStopped, "projection.stopped"},
    {T::ProjectionRebound, "projection.rebound"},
    {T::ProjectionFailed, "projection.failed"},
    {T::ActiveOnlyDesktopActivated, "projection.active_only_activated"},
    {T::PolicyChanged, "policy.changed"},
}};
constexpr std::array<std::string_view, 17> kAllowedKeys{
    "reason",       "source_zone", "target_zone", "format",    "byte_count",  "file_count",           "direction",
    "power_action", "policy",      "old_value",   "new_value", "fingerprint", "previous_fingerprint", "command_source",
    "profile",      "mechanism",   "mode"};
}  // namespace

std::string_view toString(AuditEventType t) noexcept {
    for (const auto& [e, n] : kNames)
        if (e == t)
            return n;
    return "unknown";
}

std::optional<AuditEventType> auditEventTypeFromString(std::string_view s) noexcept {
    for (const auto& [e, n] : kNames)
        if (n == s)
            return e;
    return std::nullopt;
}

std::string_view toString(AuditOutcome o) noexcept {
    switch (o) {
        case AuditOutcome::Success:
            return "success";
        case AuditOutcome::Failure:
            return "failure";
        case AuditOutcome::Denied:
            break;
    }
    return "denied";
}

bool auditDetailKeyAllowed(std::string_view key) noexcept {
    for (auto k : kAllowedKeys)
        if (k == key)
            return true;
    return false;
}

Status validate(const AuditEvent& e) {
    for (const auto& [k, v] : e.detail) {
        if (!auditDetailKeyAllowed(k))
            return fail(ErrorCode::InvalidArgument, "audit detail key '" + k + "' is not an allowed metadata key");
        if (v.size() > kMaxAuditDetailValue)
            return fail(ErrorCode::InvalidArgument, "audit detail '" + k + "' is too long for metadata");
    }
    return {};
}

Status addDetail(AuditEvent& e, std::string_view key, std::string_view value) {
    if (!auditDetailKeyAllowed(key))
        return fail(ErrorCode::InvalidArgument,
                    "audit detail key '" + std::string(key) + "' is not an allowed metadata key");
    if (value.size() > kMaxAuditDetailValue)
        return fail(ErrorCode::InvalidArgument, "audit detail '" + std::string(key) + "' is too long for metadata");
    e.detail[std::string(key)] = std::string(value);
    return {};
}

nlohmann::json toJson(const AuditEvent& e) {
    nlohmann::json j{{"type", std::string(toString(e.type))},
                     {"timestamp_unix_ms", e.timestampUnixMs},
                     {"outcome", std::string(toString(e.outcome))}};
    if (e.endpointId)
        j["endpoint_id"] = e.endpointId->toString();
    if (e.sessionId)
        j["session_id"] = e.sessionId->toString();
    if (e.projectionId)
        j["projection_id"] = e.projectionId->toString();
    if (!e.detail.empty())
        j["detail"] = e.detail;
    return j;
}

Result<AuditEvent> auditEventFromJson(const nlohmann::json& j) {
    const auto bad = [](const char* m) { return fail(ErrorCode::InvalidArgument, m); };
    if (!j.is_object())
        return bad("audit event must be an object");
    AuditEvent e;
    auto type = j.find("type");
    if (type == j.end() || !type->is_string())
        return bad("audit event type is required");
    auto parsed = auditEventTypeFromString(type->get_ref<const std::string&>());
    if (!parsed)
        return bad("unknown audit event type");
    e.type = *parsed;
    if (auto ts = j.find("timestamp_unix_ms"); ts != j.end()) {
        if (!ts->is_number_integer())
            return bad("timestamp_unix_ms must be an integer");
        e.timestampUnixMs = ts->get<std::int64_t>();
    }
    if (auto o = j.find("outcome"); o != j.end()) {
        if (!o->is_string())
            return bad("outcome must be a string");
        const auto& s = o->get_ref<const std::string&>();
        if (s == "success")
            e.outcome = AuditOutcome::Success;
        else if (s == "failure")
            e.outcome = AuditOutcome::Failure;
        else if (s == "denied")
            e.outcome = AuditOutcome::Denied;
        else
            return bad("unknown outcome");
    }
    const auto readId = [&](const char* key, auto& out) -> Status {
        auto it = j.find(key);
        if (it == j.end())
            return {};
        using Id = typename std::remove_reference_t<decltype(out)>::value_type;
        if (!it->is_string())
            return fail(ErrorCode::InvalidArgument, std::string(key) + " must be a UUID string");
        auto id = Id::parse(it->get_ref<const std::string&>());
        if (!id)
            return fail(ErrorCode::InvalidArgument, std::string(key) + " must be a UUID string");
        out = *id;
        return {};
    };
    if (auto s = readId("endpoint_id", e.endpointId); !s)
        return std::unexpected(s.error());
    if (auto s = readId("session_id", e.sessionId); !s)
        return std::unexpected(s.error());
    if (auto s = readId("projection_id", e.projectionId); !s)
        return std::unexpected(s.error());
    if (auto d = j.find("detail"); d != j.end()) {
        if (!d->is_object() || d->size() > 32)
            return bad("detail must be a small object");
        for (auto it = d->begin(); it != d->end(); ++it) {
            if (!it->is_string())
                return bad("detail values must be strings");
            if (auto s = addDetail(e, it.key(), it->get_ref<const std::string&>()); !s)
                return std::unexpected(s.error());
        }
    }
    return e;
}

AuditEvent makeAuditEvent(AuditEventType type, std::int64_t ts, AuditOutcome outcome) {
    AuditEvent e;
    e.type = type;
    e.timestampUnixMs = ts;
    e.outcome = outcome;
    return e;
}

AuditEvent clipboardCrossingEvent(std::int64_t ts, const EndpointId& target, std::string_view sourceZone,
                                  std::string_view targetZone, std::string_view format, std::uint64_t byteCount,
                                  AuditOutcome outcome) {
    AuditEvent e = makeAuditEvent(AuditEventType::ClipboardCrossedTrustZone, ts, outcome);
    e.endpointId = target;
    (void)addDetail(e, "source_zone", sourceZone.substr(0, kMaxAuditDetailValue));
    (void)addDetail(e, "target_zone", targetZone.substr(0, kMaxAuditDetailValue));
    (void)addDetail(e, "format", format.substr(0, kMaxAuditDetailValue));
    (void)addDetail(e, "byte_count", std::to_string(byteCount));
    return e;
}

AuditEvent identityChangedEvent(std::int64_t ts, const EndpointId& id, std::string_view previousFingerprint,
                                std::string_view fingerprint) {
    AuditEvent e = makeAuditEvent(AuditEventType::IdentityChanged, ts, AuditOutcome::Denied);
    e.endpointId = id;
    (void)addDetail(e, "previous_fingerprint", previousFingerprint.substr(0, kMaxAuditDetailValue));
    (void)addDetail(e, "fingerprint", fingerprint.substr(0, kMaxAuditDetailValue));
    return e;
}

AuditEvent powerCommandEvent(std::int64_t ts, const EndpointId& id, std::string_view action, AuditOutcome outcome) {
    AuditEvent e = makeAuditEvent(AuditEventType::PowerCommand, ts, outcome);
    e.endpointId = id;
    (void)addDetail(e, "power_action", action.substr(0, kMaxAuditDetailValue));
    return e;
}

}  // namespace remotewm::domain
