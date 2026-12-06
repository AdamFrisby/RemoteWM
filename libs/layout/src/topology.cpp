#include "remotewm/layout/topology.h"

#include <algorithm>
#include <cstdio>
#include <tuple>

namespace remotewm::layout {

const char* toString(FitMode m) noexcept {
    switch (m) {
        case FitMode::Contain:
            return "contain";
        case FitMode::Cover:
            return "cover";
        case FitMode::OneToOne:
            return "one_to_one";
        case FitMode::Stretch:
            return "stretch";
        case FitMode::SmartPan:
            return "smart_pan";
    }
    return "contain";
}
const char* toString(Orientation o) noexcept {
    return o == Orientation::Portrait ? "portrait" : "landscape";
}

std::string DisplayInfo::identity() const {
    return vendor + "-" + product + "-" + serial;
}

int Topology::primaryIndex() const {
    if (displays.empty())
        return -1;
    for (std::size_t i = 0; i < displays.size(); ++i)
        if (displays[i].primary)
            return static_cast<int>(i);
    for (std::size_t i = 0; i < displays.size(); ++i)
        if (displays[i].internal)
            return static_cast<int>(i);
    int best = 0;
    for (std::size_t i = 1; i < displays.size(); ++i) {
        const auto& a = displays[i].logical;
        const auto& b = displays[static_cast<std::size_t>(best)].logical;
        if (std::tie(a.x, a.y) < std::tie(b.x, b.y))
            best = static_cast<int>(i);
    }
    return best;
}

Rect Topology::bounds() const {
    Rect r{};
    for (const auto& d : displays)
        r = unite(r, d.logical);
    return r;
}

std::uint64_t stableHash64(std::string_view s, std::uint64_t seed) {
    std::uint64_t h = seed;
    for (unsigned char c : s) {
        h ^= c;
        h *= 0x100000001b3ull;
    }
    return h;
}

Uuid deterministicUuid(std::string_view key) {
    const std::uint64_t a = stableHash64(key);
    const std::uint64_t b = stableHash64(key, 0x84222325cbf29ce4ull ^ a);
    Uuid u;
    for (std::size_t i = 0; i < 8; ++i) {
        u.bytes[i] = static_cast<std::uint8_t>(a >> (56 - 8 * i));
        u.bytes[8 + i] = static_cast<std::uint8_t>(b >> (56 - 8 * i));
    }
    u.bytes[6] = static_cast<std::uint8_t>((u.bytes[6] & 0x0f) | 0x50);  // name-based style version nibble
    u.bytes[8] = static_cast<std::uint8_t>((u.bytes[8] & 0x3f) | 0x80);
    return u;
}

namespace {

std::string num(double v) {
    char buf[48];
    std::snprintf(buf, sizeof buf, "%.3f", v);
    return buf;
}

std::string hex16(std::uint64_t h) {
    char buf[20];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::string fingerprintImpl(const Topology& t, bool loose) {
    std::vector<const DisplayInfo*> order;
    for (const auto& d : t.displays)
        order.push_back(&d);
    std::sort(order.begin(), order.end(), [](const DisplayInfo* a, const DisplayInfo* b) {
        return std::make_tuple(a->logical.x, a->logical.y, a->identity(), a->connector) <
               std::make_tuple(b->logical.x, b->logical.y, b->identity(), b->connector);
    });
    const Rect b = t.bounds();
    std::string s = "remotewm-topology-v1;n=" + std::to_string(order.size()) + ";";
    int idx = 0;
    for (const auto* d : order) {
        const auto nm = d->nativeMode();
        s += "[" + d->vendor + "|" + d->product + "|";
        if (!loose)
            s += d->serial + "|" + d->connector + "|";
        s += std::to_string(nm.w) + "x" + std::to_string(nm.h) + "|" + num(d->scale) + "|" +
             toString(d->orientation()) + "|" + (d->internal ? "int" : "ext") + "|";
        if (loose)
            s += "#" + std::to_string(idx);
        else
            s += num(d->logical.x - b.x) + "," + num(d->logical.y - b.y) + "," + num(d->logical.w) + "," +
                 num(d->logical.h);
        s += "]";
        ++idx;
    }
    return hex16(stableHash64(s));
}

struct NeighbourSig {
    int l = 0, r = 0, u = 0, d = 0;
    bool operator==(const NeighbourSig&) const = default;
};

template <typename Get>
NeighbourSig neighbourSig(std::size_t n, std::size_t self, Get&& get) {
    NeighbourSig s;
    const Rect me = get(self);
    for (std::size_t i = 0; i < n; ++i) {
        if (i == self)
            continue;
        const Rect o = get(i);
        if (o.cx() < me.x)
            ++s.l;
        else if (o.cx() > me.right())
            ++s.r;
        else if (o.cy() < me.y)
            ++s.u;
        else if (o.cy() > me.bottom())
            ++s.d;
    }
    return s;
}

std::string capitalise(std::string s) {
    if (!s.empty() && s[0] >= 'a' && s[0] <= 'z')
        s[0] = static_cast<char>(s[0] - 'a' + 'A');
    return s;
}

}  // namespace

std::string fingerprint(const Topology& t) {
    return fingerprintImpl(t, false);
}
std::string looseFingerprint(const Topology& t) {
    return fingerprintImpl(t, true);
}

int MatchResult::indexOf(std::string_view alias) const {
    for (const auto& a : assignment)
        if (a.alias == alias)
            return a.currentIndex;
    return -1;
}

MatchResult matchProfile(const TopologyProfile& p, const Topology& t, const MatchWeights& w) {
    MatchResult res;
    const std::size_t np = p.displays.size(), nc = t.displays.size();
    Topology savedTopo;
    for (const auto& d : p.displays)
        savedTopo.displays.push_back(d.saved);
    if (!p.savedFingerprint.empty())
        res.exactFingerprint = p.savedFingerprint == fingerprint(t);
    else
        res.exactFingerprint = np > 0 && fingerprint(savedTopo) == fingerprint(t);

    struct Pair {
        std::size_t pi, ci;
        double score, max;
    };
    std::vector<Pair> pairs;
    const Rect sOrigin = savedTopo.bounds(), cOrigin = t.bounds();
    auto maxWithoutSerial = w.vendorProduct + w.resolution + w.orientation + w.neighbour + w.connector;
    for (std::size_t i = 0; i < np; ++i) {
        const auto& s = p.displays[i].saved;
        const auto sSig = neighbourSig(np, i, [&](std::size_t k) { return p.displays[k].saved.logical; });
        for (std::size_t j = 0; j < nc; ++j) {
            const auto& c = t.displays[j];
            const auto cSig = neighbourSig(nc, j, [&](std::size_t k) { return t.displays[k].logical; });
            double score = 0, max = maxWithoutSerial;
            // Serial only counts when both sides report one (docks may drop or scramble it).
            const bool bothSerial = !s.serial.empty() && !c.serial.empty();
            if (bothSerial) {
                max += w.serial;
                if (s.serial == c.serial && s.vendor == c.vendor)
                    score += w.serial;
            }
            const bool sameModel =
                s.vendor == c.vendor && s.product == c.product && !(s.vendor.empty() && s.product.empty());
            if (sameModel)
                score += w.vendorProduct;
            if (s.nativeMode() == c.nativeMode())
                score += w.resolution;
            if (s.orientation() == c.orientation())
                score += w.orientation;
            if (sSig == cSig)
                score += w.neighbour;
            if (!s.connector.empty() && s.connector == c.connector)
                score += w.connector;
            // Internal panel identity (§11.4): an internal panel never matches an external display.
            if (s.internal != c.internal)
                score = 0;
            bool identityEvidence = sameModel || (bothSerial && s.serial == c.serial);
            if (s.anonymous() && c.anonymous() && s.internal == c.internal) {
                // No identifiers on either side: geometry is all there is (see MatchWeights).
                const bool sameGeometry = s.nativeMode() == c.nativeMode() && std::fabs(s.scale - c.scale) < 1e-3 &&
                                          std::fabs(s.logical.w - c.logical.w) < 0.5 &&
                                          std::fabs(s.logical.h - c.logical.h) < 0.5;
                const bool samePlace = std::fabs((s.logical.x - sOrigin.x) - (c.logical.x - cOrigin.x)) < 0.5 &&
                                       std::fabs((s.logical.y - sOrigin.y) - (c.logical.y - cOrigin.y)) < 0.5;
                if (sameGeometry) {
                    score += w.anonymousGeometry;
                    if (samePlace)
                        score += w.anonymousPosition;
                    identityEvidence = true;
                }
            }
            if (!identityEvidence)
                score = std::min(score, w.minPairScore - 1);
            pairs.push_back({i, j, score, max});
        }
    }
    std::stable_sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) {
        if (a.score != b.score)
            return a.score > b.score;
        if (a.pi != b.pi)
            return a.pi < b.pi;
        return a.ci < b.ci;
    });
    std::vector<int> pAssigned(np, -1);
    std::vector<bool> cUsed(nc, false);
    std::vector<double> pScore(np, 0), pMax(np, 0);
    for (const auto& pr : pairs) {
        if (pr.score < w.minPairScore)
            break;
        if (pAssigned[pr.pi] >= 0 || cUsed[pr.ci])
            continue;
        pAssigned[pr.pi] = static_cast<int>(pr.ci);
        cUsed[pr.ci] = true;
        pScore[pr.pi] = pr.score;
        pMax[pr.pi] = pr.max;
    }
    double total = 0, denom = 0;
    for (std::size_t i = 0; i < np; ++i) {
        if (pAssigned[i] < 0)
            pMax[i] = maxWithoutSerial + (p.displays[i].saved.serial.empty() ? 0 : w.serial);
        total += pScore[i];
        denom += pMax[i];
        res.assignment.push_back({p.displays[i].alias, pAssigned[i], pScore[i]});
    }
    for (std::size_t j = 0; j < nc; ++j) {
        if (cUsed[j])
            continue;
        res.unmatchedCurrent.push_back(static_cast<int>(j));
        denom += maxWithoutSerial;  // extra displays reduce confidence
    }
    res.score = total;
    res.confidence = denom > 0 ? total / denom : 0;
    if (res.exactFingerprint)
        res.confidence = 1.0;
    return res;
}

