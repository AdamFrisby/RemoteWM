// Workspace layout model + deterministic layout solver and remap (design §11.2, §11.5, §11.10, §27).
#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"
#include "remotewm/layout/geometry.h"
#include "remotewm/layout/topology.h"
#include "remotewm/layout/zones.h"

namespace remotewm::layout {

enum class VisibilityTier { Focused, Visible, Thumbnail, HiddenPersistent };  // layout-derived subset of §14.3
enum class VisibilityPriority { Low, Normal, High };
enum class CollapsePolicy { CompactStrip, OverviewOnly, TabStack };                                // §11.5 step 3
enum class StabilityPolicy { StableCanvas, AdaptiveFocus, WorkspaceBound, ExplicitMultiMonitor };  // §11.7
// §11.10: an unavailable projection keeps its tile with an overlay; never replaced by the console surface.
enum class SurfaceAvailability { Available, Unbound, PermissionRequired, UnsupportedAfterUpdate };

const char* toString(VisibilityTier) noexcept;
const char* toString(CollapsePolicy) noexcept;
const char* toString(StabilityPolicy) noexcept;

struct TilePlacement {  // §27.1
    TileId id;
    EndpointId endpoint;        // nil when only the alias is known (imported config)
    std::string endpointAlias;  // e.g. "main-linux"
    std::optional<ConnectionProfileId> profile;
    std::optional<ProjectionId> projection;  // §11.10: projected virtual desktop surface
    std::string sourceLabel;                 // projection source, e.g. "Presentation Space"
    ZoneId zoneId;                           // optional; zone name is authoritative when nil
    std::string zone;                        // zone name
    NormRect rectWithinZone{0, 0, 1, 1};
    FitMode fit = FitMode::Contain;  // DISP-008
    int zOrder = 0;
    bool visible = true;
    VisibilityPriority priority = VisibilityPriority::Normal;
    std::optional<int> slot;                                    // direct focus slot
    StabilityPolicy stability = StabilityPolicy::StableCanvas;  // DISP-010
};

struct WorkspacePolicy {
    std::string focusOnActivate;  // endpoint alias of the primary endpoint
    bool privacyMode = false;
    bool layoutLocked = true;
    CollapsePolicy collapse = CollapsePolicy::CompactStrip;
    Size minTile{320, 200};  // DIP
};

struct WorkspaceLayout {  // saved geometry (§11.2); the solver never mutates it
    WorkspaceId id;
    std::string name;
    std::optional<int> directSlot;
    std::optional<TopologyProfileId> preferredTopology;
    std::vector<Zone> zones;  // workspace-specific zones; topology profile zones are the fallback
    std::vector<TilePlacement> tiles;
    WorkspacePolicy policy;
};

// DISP-005: independent saved variants per topology profile ("retain original layouts by topology").
class WorkspaceVariants {
public:
    void save(const TopologyProfileId& topology, WorkspaceLayout layout);
    const WorkspaceLayout* find(const TopologyProfileId& topology) const;
    // Variant for `topology` if saved, else the preferred/first variant (to be remapped by the solver).
    const WorkspaceLayout* resolve(const TopologyProfileId& topology) const;
    std::size_t size() const { return variants_.size(); }

private:
    std::map<TopologyProfileId, WorkspaceLayout> variants_;
    std::optional<TopologyProfileId> first_;
};

// Ephemeral geometry (§11.2): never written back to the saved layout (DISP-007).
struct TemporaryState {
    std::optional<TileId> focused;
    std::optional<TileId> maximised;                // temporary maximise / zoom
    std::optional<TileId> peek;                     // overlay peek
    std::vector<TileId> pip;                        // picture-in-picture over the maximised tile
    std::optional<std::pair<TileId, TileId>> swap;  // temporary swap
    bool overview = false;                          // all non-focused tiles drop to Thumbnail tier
    std::map<TileId, SurfaceAvailability> availability;
};

struct SolveInput {
    const WorkspaceLayout* workspace = nullptr;
    const TopologyProfile* profile = nullptr;  // topology the workspace was saved for
    const Topology* current = nullptr;
    std::optional<MatchResult> match;  // computed with matchProfile() when absent
    TemporaryState temp;
};

enum class RemapReason {
    None,
    ZoneMissing,         // zone name unknown in workspace and profile
    DisplayMissing,      // zone's display is not connected
    DisplacedByPrimary,  // made room for the primary endpoint on the remaining display
    ShrunkForStrip,      // rescaled to make room for the compact strip
    ClampedToDisplay,
    MinimumSize,
    CollapsedToOverview,  // priority 10
};
const char* toString(RemapReason) noexcept;

struct SolvedTile {
    TileId id;
    EndpointId endpoint;
    std::string endpointAlias;
    int displayIndex = -1;  // index into current topology; -1 when not placed on any display
    Rect logical;           // workspace logical coordinates
    Rect displayLocal;      // DIP relative to the display's top-left
    PixelRect physical;     // physical pixels relative to the display's top-left
    FitMode fit = FitMode::Contain;
    int z = 0;
    bool visible = false;  // drawn in the workspace window
    bool overviewOnly = false;
    bool tabbed = false;   // member of a tab stack behind the primary
    bool compact = false;  // compact strip / PiP sized (minimum size not enforced)
    bool pip = false;
    bool temporary = false;  // geometry comes from TemporaryState
    VisibilityTier tier = VisibilityTier::HiddenPersistent;
    RemapReason reason = RemapReason::None;
    std::string reasonDetail;
    SurfaceAvailability availability = SurfaceAvailability::Available;
};

struct SolvedLayout {
    std::vector<SolvedTile> tiles;  // same order as workspace.tiles
    bool remapped = false;
    std::optional<TileId> primary;    // primary/focused endpoint tile kept visible (priority 1)
    std::optional<TileId> focusHint;  // tile to focus when input-ready; nullopt if the focused tile became invalid
    MatchResult match;
    const SolvedTile* find(const TileId&) const;
};

Result<SolvedLayout> solve(const SolveInput&);

// §11.10 label: "Endpoint / Source" unless a presentation alias is active.
std::string tileLabel(std::string_view endpointName, std::string_view sourceLabel,
                      std::string_view presentationAlias = {});

}  // namespace remotewm::layout
