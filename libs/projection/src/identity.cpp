#include "remotewm/projection/identity.h"

namespace remotewm::projection {

const char* toString(RebindOutcome o) noexcept {
    switch (o) {
        case RebindOutcome::Bound:
            return "Bound";
        case RebindOutcome::NeedsConfirmation:
            return "NeedsConfirmation";
        case RebindOutcome::Unbound:
            return "Unbound";
    }
    return "Unbound";
}

SourceSelector SourceSelector::fromDescriptor(const VirtualDesktopDescriptor& d) {
    return SourceSelector{d.provider, d.providerStableId, d.companionMarker, d.displayName, d.ordinalHint};
}

RebindResult resolveSource(const SourceSelector& sel, const std::vector<VirtualDesktopDescriptor>& all,
                           RebindPolicy policy) {
    RebindResult r;
    std::vector<const VirtualDesktopDescriptor*> pool;
    for (const auto& d : all)
        if (sel.provider.empty() || d.provider == sel.provider)
            pool.push_back(&d);

    auto unbound = [&r](std::string why) {
        r.outcome = RebindOutcome::Unbound;
        r.descriptor.reset();
        r.reason = std::move(why);
        return r;
    };

    // 1. Stable provider identity (preferred).
    if (!sel.providerStableId.empty()) {
        std::vector<const VirtualDesktopDescriptor*> hits;
        for (auto* d : pool)
            if (d->providerStableId == sel.providerStableId &&
                d->identityStability >= IdentityStability::AcrossReconnect)
                hits.push_back(d);
        if (hits.size() == 1) {
            r.outcome = RebindOutcome::Bound;
            r.descriptor = *hits[0];
            r.reason = "matched stable provider identity";
            return r;
        }
        if (hits.size() > 1)
            return unbound("stable provider identity is ambiguous");
        // A recorded stable id that no longer exists means the source was deleted or the
        // id space was reset. Fall through only to *offer* candidates, never to bind.
    }

    // 2. Companion-managed marker.
    if (!sel.companionMarker.empty() && policy != RebindPolicy::StableIdOnly) {
        std::vector<const VirtualDesktopDescriptor*> hits;
        for (auto* d : pool)
            if (d->companionMarker == sel.companionMarker)
                hits.push_back(d);
        if (hits.size() == 1 && sel.providerStableId.empty()) {
            r.outcome = RebindOutcome::Bound;
            r.descriptor = *hits[0];
            r.reason = "matched companion-managed marker";
            return r;
        }
        if (hits.size() == 1) {  // stable id vanished but marker survives: needs explicit confirmation
            r.outcome = RebindOutcome::NeedsConfirmation;
            r.candidates.push_back(*hits[0]);
            r.reason = "stable identity changed; companion marker matches one source";
            return r;
        }
        if (hits.size() > 1) {
            r.outcome = RebindOutcome::NeedsConfirmation;  // "require explicit confirmation after ambiguity"
            for (auto* d : hits)
                r.candidates.push_back(*d);
            r.reason = "companion marker is ambiguous";
            return r;
        }
    }

    // 3. Name is only ever a suggestion; ordinal and active state are never used.
    if (policy == RebindPolicy::AllowNameWithConfirmation && !sel.displayName.empty()) {
        for (auto* d : pool)
            if (d->displayName == sel.displayName)
                r.candidates.push_back(*d);
        if (!r.candidates.empty()) {
            r.outcome = RebindOutcome::NeedsConfirmation;
            r.reason = "source identity cannot be proven; same-named candidates offered";
            return r;
        }
    }
    return unbound(sel.providerStableId.empty() && sel.companionMarker.empty()
                       ? "source has no stable identity; ordinal/name are not proof"
                       : "source identity not found");
}

}  // namespace remotewm::projection
