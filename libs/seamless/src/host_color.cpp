#include "remotewm/seamless/host_color.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace remotewm::seamless {

namespace {
constexpr std::array<Rgb, 12> kPalette{{
    {0xE6, 0x9F, 0x00},  // orange
    {0x56, 0xB4, 0xE9},  // sky blue
    {0x00, 0x9E, 0x73},  // bluish green
    {0xF0, 0xE4, 0x42},  // yellow
    {0x00, 0x72, 0xB2},  // blue
    {0xD5, 0x5E, 0x00},  // vermillion
    {0xCC, 0x79, 0xA7},  // reddish purple
    // Additions chosen greedily to maximise the minimum of normal and deuteranopic CIE76 distance
    // to everything above (every pair in this table stays > 15 under both).
    {0x7B, 0x3F, 0xF2},  // violet
    {0xDD, 0xCC, 0x77},  // sand
    {0x8B, 0x45, 0x13},  // brown
    {0x33, 0x22, 0x88},  // indigo
    {0x88, 0x22, 0x55},  // wine
}};

struct Lab {
    double l, a, b;
};

double lin(std::uint8_t c) {
    const double v = c / 255.0;
    return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
}

Lab toLabLinear(double r, double g, double b) {
    const double x = (0.4124 * r + 0.3576 * g + 0.1805 * b) / 0.95047;
    const double y = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    const double z = (0.0193 * r + 0.1192 * g + 0.9505 * b) / 1.08883;
    auto f = [](double t) { return t > 0.008856 ? std::cbrt(t) : 7.787 * t + 16.0 / 116.0; };
    return {116.0 * f(y) - 16.0, 500.0 * (f(x) - f(y)), 200.0 * (f(y) - f(z))};
}

double dist(const Lab& p, const Lab& q) {
    return std::sqrt((p.l - q.l) * (p.l - q.l) + (p.a - q.a) * (p.a - q.a) + (p.b - q.b) * (p.b - q.b));
}

Lab deut(Rgb c) {
    // Machado et al. 2009, deuteranopia severity 1.0, applied in linear RGB.
    const double r = lin(c.r), g = lin(c.g), b = lin(c.b);
    auto cl = [](double v) { return v < 0 ? 0.0 : (v > 1 ? 1.0 : v); };
    return toLabLinear(cl(0.367322 * r + 0.860646 * g - 0.227968 * b), cl(0.280085 * r + 0.672501 * g + 0.047413 * b),
                       cl(-0.011820 * r + 0.042940 * g + 0.968881 * b));
}

HostColor make(int slot, bool reused) {
    HostColor c;
    c.rgb = kPalette[static_cast<std::size_t>(slot)];
    c.paletteIndex = slot;
    c.source = reused ? HostColor::Source::PaletteReused : HostColor::Source::Palette;
    c.tag = "H" + std::to_string(slot + 1);
    return c;
}
}  // namespace

std::string Rgb::toHex() const {
    char buf[8];
    std::snprintf(buf, sizeof buf, "#%02x%02x%02x", static_cast<unsigned>(r), static_cast<unsigned>(g),
                  static_cast<unsigned>(b));
    return buf;
}

std::optional<Rgb> Rgb::parseHex(std::string_view s) {
    if (!s.empty() && s.front() == '#')
        s.remove_prefix(1);
    if (s.size() != 6)
        return std::nullopt;
    unsigned v[6];
    for (std::size_t i = 0; i < 6; ++i) {
        const char c = s[i];
        if (c >= '0' && c <= '9')
            v[i] = static_cast<unsigned>(c - '0');
        else if (c >= 'a' && c <= 'f')
            v[i] = static_cast<unsigned>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            v[i] = static_cast<unsigned>(c - 'A' + 10);
        else
            return std::nullopt;
    }
    return Rgb{static_cast<std::uint8_t>(v[0] * 16 + v[1]), static_cast<std::uint8_t>(v[2] * 16 + v[3]),
               static_cast<std::uint8_t>(v[4] * 16 + v[5])};
}

double colorDistance(Rgb a, Rgb b) noexcept {
    return dist(toLabLinear(lin(a.r), lin(a.g), lin(a.b)), toLabLinear(lin(b.r), lin(b.g), lin(b.b)));
}

