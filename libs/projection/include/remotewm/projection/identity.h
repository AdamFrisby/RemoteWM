// Source identity and rebind rules (design §8.13 "Identity rules", VDESK-004/005/013).
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "remotewm/projection/types.h"

namespace remotewm::projection {

// What a projection remembers about its source. ordinalHint/displayName are hints only.
struct SourceSelector {
    std::string provider;
    std::string providerStableId;
    std::string companionMarker;
    std::string displayName;
    std::int32_t ordinalHint = -1;
    static SourceSelector fromDescriptor(const VirtualDesktopDescriptor&);
};

enum class RebindPolicy : std::uint8_t {
    StableIdOnly,              // only a unique stable provider id rebinds
    StableIdOrMarker,          // also a unique companion marker (default)
    AllowNameWithConfirmation, // additionally offer a unique same-name candidate, never automatic
};

enum class RebindOutcome : std::uint8_t { Bound, NeedsConfirmation, Unbound };
const char* toString(RebindOutcome) noexcept;

struct RebindResult {
    RebindOutcome outcome = RebindOutcome::Unbound;
    std::optional<VirtualDesktopDescriptor> descriptor;   // Bound: the proven source
    std::vector<VirtualDesktopDescriptor> candidates;     // NeedsConfirmation: user must choose
    std::string reason;
};

// Pure. Never binds by ordinal alone, never substitutes the active desktop; any ambiguity
// or missing proof yields Unbound (or NeedsConfirmation when policy allows offering names).
RebindResult resolveSource(const SourceSelector& selector,
                           const std::vector<VirtualDesktopDescriptor>& enumerated,
                           RebindPolicy policy = RebindPolicy::StableIdOrMarker);

}  // namespace remotewm::projection