ProfileSelection selectProfile(std::span<const TopologyProfile> profiles, const Topology& t, const SelectOptions& o) {
    ProfileSelection best;
    for (std::size_t i = 0; i < profiles.size(); ++i) {
        MatchResult m = matchProfile(profiles[i], t, o.weights);
        const bool tie = std::fabs(m.confidence - best.match.confidence) <= 1e-12;
        const bool better = best.profileIndex < 0 || m.confidence > best.match.confidence + 1e-12 ||
                            (tie && m.exactFingerprint && !best.match.exactFingerprint) ||
                            (tie && m.exactFingerprint == best.match.exactFingerprint && m.score > best.match.score);
        if (better) {
            best.profileIndex = static_cast<int>(i);
            best.match = std::move(m);
        }
    }
    if (best.profileIndex < 0)
        return best;
    const auto& p = profiles[static_cast<std::size_t>(best.profileIndex)];
    if (best.match.confidence + 1e-12 >= p.confidenceRequired)
        best.decision = MatchDecision::AutoActivate;
    else if (best.match.confidence >= o.promptThreshold)
        best.decision = MatchDecision::PromptUser;
    else {
        best.decision = MatchDecision::DeriveNew;
    }
    return best;
}

TopologyProfile deriveProfile(const Topology& t, std::string name) {
    TopologyProfile p;
    p.savedFingerprint = fingerprint(t);
    p.id = TopologyProfileId{deterministicUuid("topology-profile:" + p.savedFingerprint)};
    std::vector<std::size_t> order(t.displays.size());
    for (std::size_t i = 0; i < order.size(); ++i)
        order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const auto& ra = t.displays[a].logical;
        const auto& rb = t.displays[b].logical;
        return std::make_tuple(ra.x, ra.y, a) < std::make_tuple(rb.x, rb.y, b);
    });
    std::vector<std::string> aliases(t.displays.size());
    const std::size_t n = order.size();
    std::size_t externals = 0;
    for (const auto& d : t.displays)
        externals += d.internal ? 0 : 1;
    std::vector<std::size_t> ext;
    for (auto i : order)
        if (!t.displays[i].internal)
            ext.push_back(i);
    for (auto i : order)
        if (t.displays[i].internal)
            aliases[i] = "laptop";
    if (ext.size() == 1)
        aliases[ext[0]] = "main";
    else if (ext.size() == 2) {
        aliases[ext[0]] = "left";
        aliases[ext[1]] = "right";
    } else if (ext.size() == 3) {
        aliases[ext[0]] = "left";
        aliases[ext[1]] = "centre";
        aliases[ext[2]] = "right";
    } else
        for (std::size_t k = 0; k < ext.size(); ++k)
            aliases[ext[k]] = "display-" + std::to_string(k + 1);
    // Several internal panels are not expected; disambiguate anyway.
    int laptops = 0;
    for (auto i : order)
        if (t.displays[i].internal && laptops++ > 0)
            aliases[i] = "laptop-" + std::to_string(laptops);

    for (auto i : order) {
        const auto& d = t.displays[i];
        p.displays.push_back({aliases[i], d});
        const double aspect = d.logical.h > 0 ? d.logical.w / d.logical.h : 1.0;
        const std::string prefix = capitalise(aliases[i]) + "/";
        auto zones = makeTemplate(aspect >= 2.3 ? "66/34" : "full", aliases[i], aspect, prefix);
        if (zones)
            p.zones.insert(p.zones.end(), zones->begin(), zones->end());
    }
    if (n > 1) {
        Zone all;
        all.name = "All Displays";
        all.display = std::string(kAllDisplays);
        all.id = zoneIdFor(all.display, all.name);
        all.floating = true;
        p.zones.push_back(all);
    }
    if (name.empty()) {
        if (n == 1 && externals == 0)
            name = "Laptop";
        else if (externals == n)
            name = "Desk — " + std::to_string(n) + (n == 1 ? " display" : " displays");
        else
            name = "Laptop + " + std::to_string(externals) + (externals == 1 ? " display" : " displays");
    }
    p.name = std::move(name);
    return p;
}

