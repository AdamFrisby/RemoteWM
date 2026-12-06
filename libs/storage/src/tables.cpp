#include "table.h"

namespace remotewm::storage::detail {

#define REMOTEWM_TABLE(Record, table, order, ...)                                        \
    template <>                                                                          \
    const TableDef<Record>& tableDef<Record>() {                                         \
        using R = Record;                                                                \
        static const TableDef<R> def(table, order, std::vector<Column<R>>{__VA_ARGS__}); \
        return def;                                                                      \
    }
#define C(name, member) col<R>(name, &R::member)

REMOTEWM_TABLE(EndpointRecord, "endpoints", " ORDER BY display_name COLLATE NOCASE, endpoint_id", C("endpoint_id", id),
               C("display_name", displayName), C("presentation_alias", presentationAlias), C("os_family", osFamily),
               C("trust_zone", trustZone), C("direct_slot", directSlot), C("notes", notes), C("tags_json", tagsJson),
               C("host_color", hostColor), C("seamless_mode", seamlessMode),
               C("seamless_prefs_json", seamlessPrefsJson), C("companion_id", companionId),
               C("last_identity_fingerprint", lastIdentityFingerprint), C("last_status", lastStatus),
               C("projection_capability_json", projectionCapabilityJson), C("created_at", createdAt),
               C("updated_at", updatedAt))

REMOTEWM_TABLE(EndpointAddressRecord, "endpoint_addresses", " ORDER BY endpoint_id, priority, address",
               C("address_id", id), C("endpoint_id", endpointId), C("address", address), C("port_hint", portHint),
               C("network_scope", networkScope), C("priority", priority), C("last_success_at", lastSuccessAt))

REMOTEWM_TABLE(WakeProfileRecord, "wake_profiles", " ORDER BY endpoint_id, wake_profile_id", C("wake_profile_id", id),
               C("endpoint_id", endpointId), C("mac_address", macAddress), C("relay_id", relayId),
               C("settings_json", settingsJson))

REMOTEWM_TABLE(CredentialProfileRecord, "credential_metadata", " ORDER BY label COLLATE NOCASE, credential_ref",
               C("credential_ref", id), C("label", label), C("username", username), C("domain", domain),
               C("auth_type", authType), C("sealed_secret_locator", sealedSecretLocator), C("policy_json", policyJson),
               C("allowed_endpoints_json", allowedEndpointsJson), C("last_validated_at", lastValidatedAt),
               C("expires_at", expiresAt))

REMOTEWM_TABLE(ConnectionProfileRecord, "connection_profiles", " ORDER BY endpoint_id, name COLLATE NOCASE, profile_id",
               C("profile_id", id), C("endpoint_id", endpointId), C("name", name), C("protocol", protocol),
               C("session_mode", sessionMode), C("port", port), C("settings_json", settingsJson),
               C("credential_ref", credentialRef), C("peer_identity_policy_json", peerIdentityPolicyJson),
               C("lifecycle_policy_json", lifecyclePolicyJson), C("display_policy_json", displayPolicyJson))

REMOTEWM_TABLE(TopologyProfileRecord, "topology_profiles", " ORDER BY name COLLATE NOCASE, topology_id",
               C("topology_id", id), C("name", name), C("fingerprint_json", fingerprintJson),
               C("match_policy_json", matchPolicyJson), C("created_at", createdAt), C("updated_at", updatedAt))

REMOTEWM_TABLE(WorkspaceRecord, "workspaces", " ORDER BY name COLLATE NOCASE, workspace_id", C("workspace_id", id),
               C("name", name), C("direct_slot", directSlot), C("topology_id", topologyId),
               C("policy_json", policyJson), C("privacy_mode", privacyMode), C("protected_layout", protectedLayout),
               C("created_at", createdAt), C("updated_at", updatedAt))

REMOTEWM_TABLE(ZoneRecord, "zones", " ORDER BY workspace_id, ordinal, name, zone_id", C("zone_id", id),
               C("workspace_id", workspaceId), C("topology_id", topologyId), C("name", name),
               C("display_ref", displayRef), C("x", x), C("y", y), C("width", width), C("height", height),
               C("ordinal", ordinal))

REMOTEWM_TABLE(TileRecord, "tiles", " ORDER BY workspace_id, z_order, tile_id", C("tile_id", id),
               C("workspace_id", workspaceId), C("zone_id", zoneId), C("endpoint_id", endpointId),
               C("profile_id", profileId), C("projection_id", projectionId), C("x", x), C("y", y), C("width", width),
               C("height", height), C("z_order", zOrder), C("fit_mode", fitMode), C("visibility_tier", visibilityTier),
               C("audio_pinned", audioPinned), C("label_visible", labelVisible), C("input_eligible", inputEligible),
               C("layout_locked", layoutLocked), C("settings_json", settingsJson))

REMOTEWM_TABLE(RelayRecord, "relays", " ORDER BY name COLLATE NOCASE, relay_id", C("relay_id", id), C("name", name),
               C("address", address), C("port", port), C("identity_fingerprint", identityFingerprint),
               C("settings_json", settingsJson), C("last_seen_at", lastSeenAt))

REMOTEWM_TABLE(CompanionRecord, "companions", " ORDER BY endpoint_id, companion_id", C("companion_id", id),
               C("endpoint_id", endpointId), C("identity_fingerprint", identityFingerprint), C("address", address),
               C("port", port), C("capabilities_json", capabilitiesJson), C("last_seen_at", lastSeenAt))

REMOTEWM_TABLE(VirtualDesktopDescriptorRecord, "virtual_desktop_descriptors",
               " ORDER BY endpoint_id, ordinal, descriptor_id", C("descriptor_id", id), C("endpoint_id", endpointId),
               C("provider_id", providerId), C("name", name), C("provider_type", providerType), C("ordinal", ordinal),
               C("active", active), C("capability_mode", capabilityMode),
               C("changes_physical_console", changesPhysicalConsole), C("multiple_projections", multipleProjections),
               C("permission_state", permissionState), C("identity_stability", identityStability),
               C("last_observed_at", lastObservedAt))

REMOTEWM_TABLE(ProjectionRecord, "desktop_projections", " ORDER BY display_name COLLATE NOCASE, projection_id",
               C("projection_id", id), C("endpoint_id", endpointId), C("display_name", displayName), C("alias", alias),
               C("provider_type", providerType), C("provider_source_id", providerSourceId),
               C("source_selector_json", sourceSelectorJson), C("requested_mode", requestedMode),
               C("negotiated_mode", negotiatedMode), C("transport_profile_id", transportProfileId),
               C("display_policy_json", displayPolicyJson), C("lifecycle_policy_json", lifecyclePolicyJson),
               C("permission_policy_json", permissionPolicyJson), C("last_bound_at", lastBoundAt), C("state", state))

REMOTEWM_TABLE(KnownIdentityRecord, "peer_identities", " ORDER BY profile_id, first_seen_at, identity_id",
               C("identity_id", id), C("profile_id", profileId), C("identity_type", identityType),
               C("fingerprint", fingerprint), C("first_seen_at", firstSeenAt), C("last_seen_at", lastSeenAt),
               C("state", state))

REMOTEWM_TABLE(AuditEventRecord, "audit_events", " ORDER BY timestamp DESC, event_id", C("event_id", id),
               C("timestamp", timestamp), C("event_type", type), C("endpoint_id", endpointId),
               C("session_id", sessionId), C("metadata_json", metadataJson))

REMOTEWM_TABLE(SettingRecord, "settings", " ORDER BY key", C("key", key), C("value_json", valueJson),
               C("updated_at", updatedAt))

REMOTEWM_TABLE(WindowPlacementRecord, "window_placements", " ORDER BY last_used_at DESC, placement_id",
               C("placement_id", id), C("endpoint_id", endpointId), C("app_key", appKey), C("title_key", titleKey),
               C("ordinal", ordinal), C("topology", topology), C("display_id", displayId), C("x", x), C("y", y),
               C("width", width), C("height", height), C("desktop", desktop), C("snap", snap),
               C("minimised", minimised), C("maximised", maximised), C("last_used_at", lastUsedAt))

REMOTEWM_TABLE(DesktopStateRecord, "desktop_state", " ORDER BY topology", C("topology", topology),
               C("state_json", stateJson), C("updated_at", updatedAt))

namespace {
template <typename R>
AnyTable any(bool audit = false) {
    AnyTable t;
    t.name = tableDef<R>().table;
    t.audit = audit;
    t.dump = [](Database& db) -> Result<Json> {
        const auto& def = tableDef<R>();
        auto rows = selectRows<R>(db, def.selectSql + def.orderBy, {});
        if (!rows)
            return std::unexpected(rows.error());
        Json arr = Json::array();
        for (const auto& r : *rows)
            arr.push_back(rowToJson(r));
        return arr;
    };
    t.load = [](Database& db, const Json& rows) -> Result<std::int64_t> {
        const auto& def = tableDef<R>();
        if (!rows.is_array())
            return fail(ErrorCode::InvalidArgument, def.table + ": expected an array");
        std::int64_t n = 0;
        for (const auto& j : rows.items()) {
            auto r = jsonToRow<R>(j);
            if (!r)
                return std::unexpected(r.error());
            if (auto s = writeRow(db, def.upsertSql, *r); !s)
                return std::unexpected(s.error());
            ++n;
        }
        return n;
    };
    return t;
}
}  // namespace

const std::vector<AnyTable>& allTables() {
    static const std::vector<AnyTable> tables = {
        any<SettingRecord>(),
        any<RelayRecord>(),
        any<CredentialProfileRecord>(),
        any<TopologyProfileRecord>(),
        any<EndpointRecord>(),
        any<EndpointAddressRecord>(),
        any<WakeProfileRecord>(),
        any<CompanionRecord>(),
        any<ConnectionProfileRecord>(),
        any<KnownIdentityRecord>(),
        any<VirtualDesktopDescriptorRecord>(),
        any<ProjectionRecord>(),
        any<WorkspaceRecord>(),
        any<ZoneRecord>(),
        any<TileRecord>(),
        any<WindowPlacementRecord>(),
        any<DesktopStateRecord>(),
        any<AuditEventRecord>(true),
    };
    return tables;
}

}  // namespace remotewm::storage::detail
