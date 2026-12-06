// Validation of domain values. Every function returns remotewm::Status with
// ErrorCode::InvalidArgument and a message naming the offending field.
#pragma once
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/domain/model.h"

namespace remotewm::domain {

inline constexpr int kMinSlot = 1;
inline constexpr int kMaxSlot = 9;  // §12.2: slots 1..9
inline constexpr std::int32_t kMaxRemoteDimension = 16384;

bool isValidMac(std::string_view) noexcept;  // six hex octets separated by ':' or '-'
// Canonical lower-case colon form, or InvalidArgument.
Result<std::string> normaliseMac(std::string_view);

Status validateSlot(int slot);
Status validate(const NormRect&);  // within [0,1], positive size, finite
Status validate(const Zone&);
Status validate(const WakeIdentity&);
Status validate(const NetworkAddress&);
// Flags SessionMode::Unknown ("must be resolved"), unknown protocol, bad sizes.
Status validate(const ConnectionProfile&);
// True for profiles that are syntactically fine but still in setup
// (mode Unknown) and must be shown prominently (§8.3).
bool needsModeResolution(const ConnectionProfile&) noexcept;
Status validate(const CredentialProfile&);
// §8.13 identity rules: never bind solely by ordinal.
Status validate(const DesktopProjection&);
Status validate(const Endpoint&);
Status validate(const TopologyProfile&);  // unique display aliases / zone names, zones reference displays
Status validate(const Workspace&);
// Tiles must reference zones that exist in the topology.
Status validate(const Workspace&, const TopologyProfile&);
// No two entries share a direct slot.
Status validateUniqueSlots(const std::vector<Endpoint>&);
Status validateUniqueSlots(const std::vector<Workspace>&);

}  // namespace remotewm::domain
