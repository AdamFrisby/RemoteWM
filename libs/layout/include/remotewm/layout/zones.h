// Zones: named normalised rectangles relative to a display or display group (design §8.9, §11.3, §4.6).
#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"
#include "remotewm/layout/geometry.h"

namespace remotewm::layout {

inline constexpr std::string_view kAllDisplays = "*";

struct Zone {
    ZoneId id;
    std::string name;     // persistent named target, e.g. "Centre/Main"
    std::string display;  // display alias; "a+b" = group spanning displays; "*" = all displays
    NormRect rect;        // normalised relative to the parent display / group
    int priority = 0;
    bool floating = false;  // picture-in-picture: intentional overlap allowed
};

// Deterministic zone id derived from (display, name) so generated layouts are reproducible.
ZoneId zoneIdFor(std::string_view display, std::string_view name);

// Built-in templates (§11.3 + §4.6). Names:
//  "full", "50/50", "66/34", "34/66", "25/50/25", "33/34/33", "main+right-rail",
//  "main+two-stacked-right", "centre-16:9+rails", "four-quadrants", "full+pip", "full+2pip",
//  "top-strip+main", "halves-stacked", "grid-N" (N tiles, near-square), "grid-CxR".
// `displayAspect` (w/h) is needed by aspect-dependent templates.
std::vector<std::string> templateNames();
Result<std::vector<Zone>> makeTemplate(std::string_view templateName, std::string_view displayAlias,
                                       double displayAspect = 16.0 / 9.0, std::string_view namePrefix = {});

struct ZoneEditOptions {
    double minWidth = 0.10;   // normalised minimum tile size
    double minHeight = 0.10;
    double snapTolerance = 0.012;
    bool snap = true;
    std::vector<double> extraSnapLines;  // besides 0, 1/4, 1/3, 1/2, 2/3, 3/4, 1 and other zone edges
};

enum class ZoneIssueKind { Overlap, TooSmall, OutOfBounds, DuplicateName, EmptyName };
struct ZoneIssue {
    ZoneIssueKind kind;
    std::string zone;
    std::string other;
};
// Validation: overlap among non-floating zones on the same parent, min size, bounds, names.
std::vector<ZoneIssue> validateZones(std::span<const Zone>, const ZoneEditOptions& = {});
// Fraction of the parent covered by non-floating zones of `display` (1.0 == tiles the full area).
double coveredArea(std::span<const Zone>, std::string_view display);

// Snap a coordinate to the nearest snap line within tolerance.
double snapValue(double v, std::span<const double> lines, double tolerance);
std::vector<double> snapLines(std::span<const Zone>, std::string_view display, Axis, const ZoneEditOptions&,
                              ZoneId exclude = {});

// --- keyboard-driven editing operations; all are pure (return the new zone set) ---
// Split `id` with a divider on `axis` at `ratio` (0..1 of the zone); the first part keeps the id/name,
// the second is named `newName` (default "<name> 2").
Result<std::vector<Zone>> splitZone(std::span<const Zone>, ZoneId id, Axis axis, double ratio,
                                    const ZoneEditOptions& = {}, std::string newName = {});
// Move one edge by `delta` (normalised; keyboard nudge). Non-floating neighbours sharing that edge follow so the
// tiling stays gap-free. Snaps, and fails with InvalidArgument if any zone would fall below minimum size.
Result<std::vector<Zone>> resizeZoneEdge(std::span<const Zone>, ZoneId id, Edge edge, double delta,
                                         const ZoneEditOptions& = {});
// Percentage entry: set an explicit rect (validated, no neighbour adjustment).
Result<std::vector<Zone>> setZoneRect(std::span<const Zone>, ZoneId id, NormRect rect, const ZoneEditOptions& = {});
// Merge two zones of the same parent whose union is exactly a rectangle; keeps `a`'s id/name.
Result<std::vector<Zone>> mergeZones(std::span<const Zone>, ZoneId a, ZoneId b);
Result<std::vector<Zone>> renameZone(std::span<const Zone>, ZoneId id, std::string name);
// Aspect-ratio preview for the editor (w/h of the zone on a display of the given aspect).
double zoneAspect(const Zone&, double displayAspect);

}  // namespace remotewm::layout