void learnMatch(TopologyProfile& p, const Topology& t, const MatchResult& m) {
    for (std::size_t i = 0; i < p.displays.size() && i < m.assignment.size(); ++i) {
        const int ci = m.assignment[i].currentIndex;
        if (ci >= 0 && static_cast<std::size_t>(ci) < t.displays.size())
            p.displays[i].saved = t.displays[static_cast<std::size_t>(ci)];
    }
    bool all = !p.displays.empty() && m.unmatchedCurrent.empty();
    for (const auto& a : m.assignment)
        all = all && a.currentIndex >= 0;
    if (all)
        p.savedFingerprint = fingerprint(t);
}

std::optional<Rect> zoneParentRect(const Zone& z, const TopologyProfile& p, const Topology& t, const MatchResult& m) {
    auto rectOf = [&](std::string_view alias) -> std::optional<Rect> {
        const int ci = m.indexOf(alias);
        if (ci < 0 || static_cast<std::size_t>(ci) >= t.displays.size())
            return std::nullopt;
        return t.displays[static_cast<std::size_t>(ci)].logical;
    };
    if (z.display == kAllDisplays) {
        // A group over all saved displays only exists when every saved display is present.
        Rect r{};
        for (const auto& d : p.displays) {
            auto dr = rectOf(d.alias);
            if (!dr)
                return std::nullopt;
            r = unite(r, *dr);
        }
        if (r.empty())
            return std::nullopt;
        return r;
    }
    Rect r{};
    std::size_t start = 0;
    const std::string& s = z.display;
    while (start <= s.size()) {
        const auto plus = s.find('+', start);
        const auto alias =
            std::string_view(s).substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        auto dr = rectOf(alias);
        if (!dr)
            return std::nullopt;
        r = unite(r, *dr);
        if (plus == std::string::npos)
            break;
        start = plus + 1;
    }
    if (r.empty())
        return std::nullopt;
    return r;
}

