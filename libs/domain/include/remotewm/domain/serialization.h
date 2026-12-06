// Export/import documents (design Appendix A shapes, rendered as JSON):
//   {"schema_version": 1, "endpoint": {...}}
//   {"schema_version": 1, "topology": {...}}
//   {"schema_version": 1, "workspace": {...}}
// Never contains secrets: credentials appear only as `credential_ref`.
// Import treats input as untrusted: types and ranges are checked, sizes capped;
// a newer schema_version is rejected with ErrorCode::Unsupported.
#pragma once
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "remotewm/base/result.h"
#include "remotewm/domain/model.h"

namespace remotewm::domain {

inline constexpr int kExportSchemaVersion = 1;

nlohmann::json endpointToJson(const Endpoint&);
Result<Endpoint> endpointFromJson(const nlohmann::json&);

nlohmann::json topologyToJson(const TopologyProfile&);
Result<TopologyProfile> topologyFromJson(const nlohmann::json&);

nlohmann::json workspaceToJson(const Workspace&);
Result<Workspace> workspaceFromJson(const nlohmann::json&);

// Text helpers (pretty-printed, 2 spaces). Parse failures are InvalidArgument.
std::string toJsonText(const nlohmann::json&);
Result<nlohmann::json> parseJsonText(std::string_view text);

}  // namespace remotewm::domain
