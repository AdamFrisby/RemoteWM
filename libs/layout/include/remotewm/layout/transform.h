// Fit modes (design §11.8) and coordinate transforms (§11.9, §13.2).
#pragma once

#include <optional>

#include "remotewm/layout/geometry.h"

namespace remotewm::layout {

struct FitParams {
    FitMode mode = FitMode::Contain;
    Size tile;                  // tile size in DIP
    PixelSize remote;           // remote framebuffer pixels
    double scale = 1.0;         // local device pixel ratio (physical px per DIP)
    NormalizedPoint pan{0.5, 0.5};  // Cover / OneToOne / SmartPan: which part of the overflow is shown (0..1)
};

struct ContentMapping {
    Rect content;       // full remote surface in tile-local DIP (may exceed the tile when cropped)
    Rect visible;       // content ∩ tile: the actual content rectangle (letterbox excluded)
    Rect source;        // visible part in remote pixels (fractional)
    double remotePerDipX = 1, remotePerDipY = 1;
    PixelSize remote;
    bool valid() const { return !visible.empty() && remote.w > 0 && remote.h > 0; }
};

ContentMapping computeFit(const FitParams&);
// SmartPan helper: pan value that centres the given remote pixel (clamped).
NormalizedPoint panForFocus(const FitParams&, RemotePixelPoint focus);

// tile-local DIP → remote framebuffer pixel. nullopt = "not on remote" (letterbox / outside content, §13.2).
// With `clampOutside` (active drag / pan gesture) the point is clamped to the nearest remote pixel instead.
std::optional<RemotePixelPoint> tileToRemote(const ContentMapping&, TileLocalPoint, bool clampOutside = false);
// Inverse: centre of the remote pixel in tile-local DIP (may lie outside the tile when cropped).
TileLocalPoint remoteToTile(const ContentMapping&, RemotePixelPoint);

// Full chain: local physical pixel → DIP → workspace → tile-local → content → remote (§13.2).
struct PointerTransform {
    Rect displayLogical;   // display geometry in workspace logical coordinates
    double displayScale = 1.0;
    Rect tile;             // tile rect in workspace logical coordinates
    ContentMapping mapping;

    LocalDipPoint physicalToDip(PhysicalPixelPoint p) const;
    PhysicalPixelPoint dipToPhysical(LocalDipPoint p) const;
    WorkspacePoint dipToWorkspace(LocalDipPoint p) const;
    LocalDipPoint workspaceToDip(WorkspacePoint p) const;
    TileLocalPoint workspaceToTile(WorkspacePoint p) const;
    WorkspacePoint tileToWorkspace(TileLocalPoint p) const;
    bool insideTile(WorkspacePoint p) const;

    std::optional<RemotePixelPoint> physicalToRemote(PhysicalPixelPoint, bool clampOutside = false) const;
    std::optional<RemotePixelPoint> workspaceToRemote(WorkspacePoint, bool clampOutside = false) const;
    PhysicalPixelPoint remoteToPhysical(RemotePixelPoint) const;
};

}  // namespace remotewm::layout
