// Directional focus (design §11.6), slot ordering and "last target" history.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/layout/geometry.h"

namespace remotewm::layout {

struct FocusCandidate {
    TileId id;
    Rect rect;                       // workspace logical coordinates (spans displays)
    std::uint64_t lastFocusSeq = 0;  // larger = focused more recently; 0 = never
    std::optional<int> slot;
};

// §11.6: half-plane rejection, angular deviation, edge-to-edge distance, orthogonal overlap preference,
// recent focus as final tie-breaker (then tile id for total determinism).
std::optional<TileId> directionalFocus(std::span<const FocusCandidate>, const TileId& current, Direction);
// As above, from an arbitrary rectangle (e.g. no tile focused: use the pointer's display rect).
std::optional<TileId> directionalFocusFrom(std::span<const FocusCandidate>, const Rect& from, Direction,
                                           const TileId* exclude = nullptr);

// Slot focus ordering: explicit slots ascending, then unslotted tiles in reading order (left→right, top→bottom).
std::vector<TileId> slotOrder(std::span<const FocusCandidate>);
std::optional<TileId> tileForSlot(std::span<const FocusCandidate>, int slot);  // 1-based over slotOrder()
std::optional<TileId> cycleFocus(std::span<const FocusCandidate>, const TileId& current, int step);

class FocusHistory {
public:
    void touch(const TileId&);  // tile gained focus
    void remove(const TileId&);
    std::optional<TileId> current() const;
    std::optional<TileId> lastTarget() const;  // previously focused tile ("last target" toggle)
    std::uint64_t seq(const TileId&) const;    // for FocusCandidate::lastFocusSeq
private:
    std::vector<TileId> order_;  // oldest → newest
};

}  // namespace remotewm::layout