// ---- debouncer ----
void TopologyDebouncer::setInitial(const Topology& t) {
    stable_ = t;
    stableFp_ = fingerprint(t);
    state_ = State::Stable;
}

std::vector<TopologyAction> TopologyDebouncer::onDisplayChange(Millis now, const Topology& t) {
    const std::string fp = fingerprint(t);
    switch (state_) {
        case State::Stable:
            if (fp == stableFp_)
                return {};
            state_ = State::Debouncing;
            pending_ = t;
            pendingFp_ = fp;
            firstChange_ = lastChange_ = now;
            transients_ = 0;
            return {TopologyAction::FreezeRemoteResize, TopologyAction::SnapshotEphemeral};
        case State::Debouncing:
            if (fp != pendingFp_) {
                ++transients_;
                pending_ = t;
                pendingFp_ = fp;
                lastChange_ = now;
            }
            return {};
        case State::AwaitingSolve:
            if (fp == pendingFp_)
                return {};
            ++transients_;
            state_ = State::Debouncing;
            pending_ = t;
            pendingFp_ = fp;
            firstChange_ = lastChange_ = now;
            return {};
    }
    return {};
}

std::optional<Millis> TopologyDebouncer::nextDeadline() const {
    if (state_ != State::Debouncing)
        return std::nullopt;
    return std::min(lastChange_ + cfg_.settle, firstChange_ + cfg_.maxWait);
}

