#include "remotewm/layout/focus.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <tuple>

namespace remotewm::layout {

namespace {
struct Scored {
    const FocusCandidate* c = nullptr;
    bool overlap = false;
    double cost = 0;
};

double intervalGap(double a0, double a1, double b0, double b1) {
    if (b0 >= a1)
        return b0 - a1;
    if (a0 >= b1)
        return a0 - b1;
    return 0;
}
}  // namespace

std::optional<TileId> directionalFocusFrom(std::span<const FocusCandidate> cands, const Rect& from, Direction dir,
                                           const TileId* exclude) {
    constexpr double kEps = 1e-6;
    const bool horizontal = dir == Direction::Left || dir == Direction::Right;
    const double sign = (dir == Direction::Right || dir == Direction::Down) ? 1.0 : -1.0;
    const double ref = std::max({from.w, from.h, 1.0});
    std::optional<Scored> best;
    for (const auto& c : cands) {
        if (exclude && c.id == *exclude)
            continue;
        if (c.rect.empty())
            continue;
        // 1-2. centres; reject outside the requested half-plane
        const double dx = c.rect.cx() - from.cx(), dy = c.rect.cy() - from.cy();
        const double along = sign * (horizontal ? dx : dy);
        const double perp = std::fabs(horizontal ? dy : dx);
        if (along <= kEps)
            continue;
        // 3. angular deviation from the axis, normalised 0..1
        const double angle = std::atan2(perp, along) / (std::numbers::pi / 2);
        // 4. edge-to-edge distance
        double gapAlong, gapOrtho, ov;
        if (horizontal) {
            gapAlong = sign > 0 ? c.rect.x - from.right() : from.x - c.rect.right();
            gapOrtho = intervalGap(from.y, from.bottom(), c.rect.y, c.rect.bottom());
            ov = std::min(from.bottom(), c.rect.bottom()) - std::max(from.y, c.rect.y);
        } else {
            gapAlong = sign > 0 ? c.rect.y - from.bottom() : from.y - c.rect.bottom();
            gapOrtho = intervalGap(from.x, from.right(), c.rect.x, c.rect.right());
            ov = std::min(from.right(), c.rect.right()) - std::max(from.x, c.rect.x);
        }
        gapAlong = std::max(0.0, gapAlong);
        Scored s;
        s.c = &c;
        s.overlap = ov > kEps;  // 5. overlapping projection on the orthogonal axis
        s.cost = std::round((std::hypot(gapAlong, gapOrtho) + angle * ref) * 1e4) / 1e4;
        auto better = [](const Scored& a, const Scored& b) {
            if (a.overlap != b.overlap)
                return a.overlap;
            if (a.cost != b.cost)
                return a.cost < b.cost;
            if (a.c->lastFocusSeq != b.c->lastFocusSeq)
                return a.c->lastFocusSeq > b.c->lastFocusSeq;  // 6.
            return a.c->id < b.c->id;
        };
        if (!best || better(s, *best))
            best = s;
    }
    if (!best)
        return std::nullopt;
    return best->c->id;
}

std::optional<TileId> directionalFocus(std::span<const FocusCandidate> cands, const TileId& current, Direction dir) {
    for (const auto& c : cands)
        if (c.id == current)
            return directionalFocusFrom(cands, c.rect, dir, &current);
    return std::nullopt;
}

std::vector<TileId> slotOrder(std::span<const FocusCandidate> cands) {
    std::vector<const FocusCandidate*> v;
    for (const auto& c : cands)
        v.push_back(&c);
    std::stable_sort(v.begin(), v.end(), [](const FocusCandidate* a, const FocusCandidate* b) {
        if (a->slot.has_value() != b->slot.has_value())
            return a->slot.has_value();
        if (a->slot && b->slot && *a->slot != *b->slot)
            return *a->slot < *b->slot;
        return std::make_tuple(a->rect.x, a->rect.y, a->id) < std::make_tuple(b->rect.x, b->rect.y, b->id);
    });
    std::vector<TileId> out;
    for (const auto* c : v)
        out.push_back(c->id);
    return out;
}

std::optional<TileId> tileForSlot(std::span<const FocusCandidate> cands, int slot) {
    for (const auto& c : cands)
        if (c.slot && *c.slot == slot)
            return c.id;
    // Unslotted tiles fill the remaining slot numbers in reading order.
    const auto order = slotOrder(cands);
    std::vector<TileId> unslotted;
    std::vector<int> used;
    for (const auto& c : cands)
        if (c.slot)
            used.push_back(*c.slot);
    for (const auto& id : order)
        for (const auto& c : cands)
            if (c.id == id && !c.slot)
                unslotted.push_back(id);
    int next = 1;
    for (const auto& id : unslotted) {
        while (std::find(used.begin(), used.end(), next) != used.end())
            ++next;
        if (next == slot)
            return id;
        ++next;
    }
    return std::nullopt;
}

std::optional<TileId> cycleFocus(std::span<const FocusCandidate> cands, const TileId& current, int step) {
    const auto order = slotOrder(cands);
    if (order.empty())
        return std::nullopt;
    const auto it = std::find(order.begin(), order.end(), current);
    const auto sz = static_cast<long>(order.size());
    if (it == order.end())
        return step >= 0 ? order.front() : order.back();
    const long i = ((static_cast<long>(it - order.begin()) + step) % sz + sz) % sz;
    return order[static_cast<std::size_t>(i)];
}

void FocusHistory::touch(const TileId& id) {
    std::erase(order_, id);
    order_.push_back(id);
}
void FocusHistory::remove(const TileId& id) {
    std::erase(order_, id);
}
std::optional<TileId> FocusHistory::current() const {
    if (order_.empty())
        return std::nullopt;
    return order_.back();
}
std::optional<TileId> FocusHistory::lastTarget() const {
    if (order_.size() < 2)
        return std::nullopt;
    return order_[order_.size() - 2];
}
std::uint64_t FocusHistory::seq(const TileId& id) const {
    for (std::size_t i = 0; i < order_.size(); ++i)
        if (order_[i] == id)
            return i + 1;
    return 0;
}

}  // namespace remotewm::layout
