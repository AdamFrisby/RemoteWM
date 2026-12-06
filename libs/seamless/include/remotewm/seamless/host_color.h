// Deterministic per-endpoint frame colours (ADR 0009). The colour is LOCAL chrome: it is derived from the
// endpoint id and user settings only, never from anything the remote side sends.
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/ids.h"

namespace remotewm::seamless {

struct Rgb {
    std::uint8_t r = 0, g = 0, b = 0;
    bool operator==(const Rgb&) const = default;
    std::string toHex() const;                             // "#rrggbb"
    static std::optional<Rgb> parseHex(std::string_view);  // "#rrggbb" or "rrggbb"
};

// Perceptual-ish distance (CIE76 in L*a*b*). >= ~20 is comfortably distinguishable as a border colour.
double colorDistance(Rgb a, Rgb b) noexcept;
// Same distance after simulating deuteranopia (red-green colour blindness, the most common form).
double colorDistanceDeuteranopia(Rgb a, Rgb b) noexcept;

struct HostColor {
    Rgb rgb;
    enum class Source { UserOverride, Palette, PaletteReused } source = Source::Palette;
    int paletteIndex = -1;  // -1 for overrides
    // Colour must never be the only cue (design accessibility rule): a short text tag derived from the
    // endpoint id's palette slot is rendered next to the title, e.g. "H3".
    std::string tag;
};

class HostColorAssigner {
public:
    // Okabe-Ito colour-blind-safe set plus five additions (12 total, pairwise CIE76 > 15 also under deuteranopia); black/white/grey are excluded
    // because they read as ordinary window chrome.
    static std::span<const Rgb> palette() noexcept;
    // Pure function of the id: preferred palette slot. Stable across restarts and machines.
    static int preferredSlot(const EndpointId& id) noexcept;

    // Returns the colour for an endpoint, assigning one on first use. Assignment is deterministic given the
    // same sequence of calls; persist with exportAssignments()/restore() so it is stable regardless of order.
    HostColor colorFor(const EndpointId& id);
    std::optional<HostColor> peek(const EndpointId& id) const;

    void setOverride(const EndpointId& id, Rgb rgb);
    void clearOverride(const EndpointId& id);
    void forget(const EndpointId& id);  // endpoint deleted: frees its slot

    struct Assignment {
        EndpointId endpoint;
        int paletteIndex = -1;          // -1 when only an override exists
        std::optional<Rgb> userOverride;
    };
    std::vector<Assignment> exportAssignments() const;
    // Invalid palette indexes are dropped (the endpoint is simply re-assigned on next use).
    void restore(const std::vector<Assignment>& assignments);

private:
    std::map<EndpointId, int> slots_;
    std::map<EndpointId, Rgb> overrides_;
};

}  // namespace remotewm::seamless