double colorDistanceDeuteranopia(Rgb a, Rgb b) noexcept {
    return dist(deut(a), deut(b));
}

std::span<const Rgb> HostColorAssigner::palette() noexcept {
    return kPalette;
}

int HostColorAssigner::preferredSlot(const EndpointId& id) noexcept {
    std::uint64_t h = 0xcbf29ce484222325ull;  // FNV-1a: fixed algorithm, so stable across builds and machines
    for (std::uint8_t b : id.value.bytes) {
        h ^= b;
        h *= 0x100000001b3ull;
    }
    h ^= h >> 32;
    return static_cast<int>(h % kPalette.size());
}

std::optional<HostColor> HostColorAssigner::peek(const EndpointId& id) const {
    if (auto o = overrides_.find(id); o != overrides_.end()) {
        HostColor c;
        c.rgb = o->second;
        c.source = HostColor::Source::UserOverride;
        auto s = slots_.find(id);
        c.tag = "H" + std::to_string((s != slots_.end() ? s->second : preferredSlot(id)) + 1);
        return c;
    }
    auto s = slots_.find(id);
    if (s == slots_.end())
        return std::nullopt;
    int users = 0;
    for (const auto& [_, slot] : slots_)
        users += slot == s->second;
    return make(s->second, users > 1);
}

HostColor HostColorAssigner::colorFor(const EndpointId& id) {
    if (!slots_.contains(id)) {
        std::array<int, kPalette.size()> use{};
        for (const auto& [_, slot] : slots_)
            ++use[static_cast<std::size_t>(slot)];
        const int pref = preferredSlot(id);
        int best = pref;
        if (use[static_cast<std::size_t>(pref)] != 0) {
            // Preferred slot taken: among the least-used slots pick the one farthest (worst case of normal
            // and deuteranopic distance) from every colour already in use.
            int minUse = use[0];
            for (int u : use)
                minUse = std::min(minUse, u);
            double bestScore = -1;
            for (int i = 0; i < static_cast<int>(kPalette.size()); ++i) {
                if (use[static_cast<std::size_t>(i)] != minUse)
                    continue;
                double score = 1e9;
                for (int j = 0; j < static_cast<int>(kPalette.size()); ++j) {
                    if (use[static_cast<std::size_t>(j)] == 0 || j == i)
                        continue;
                    const Rgb a = kPalette[static_cast<std::size_t>(i)], b = kPalette[static_cast<std::size_t>(j)];
                    score = std::min({score, colorDistance(a, b), colorDistanceDeuteranopia(a, b)});
                }
                if (score > bestScore) {
                    bestScore = score;
                    best = i;
                }
            }
        }
        slots_[id] = best;
    }
    return *peek(id);
}

void HostColorAssigner::setOverride(const EndpointId& id, Rgb rgb) {
    overrides_[id] = rgb;
}
void HostColorAssigner::clearOverride(const EndpointId& id) {
    overrides_.erase(id);
}
void HostColorAssigner::forget(const EndpointId& id) {
    slots_.erase(id);
    overrides_.erase(id);
}

std::vector<HostColorAssigner::Assignment> HostColorAssigner::exportAssignments() const {
    std::map<EndpointId, Assignment> m;
    for (const auto& [id, slot] : slots_)
        m[id] = Assignment{id, slot, std::nullopt};
    for (const auto& [id, rgb] : overrides_) {
        auto& a = m[id];
        a.endpoint = id;
        a.userOverride = rgb;
        if (!slots_.contains(id))
            a.paletteIndex = -1;
    }
    std::vector<Assignment> out;
    for (auto& [_, a] : m)
        out.push_back(a);
    return out;
}

void HostColorAssigner::restore(const std::vector<Assignment>& assignments) {
    slots_.clear();
    overrides_.clear();
    for (const auto& a : assignments) {
        if (a.paletteIndex >= 0 && a.paletteIndex < static_cast<int>(kPalette.size()))
            slots_[a.endpoint] = a.paletteIndex;
        if (a.userOverride)
            overrides_[a.endpoint] = *a.userOverride;
    }
}

}  // namespace remotewm::seamless
