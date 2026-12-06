// Dirty-rectangle utilities for the damage-region upload path (design §24.4).
// Qt-free; all arithmetic is overflow-checked (64-bit intermediates on 32-bit inputs).
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace remotewm::frame {

/// Hard cap on dirty rectangles stored per frame in the shared ring; more than this collapses to "full".
inline constexpr std::size_t kMaxDirtyRects = 64;

struct Rect {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;

    constexpr bool empty() const noexcept { return width == 0 || height == 0; }
    constexpr std::uint64_t area() const noexcept { return std::uint64_t{width} * height; }
    constexpr bool operator==(const Rect&) const = default;
};

/// Intersects `r` with [0,boundsWidth) x [0,boundsHeight). Returns an empty Rect{} when nothing remains.
/// Safe for hostile input (x + width overflowing uint32 etc.).
Rect clampRect(Rect r, std::uint32_t boundsWidth, std::uint32_t boundsHeight) noexcept;

/// Smallest rectangle containing both (either may be empty).
Rect unionRect(Rect a, Rect b) noexcept;

/// Merges rectangles in place:
///  1. drops empty rects;
///  2. losslessly merges pairs whose bounding box is no larger than the sum of their areas
///     (contained, duplicated, exactly adjacent, heavily overlapping);
///  3. while more than `maxCount` remain, merges the pair with the least wasted area.
/// Result always covers every input pixel. `maxCount` == 0 is treated as 1.
void coalesceRects(std::vector<Rect>& rects, std::size_t maxCount = kMaxDirtyRects);

/// A frame's damage: either "everything" or a bounded, clamped, coalesced list.
struct Damage {
    bool full = false;
    std::vector<Rect> rects;  // meaningless when full

    static Damage fullFrame() { return Damage{true, {}}; }
    bool emptyDamage() const noexcept { return !full && rects.empty(); }
};

/// Validates (clamps to bounds), coalesces and caps `rects`. `full` short-circuits to Damage::fullFrame().
Damage normalizeDamage(std::span<const Rect> rects, bool full, std::uint32_t boundsWidth,
                       std::uint32_t boundsHeight, std::size_t maxCount = kMaxDirtyRects);

/// a ∪= b (both already normalized for the same bounds).
void mergeDamage(Damage& a, const Damage& b, std::size_t maxCount = kMaxDirtyRects);

struct UploadPolicy {
    std::size_t maxRects = 16;             // more sub-uploads than this are not worth it
    double fullUploadAreaFraction = 0.5;   // damaged area above this fraction of the surface => full upload
};

struct UploadPlan {
    bool full = false;          // upload the whole texture
    std::vector<Rect> rects;    // otherwise: sub-rect uploads (may be empty = nothing changed)
};

/// §24.4 steps 1-4: validate + coalesce, cap count, apply area threshold.
UploadPlan planUpload(std::span<const Rect> rects, bool full, std::uint32_t width, std::uint32_t height,
                      const UploadPolicy& policy = {});

}  // namespace remotewm::frame