std::vector<TopologyAction> TopologyDebouncer::poll(Millis now) {
    if (state_ != State::Debouncing)
        return {};
    if (now < *nextDeadline())
        return {};
    if (pendingFp_ == stableFp_) {
        state_ = State::Stable;
        return {TopologyAction::TopologyUnchanged, TopologyAction::RestoreInput, TopologyAction::UnfreezeRemoteResize};
    }
    state_ = State::AwaitingSolve;
    return {TopologyAction::TopologyStable};
}

std::vector<TopologyAction> TopologyDebouncer::onLayoutApplied(bool focusedTileStillValid) {
    if (state_ != State::AwaitingSolve)
        return {};
    stable_ = pending_;
    stableFp_ = pendingFp_;
    state_ = State::Stable;
    return {focusedTileStillValid ? TopologyAction::RestoreInput : TopologyAction::DropInputFocus,
            TopologyAction::UnfreezeRemoteResize};
}

// ---- standard topologies ----
namespace {
DisplayInfo mk(std::string connector, std::string vendor, std::string product, std::string serial, double x, double y,
               int pw, int ph, double scale, bool primary = false, bool internal = false, Rotation rot = Rotation::R0,
               double hz = 60.0) {
    DisplayInfo d;
    d.connector = std::move(connector);
    d.vendor = std::move(vendor);
    d.product = std::move(product);
    d.serial = std::move(serial);
    d.name = d.vendor + " " + d.product;
    d.pixels = {pw, ph};
    d.scale = scale;
    d.logical = {x, y, pw / scale, ph / scale};
    d.primary = primary;
    d.internal = internal;
    d.rotation = rot;
    d.refreshHz = hz;
    return d;
}
DisplayInfo laptopPanel(double x, double y, bool primary) {
    return mk("eDP-1", "BOE", "NE160QDM", "", x, y, 2880, 1800, 2.0, primary, true, Rotation::R0, 120.0);
}
}  // namespace

std::vector<std::string> standardTopologyNames() {
    return {"laptop",         "laptop-external",
            "dual-4k",        "ultrawide-portraits",
            "ultrawide-only", "mixed-dpi",
            "4k-portrait",    "1080p",
            "1440p",          "3440x1440",
            "4k-100",         "4k-150",
            "4k-200",         "ultrawide-8k-landscape-side"};
}

