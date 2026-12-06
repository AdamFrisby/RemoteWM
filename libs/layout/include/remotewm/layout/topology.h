// Local display topology model, fingerprint, fuzzy profile matching (design §8.8, §11.4) and
// dock/hotplug debounce state machine (§27.4).
#pragma once

#include <chrono>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"
#include "remotewm/layout/geometry.h"
#include "remotewm/layout/zones.h"

namespace remotewm::layout {

struct DisplayInfo {
    std::string connector;  // e.g. "DP-1"; unstable behind docks
    std::string vendor;     // EDID manufacturer (PNP id or name)
    std::string product;    // EDID product / model name
    std::string serial;     // may be empty
    std::string name;       // human readable
    Rect logical;           // position/size in workspace logical coordinates (DIP), after rotation
    PixelSize pixels;       // pixel size as scanned out after rotation
    double scale = 1.0;     // device pixel ratio
    Rotation rotation = Rotation::R0;
    bool primary = false;
    bool internal = false;  // laptop panel
    double refreshHz = 60.0;

    Orientation orientation() const { return logical.h > logical.w ? Orientation::Portrait : Orientation::Landscape; }
    PixelSize nativeMode() const {  // rotation-independent
        return PixelSize{std::max(pixels.w, pixels.h), std::min(pixels.w, pixels.h)};
    }
    std::string identity() const;                                                           // "vendor-product-serial"
    bool anonymous() const { return vendor.empty() && product.empty() && serial.empty(); }  // no EDID identity
};

struct Topology {
    std::vector<DisplayInfo> displays;
    int primaryIndex() const;  // flagged primary, else internal, else left-most; -1 if empty
    Rect bounds() const;
};

// Stable (process/platform independent) FNV-1a based hashes, 16 lowercase hex chars.
std::string fingerprint(const Topology&);       // all §11.4 fields
std::string looseFingerprint(const Topology&);  // omits connector + serial + absolute offsets (dock-unstable fields)
std::uint64_t stableHash64(std::string_view, std::uint64_t seed = 0xcbf29ce484222325ull);
Uuid deterministicUuid(std::string_view key);

struct ProfileDisplay {
    std::string alias;  // "left", "centre", ...
    DisplayInfo saved;
};

struct TopologyProfile {
    TopologyProfileId id;
    std::string name;
    double confidenceRequired = 0.80;
    std::vector<ProfileDisplay> displays;
    std::vector<Zone> zones;  // Zone::display refers to aliases
    std::string savedFingerprint;
};

struct MatchWeights {  // §11.4 example scoring
    double serial = 100, vendorProduct = 40, resolution = 20, orientation = 10, neighbour = 20, connector = 5;
    double minPairScore = 40;  // below this a pair is not considered the same display
    // Displays that report no EDID identity at all (vendor, product and serial empty on both sides: Xvfb, VM and
    // VNC outputs, some docks) cannot earn `vendorProduct`. They are paired on geometry instead: same pixel mode
    // plus same logical size and scale is the evidence, and the same place in the arrangement adds to it. The two
    // parts sum to less than `vendorProduct`, so such a match never reaches the confidence of an identified one.
    double anonymousGeometry = 15, anonymousPosition = 15;
};

struct DisplayAssignment {
    std::string alias;
    int currentIndex = -1;  // -1: saved display not present
    double score = 0;
};

struct MatchResult {
    double score = 0;
    double confidence = 0;  // 0..1
    bool exactFingerprint = false;
    std::vector<DisplayAssignment> assignment;  // one per profile display, profile order
    std::vector<int> unmatchedCurrent;
    int indexOf(std::string_view alias) const;
};

MatchResult matchProfile(const TopologyProfile&, const Topology&, const MatchWeights& = {});

enum class MatchDecision { AutoActivate, PromptUser, DeriveNew };
struct SelectOptions {
    double promptThreshold = 0.50;  // below: unknown topology -> derive
    MatchWeights weights;
};
struct ProfileSelection {
    MatchDecision decision = MatchDecision::DeriveNew;
    int profileIndex = -1;
    MatchResult match;
};
// Highest confidence wins; ties broken by score then lower index (deterministic).
ProfileSelection selectProfile(std::span<const TopologyProfile>, const Topology&, const SelectOptions& = {});

// Unknown topology -> derived profile: aliases by position, one "Alias/Full" zone per display,
// ultrawides (aspect >= 2.3) get "Alias/Main" + "Alias/Secondary" (66/34), plus "All Displays" group.
TopologyProfile deriveProfile(const Topology&, std::string name = {});
// Learn (§11.4 "can be learned"): refresh saved identities of matched displays from the current topology.
void learnMatch(TopologyProfile&, const Topology&, const MatchResult&);

// Parent rectangle for a zone under an alias assignment; nullopt when a required display is absent.
std::optional<Rect> zoneParentRect(const Zone&, const TopologyProfile&, const Topology&, const MatchResult&);

// ---- §27.4 topology events: pure state machine, injectable clock (caller passes `now`) ----
using Millis = std::chrono::milliseconds;

struct DebounceConfig {
    Millis settle{1500};   // quiet period ("approximately 1–2 seconds")
    Millis maxWait{6000};  // never hold a flapping dock longer than this
};

enum class TopologyAction {
    FreezeRemoteResize,    // step 1
    SnapshotEphemeral,     // step 2
    TopologyStable,        // steps 4-7: caller matches profile, solves, moves windows, updates tiers
    TopologyUnchanged,     // transient flapping returned to the previous stable topology
    RestoreInput,          // step 8 (only if the focused tile remained valid)
    DropInputFocus,        // step 8 negative
    UnfreezeRemoteResize,  // step 9
};

class TopologyDebouncer {
public:
    enum class State { Stable, Debouncing, AwaitingSolve };
    explicit TopologyDebouncer(DebounceConfig cfg = {}) : cfg_(cfg) {}

    void setInitial(const Topology&);
    // OS reported a display change. Returns actions to perform now.
    std::vector<TopologyAction> onDisplayChange(Millis now, const Topology&);
    // Timer tick; emits TopologyStable/TopologyUnchanged once settled.
    std::vector<TopologyAction> poll(Millis now);
    // Caller finished match+solve for the stable topology.
    std::vector<TopologyAction> onLayoutApplied(bool focusedTileStillValid);

    State state() const { return state_; }
    bool resizeFrozen() const { return state_ != State::Stable; }
    const Topology& stable() const { return stable_; }
    const Topology& pending() const { return pending_; }
    std::optional<Millis> nextDeadline() const;
    int transientCount() const { return transients_; }

private:
    DebounceConfig cfg_;
    State state_ = State::Stable;
    Topology stable_, pending_;
    std::string stableFp_, pendingFp_;
    Millis firstChange_{0}, lastChange_{0};
    int transients_ = 0;
};

// Standard topologies (§3.3, §39.4) for tests and fixtures.
std::vector<std::string> standardTopologyNames();
Result<Topology> standardTopology(std::string_view name);

}  // namespace remotewm::layout
