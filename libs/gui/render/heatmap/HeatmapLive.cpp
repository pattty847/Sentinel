#include "HeatmapLive.hpp"
#include <algorithm>

namespace heatmap {
namespace {
template<class T> bool sameOwner(const std::weak_ptr<T> &a, const std::weak_ptr<T> &b) {
    return !a.expired() && !a.owner_before(b) && !b.owner_before(a);
}

// As in stepLive, the open end is rounded up. Advancing the observed
// prefix within the forming bucket does not move the bin.
int64_t endBucket(const LiveSourceSnapshot &s, int64_t tf) {
    return (s.openEndMs - 1) / tf + 1;
}
bool usable(const LiveSourceSnapshot &s, const LiveSnapshot &live) {
    if (!s.columns || !s.gpu || s.source.empty() || s.carried || s.commonUnits <= 0 ||
        s.startMs < 0 || s.startMs % live.tfMs || s.openEndMs <= s.startMs ||
        s.openEndMs > INT64_MAX - live.tfMs) return false;
    const auto &c = *s.columns;
    const auto &g = *s.gpu;
    const auto end = endBucket(s, live.tfMs);
    return c.symbol == live.symbol && c.symbol == g.symbol && !c.layer.empty() && c.layer == g.layer &&
           c.tfMs == live.tfMs && c.tfMs == g.tfMs && c.startMs == s.startMs && c.endMs == end * live.tfMs &&
           g.firstBucket == s.startMs / live.tfMs && int64_t(g.bucketSlots.size()) == end - g.firstBucket &&
           g.availableFirstBucket == g.firstBucket && g.availableEndBucket == end && !g.ticks.empty() &&
           g.columns() == c.columns.size() && g.priceScale > 0 && std::isfinite(g.priceScale);
}
bool samePass(const LiveSourceSnapshot &a, const LiveSourceSnapshot &b) {
    if (!sameOwner(a.epoch, b.epoch) || a.source != b.source || a.startMs != b.startMs ||
        a.commonUnits != b.commonUnits || !b.gpu || !b.columns || b.carried) return false;
    const auto &x = *a.gpu, &y = *b.gpu;
    return x.layer == y.layer && x.priceScale == y.priceScale && x.ticks == y.ticks &&
           x.wide == y.wide && x.entryPageShift == y.entryPageShift &&
           x.availableFirstBucket == y.availableFirstBucket && x.availableEndBucket == y.availableEndBucket &&
           x.clipPriceLo == y.clipPriceLo && x.clipPriceHi == y.clipPriceHi;
}

// Each bucket is read independently. Absolute upload offsets can shift
// because of other buckets; the pass parameters and exact inputs cannot.
const SparseColumn *closed(const LiveSourceSnapshot &s, int64_t bucket) {
    const auto &c = *s.columns;
    const auto &g = *s.gpu;
    const auto slot = uint64_t(bucket) - uint64_t(g.firstBucket);
    if (slot >= g.bucketSlots.size() || bucket + 1 >= endBucket(s, c.tfMs)) return nullptr;
    const auto index = g.bucketSlots[slot];
    if (index >= c.columns.size() || g.columnGroups[index] >= g.columnGroups[index + 1]) return nullptr;
    const auto &col = c.columns[index];
    const int64_t ms = bucket * c.tfMs;
    if (col.bucketStartMs != ms || col.observedMs != uint64_t(c.tfMs) || col.native.empty() ||
        (col.flags & (recording::kPartial | recording::kApproximateCoverage)) ||
        !isScanned(c, ms, ms + c.tfMs)) return nullptr;
    for (const auto &n : col.native) {
        for (const auto &side : n.coverage) {
            if (side.empty()) return nullptr;
            for (const auto &r : side) if (r.coveredMs != n.observedMs) return nullptr;
        }
        for (const auto duration : n.entryCoveredMs) if (duration != n.observedMs) return nullptr;
    }
    return &col;
}
} // namespace

size_t continuityBytes(size_t sources) {
    return sizeof(LiveContinuity) + sources * sizeof(LiveSourceSnapshot::epoch);
}
bool currentEpochs(const LiveSnapshot &live) {
    return !live.sources.empty() && live.sources.size() <= LiveContinuity::kSources &&
           std::none_of(live.sources.begin(), live.sources.end(), [](const auto &s) { return s.epoch.expired(); });
}
uint64_t LiveContinuity::start(int64_t bucket) const {
    if (first < 0 || bucket < first || count <= 0 || count > kLimit || bucket - first >= count) return 0;
    return since[size_t(bucket - first)];
}
bool LiveContinuity::includes(const LivePublication &other, uint64_t earliest) const {
    return earliest && earliest <= other.version && other.version <= publication.version &&
           sameOwner(publication.lifetime, other.lifetime);
}

LiveContinuity closedContinuity(const LiveSnapshot &next, LivePublication publication,
                                const LiveSnapshot *previous) {
    if (!publication.version || publication.lifetime.expired() || !currentEpochs(next) || !next.serial ||
        next.symbol.empty() || next.tfMs < kMinuteMs || next.tfMs > kDayMs || next.tfMs % kMinuteMs ||
        next.resolution.tfMs != next.tfMs || !(next.resolution.priceScale > 0)) return {};
    bool adjacent = previous && previous->version && previous->version + 1 == publication.version &&
        previous->continuity.publication.version == previous->version &&
        sameOwner(publication.lifetime, previous->continuity.publication.lifetime) &&
        previous->serial == next.serial && previous->symbol == next.symbol && previous->tfMs == next.tfMs &&
        previous->resolution.priceScale == next.resolution.priceScale && previous->sources.size() == next.sources.size();
    int64_t first = INT64_MAX, end = 0;
    for (size_t i = 0; i < next.sources.size(); ++i) {
        const auto &s = next.sources[i];
        if (!usable(s, next)) return {};
        first = std::min(first, s.startMs / next.tfMs);
        end = std::max(end, endBucket(s, next.tfMs));
        if (adjacent && !samePass(s, previous->sources[i])) adjacent = false;
    }
    if (end - first <= 1 || end - first - 1 > LiveContinuity::kLimit) return {};
    LiveContinuity result{publication, first, end - first - 1};
    for (int64_t bucket = first; bucket < end - 1; ++bucket) {
        auto since = adjacent ? previous->continuity.start(bucket) : 0;
        if (since > publication.version - 1) since = 0;
        bool identical = since != 0, eligible = true;
        for (size_t i = 0; i < next.sources.size(); ++i) {
            const auto *column = closed(next.sources[i], bucket);
            if (!column) { eligible = false; break; }
            if (identical) {
                const auto *old = closed(previous->sources[i], bucket);
                identical = old && sameLiveColumn(*old, *column);
            }
        }
        if (eligible) result.since[size_t(bucket - first)] = identical ? since : publication.version;
    }
    return result;
}
} // namespace heatmap