Result<Topology> standardTopology(std::string_view name) {
    Topology t;
    auto& d = t.displays;
    if (name == "laptop") {
        d.push_back(laptopPanel(0, 0, true));
    } else if (name == "laptop-external") {
        d.push_back(mk("DP-1", "DEL", "U2723QE", "EXT27A001", 0, 0, 2560, 1440, 1.0, true));
        d.push_back(laptopPanel(2560, 540, false));
    } else if (name == "dual-4k") {
        d.push_back(mk("DP-1", "LGE", "27UP850", "4KLEFT001", 0, 0, 3840, 2160, 1.5, true));
        d.push_back(
            mk("DP-2", "LGE", "27UP850", "4KRIGHT02", 2560, 0, 3840, 2160, 2.0, false, false, Rotation::R0, 144.0));
    } else if (name == "ultrawide-portraits") {
        d.push_back(mk("DP-3", "DEL", "U2520D", "PORTL0001", 0, 0, 1440, 2560, 1.0, false, false, Rotation::R90));
        d.push_back(
            mk("DP-1", "SAM", "Odyssey G9", "UW4900001", 1440, 560, 5120, 1440, 1.0, true, false, Rotation::R0, 120.0));
        d.push_back(mk("DP-4", "DEL", "U2520D", "PORTR0002", 6560, 0, 1440, 2560, 1.0, false, false, Rotation::R270));
    } else if (name == "ultrawide-only") {
        d.push_back(
            mk("DP-1", "SAM", "Odyssey G9", "UW4900001", 0, 0, 5120, 1440, 1.0, true, false, Rotation::R0, 120.0));
    } else if (name == "mixed-dpi") {
        d.push_back(mk("DP-1", "LGE", "27UP850", "4KPRIM001", 0, 0, 3840, 2160, 2.0, true));
        d.push_back(
            mk("DP-2", "LGE", "34GN850", "UW3400001", 1920, 0, 3440, 1440, 1.0, false, false, Rotation::R0, 144.0));
        d.push_back(
            mk("HDMI-1", "AOC", "24B2XH", "FHDPORT01", 5360, 0, 1080, 1920, 1.0, false, false, Rotation::R90, 75.0));
    } else if (name == "4k-portrait") {
        d.push_back(mk("DP-1", "LGE", "27UP850", "4KPRIM001", 0, 0, 3840, 2160, 1.5, true));
        d.push_back(mk("HDMI-1", "AOC", "24B2XH", "FHDPORT01", 2560, 0, 1080, 1920, 1.0, false, false, Rotation::R90));
    } else if (name == "1080p") {
        d.push_back(mk("HDMI-1", "AOC", "24B2XH", "FHD000001", 0, 0, 1920, 1080, 1.0, true));
    } else if (name == "1440p") {
        d.push_back(mk("DP-1", "DEL", "U2723QE", "QHD000001", 0, 0, 2560, 1440, 1.0, true));
    } else if (name == "3440x1440") {
        d.push_back(mk("DP-1", "LGE", "34GN850", "UW3400001", 0, 0, 3440, 1440, 1.0, true));
    } else if (name == "4k-100") {
        d.push_back(mk("DP-1", "LGE", "27UP850", "4KPRIM001", 0, 0, 3840, 2160, 1.0, true));
    } else if (name == "4k-150") {
        d.push_back(mk("DP-1", "LGE", "27UP850", "4KPRIM001", 0, 0, 3840, 2160, 1.5, true));
    } else if (name == "4k-200") {
        d.push_back(mk("DP-1", "LGE", "27UP850", "4KPRIM001", 0, 0, 3840, 2160, 2.0, true));
    } else if (name == "ultrawide-8k-landscape-side") {
        d.push_back(mk("DP-1", "SAM", "Odyssey Neo G9 57", "UW5700001", 0, 0, 7680, 2160, 1.5, true, false,
                       Rotation::R0, 120.0));
        d.push_back(mk("DP-2", "DEL", "U2723QE", "QHD000001", 5120, 0, 2560, 1440, 1.0));
    } else {
        return fail(ErrorCode::NotFound, "unknown standard topology");
    }
    return t;
}

}  // namespace remotewm::layout
