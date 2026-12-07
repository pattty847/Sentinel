#include "Profile.hpp"
#include "ProfileInternal.hpp"
#include <algorithm>

namespace sentinel::profile {
namespace {
void allocate(ProfileData& data) {
    const auto count = detail::rows(data.extent);
    data.timeCount.assign(count, 0);
    data.buy.assign(count, 0);
    data.sell.assign(count, 0);
}
template<class Counts>
void addRows(ProfileData& out, const std::optional<RowRange>& extent, const Counts& counts,
             const std::vector<int64_t>& buy, const std::vector<int64_t>& sell) {
    if (!extent) return;
    const auto offset = static_cast<size_t>(extent->lowRow - out.extent->lowRow);
    for (size_t i = 0; i < buy.size(); ++i) {
        out.timeCount[offset + i] = detail::add(out.timeCount[offset + i], counts[i]);
        out.buy[offset + i] = detail::add(out.buy[offset + i], buy[i]);
        out.sell[offset + i] = detail::add(out.sell[offset + i], sell[i]);
    }
}
void checkTotalVolume(const ProfileData& data) {
    auto total = data.unlocatedVolume;
    for (size_t i = 0; i < data.buy.size(); ++i)
        total = detail::add(detail::add(total, data.buy[i]), data.sell[i]);
}
} // namespace

Profile fold(const Grid& grid, const ProfileSpec& spec, std::span<const Slab* const> slabs) {
    detail::validateGrid(grid);
    detail::validateSpec(spec);
    ProfileData out;
    out.grid = grid;
    out.spec = spec;
    std::vector<const SlabData*> selected;
    for (const auto& slab : slabs) {
        if (!slab) throw std::invalid_argument("null profile slab");
        const auto& data = slab->data();
        if (data.key.periodStart >= spec.t0 && data.key.periodStart < spec.t1)
            selected.push_back(&data);
    }
    std::sort(selected.begin(), selected.end(), [](const auto* a, const auto* b) {
        return a->key.periodStart < b->key.periodStart;
    });
    auto next = spec.t0;
    for (const auto* slab : selected) {
        if (slab->key.grid != grid || slab->key.periodStart != next ||
            slab->key.periodLen != std::min(spec.periodLen, spec.t1 - next))
            throw std::invalid_argument("profile slabs do not tile the requested grid and range");
        next = detail::add(next, slab->key.periodLen);
        detail::include(out.extent, slab->extent);
    }
    if (next != spec.t1) throw std::invalid_argument("profile range has missing slabs");
    allocate(out);
    for (const auto* slab : selected) {
        addRows(out, slab->extent, slab->occupied, slab->buy, slab->sell);
        out.unlocatedVolume = detail::add(out.unlocatedVolume, slab->unlocatedVolume);
        out.coverage = detail::combine(out.coverage, slab->coverage);
        detail::appendFirstHour(out.firstHour, slab->minuteExtremes);
        out.revisions.push_back({slab->key.periodStart, slab->key.periodLen, slab->revision});
    }
    checkTotalVolume(out);
    return Profile(std::move(out));
}

Profile merge(const Profile& left, const Profile& right) {
    const auto& a = left.data();
    const auto& b = right.data();
    if (a.grid != b.grid || a.spec.periodLen != b.spec.periodLen || a.spec.t1 != b.spec.t0 ||
        (b.spec.t0 != b.spec.t1 && (a.spec.t1 - a.spec.t0) % a.spec.periodLen != 0))
        throw std::invalid_argument("profile merge needs adjacent ranges on the same period lattice");
    ProfileData out;
    out.grid = a.grid;
    out.spec = {a.spec.t0, b.spec.t1, a.spec.periodLen};
    detail::validateSpec(out.spec);
    out.extent = a.extent;
    detail::include(out.extent, b.extent);
    allocate(out);
    for (const auto* from : {&a, &b}) {
        addRows(out, from->extent, from->timeCount, from->buy, from->sell);
        out.unlocatedVolume = detail::add(out.unlocatedVolume, from->unlocatedVolume);
        out.coverage = detail::combine(out.coverage, from->coverage);
        detail::appendFirstHour(out.firstHour, from->firstHour);
        out.revisions.insert(out.revisions.end(), from->revisions.begin(), from->revisions.end());
    }
    checkTotalVolume(out);
    return Profile(std::move(out));
}
} // namespace sentinel::profile
