#include "LiveVolumePolicy.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace chart::live_volume {
namespace {
using Kind = Map::Entry::Kind;
constexpr double unit = double(Map::unit);

struct Slots {
    int64_t first = 0, end = 0; // [first, end), inside the shown slots
};
std::optional<Slots> shown(const Map& map, double start, double end) {
    if (!std::isfinite(start) || !std::isfinite(end) || start >= end || !map.positions()) return std::nullopt;
    const double lo = std::max(std::floor(start / unit), double(map.firstSlot()));
    const double hi = std::min(std::ceil(end / unit), double(map.endSlot()));
    if (lo >= hi) return std::nullopt;
    return Slots{int64_t(lo), int64_t(hi)};
}

std::optional<int64_t> pricedAt(const Map& map, double position, Slots view) {
    const auto slot = Map::slotAt(position);
    if (!slot || *slot < view.first || *slot >= view.end || !map.at(*slot).group) return std::nullopt;
    return slot;
}

// The priced slot nearest `centre`, the older one first at equal distance.
std::optional<int64_t> nearestPriced(const Map& map, int64_t centre, Slots view) {
    for (int64_t step = 0; centre - step >= view.first || centre + step < view.end; ++step) {
        for (const int64_t slot : {centre - step, centre + step})
            if (slot >= view.first && slot < view.end && map.at(slot).group) return slot;
    }
    return std::nullopt;
}

Issue issueFor(Map::Gap gap) {
    switch (gap) {
    case Map::Gap::Unverified: return Issue::Unverified;
    case Map::Gap::Missing: return Issue::Missing;
    case Map::Gap::Closing: return Issue::Closing;
    case Map::Gap::Withdrawn: return Issue::Withdrawn;
    }
    return Issue::Unavailable;
}
} // namespace

std::optional<Anchor> anchor(const Map& map, double start, double end, std::optional<double> pointer) {
    const auto view = shown(map, start, end);
    if (!view) return std::nullopt;
    auto slot = pointer ? pricedAt(map, *pointer, *view) : std::nullopt;
    if (!slot) {
        const auto middle = Map::slotAt(start + (end - start) * .5);
        slot = nearestPriced(map, std::clamp(middle.value_or(view->first), view->first, view->end - 1), *view);
    }
    if (!slot) return std::nullopt;
    return Anchor{map.at(*slot).group->firstId, *slot, (double(*slot) * unit - start) / (end - start)};
}

int64_t startFor(const Anchor& anchor, int64_t slot, int64_t span) {
    return std::llround(double(slot) * unit - anchor.fraction * double(span));
}

Range pin(const Map& map, double start, double end, const Anchor& anchor) {
    const auto view = shown(map, start, end);
    const auto* held = map.find(anchor.id);
    if (!view || !held) return {anchor.id, anchor.id};
    const int64_t at = *map.slotOf(anchor.id);
    uint64_t first = held->firstId, last = held->lastId;
    for (int64_t slot = at - 1; slot >= view->first; --slot) {
        const auto* group = map.at(slot).group;
        if (!group) break;
        first = group->firstId;
    }
    for (int64_t slot = at + 1; slot < view->end; ++slot) {
        const auto* group = map.at(slot).group;
        if (!group) break;
        last = group->lastId;
    }
    return live_ticks::pin({first, last}, anchor.id);
}

Issue visible(const Map& map, double start, double end, bool detached) {
    if (!std::isfinite(start) || !std::isfinite(end) || start >= end || !map.positions()) return Issue::None;
    const double first = std::floor(start / unit), last = std::ceil(end / unit);
    const auto from = int64_t(std::clamp(first, double(Map::minSlot), double(Map::maxSlot)));
    const auto to = int64_t(std::clamp(last, double(Map::minSlot), double(Map::maxSlot)));
    if (const auto gap = map.gapIn(from, to)) return issueFor(*gap);
    // Blank room beside the first group is not a hole. A detached view that
    // lies wholly before it is looking at what cannot be shown.
    if (!detached || to > map.firstSlot()) return Issue::None;
    switch (map.past()) {
    case Map::Past::Cropped: return Issue::Loading;
    case Map::Past::Unpriced: return Issue::Unavailable;
    case Map::Past::None: break;
    }
    return Issue::None;
}

int formatBtc(int64_t satoshis, char (&out)[24]) {
    if (satoshis < 0) return std::snprintf(out, sizeof out, "-");
    const long long whole = satoshis / 100'000'000;
    long long rest = satoshis % 100'000'000;
    int digits = 8;
    for (; digits > 2 && rest % 10 == 0; --digits) rest /= 10;
    return std::snprintf(out, sizeof out, "%lld.%0*lld", whole, digits, rest);
}
} // namespace chart::live_volume
