// Snap geometry (ADR 0010 decision 3): halves, quarters, thirds for ultrawide displays, edge-drag detection and
// the Meta+Arrow keyboard cycle. Snapping is local intent: it yields a local frame rectangle; the caller asks the
// endpoint for the matching content size (shared) and keeps the position to itself.
#pragma once
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "remotewm/desktop/geometry.h"

namespace remotewm::desktop {

enum class SnapSlot : std::uint8_t {
    None,
    Left,
    Right,
    Top,
    Bottom,
    TopLeft,
    TopRight,
    BottomLeft,
    BottomRight,
    ThirdLeft,
    ThirdCentre,
    ThirdRight,
    TwoThirdsLeft,
    TwoThirdsRight,
    Maximised,  // the maximise slot: the whole work area (maximise itself is shared state, never stored as a snap)
};
const char* toString(SnapSlot slot) noexcept;
SnapSlot snapSlotFromString(std::string_view name) noexcept;  // unknown -> None

// ICCCM-style size hints mirrored from the endpoint. max 0 = unbounded, inc 0/1 = any size, base 0 = unset
// (increments then count from the minimum size, as ICCCM says).
struct SizeHints {
    Size min{1, 1};
    Size max{0, 0};
    Size inc{0, 0};
    Size base{0, 0};
    friend bool operator==(const SizeHints&, const SizeHints&) = default;
};
// The nearest size the window accepts: clamped to min/max, rounded down to base + n * inc (never below the
// minimum). The same rule the agent applies (remotewm::seamless::constrainSize), so a frame predicts the size it gets.
Size applySizeHints(Size wanted, const SizeHints& hints) noexcept;

struct Display {
    int id = 0;
    Rect geometry;
    int strutLeft = 0, strutTop = 0, strutRight = 0, strutBottom = 0;  // reserved by the taskbar
    bool primary = false;
    Rect workArea() const noexcept;
};

// Frame rectangle of a slot inside a work area. Adjacent slots tile exactly (no gap, no overlap), also for odd sizes.
Rect snapRect(SnapSlot slot, const Rect& workArea) noexcept;
// Wide enough for thirds to be useful (21:9 and wider).
bool isUltrawide(const Rect& workArea) noexcept;

struct EdgeSnap {
    SnapSlot slot = SnapSlot::None;
    Rect preview;  // frame rectangle the window would take
    int display = 0;
};
// Dragging a title bar: which slot the pointer position selects. Only outer edges count (an edge shared with a
// neighbouring display lets the window cross). Top edge = maximise slot, left/right = halves, corners = quarters.
std::optional<EdgeSnap> detectEdgeSnap(Point pointer, const std::vector<Display>& displays, int threshold = 10,
                                       int corner = 72) noexcept;

enum class SnapKey : std::uint8_t { Left, Right, Up, Down };
struct KeySnap {
    enum class Action : std::uint8_t { None, Snap, Restore, Maximise, Minimise };
    Action action = Action::None;
    SnapSlot slot = SnapSlot::None;  // for Action::Snap
    friend bool operator==(const KeySnap&, const KeySnap&) = default;
};
// Meta+Arrow semantics (Windows / KDE): from the window's current slot and maximised state to the next action.
KeySnap keyboardSnap(SnapSlot current, bool maximised, SnapKey key, bool ultrawide) noexcept;

// How remote pixels of size `remote` are shown inside `area`: scaled to fit, never above 1:1, centred (or pinned to
// the top-left corner). `letterboxed` when the pixels do not cover the area.
struct Presentation {
    Rect dest;
    double scale = 1.0;
    bool letterboxed = false;
};
Presentation fitContent(Size remote, const Rect& area, bool centred = true) noexcept;

enum Edge : unsigned { EdgeLeft = 1, EdgeRight = 2, EdgeTop = 4, EdgeBottom = 8 };
// Frame rectangle after dragging the given edges of `start` by (dx, dy): the opposite edges stay put, the content
// size honours the hints.
Rect resizeFrame(const Rect& start, unsigned edges, int dx, int dy, const SizeHints& hints,
                 const FrameMetrics& metrics) noexcept;

}  // namespace remotewm::desktop
