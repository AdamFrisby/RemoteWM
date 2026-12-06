// Bridges the core API protobuf objects to libs/storage records. Typed columns are always
// filled (so other tools see the rows); the full non-secret proto is kept as JSON in the
// record's settings/policy JSON column so nothing is lost on reload.
#pragma once
#include <google/protobuf/message.h>

#include <string>
#include <vector>

#include "core_api.pb.h"
#include "remotewm/base/result.h"
#include "remotewm/storage/store.h"

namespace remotewm::core::persist {

std::string toJson(const google::protobuf::Message& m);
bool fromJson(const std::string& json, google::protobuf::Message* out);

template <typename Id>
Id idFromBytes(const std::string& raw) {
    if (auto u = Uuid::fromBytes(raw))
        return Id{*u};
    return Id{};
}

Status saveEndpoint(storage::Store&, const v1::Endpoint&);
Result<std::vector<v1::Endpoint>> loadEndpoints(storage::Store&);

Status saveWorkspace(storage::Store&, const v1::Workspace&);
Result<std::vector<v1::Workspace>> loadWorkspaces(storage::Store&);

Status saveTopology(storage::Store&, const v1::TopologyProfile&);
Result<std::vector<v1::TopologyProfile>> loadTopologies(storage::Store&);

Status saveCredential(storage::Store&, const v1::CredentialInfo&);
Result<std::vector<v1::CredentialInfo>> loadCredentials(storage::Store&);

// Pinned peer fingerprint for a connection profile ("" = none).
std::string pinnedFingerprint(storage::Store&, const ConnectionProfileId&);
Status pinFingerprint(storage::Store&, const ConnectionProfileId&, const std::string& fingerprint);

std::int64_t nowMs();

}  // namespace remotewm::core::persist
