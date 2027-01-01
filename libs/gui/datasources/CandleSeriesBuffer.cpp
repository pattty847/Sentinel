/*
Sentinel — CandleSeriesBuffer
*/
#include "CandleSeriesBuffer.hpp"
#include "SentinelLogging.hpp"

#include "../chart/core/LiveTickPolicy.hpp"
#include <algorithm>
#include <limits>
#include <map>
#include <set>

namespace {
using TickState = sentinel::marketdata::TickCoverage;
using Issue = CandleSeriesBuffer::TickIssue;
using Range = CandleSeriesBuffer::IdRange;
constexpr auto maxId = chart::live_ticks::lastId;
constexpr auto unit = instrument::unitsPerTradeId;

struct Dirty {
    qint64 start = std::numeric_limits<qint64>::max(), end = 0;
    void include(uint64_t first, uint64_t last, int64_t step) {
        start = std::min(start, qint64(first * step));
        end = std::max(end, qint64((last + 1) * step));
    }
};

Issue issueFor(TickState state) {
    switch (state) {
    case TickState::Complete:
    case TickState::Forming: return Issue::None;
    case TickState::Conflict: return Issue::Conflict;
    case TickState::Incomplete: return Issue::Partial;
    case TickState::Loading: return Issue::Loading;
    case TickState::Unavailable: return Issue::Unavailable;
    }
    return Issue::Unknown;
}
} // namespace

struct CandleSeriesBuffer::TickSeries {
    uint64_t ticks;
    int64_t step;
    TickWindow window;
    std::map<uint64_t, CandleBar> prices;
    std::set<uint64_t> conflicts; // slots with only quarantined IDs
    std::vector<IdRange> evictions;
    // Problem slots and the first missing key after each run. Visible checks
    // never have to scan the retained history or enumerate a gap.
    std::set<uint64_t> breaks;

    explicit TickSeries(int n) : ticks(n), step(n * unit) {}
    void includeExtent(Dirty& dirty) const {
        if (window.extent) dirty.include(window.extent->first / ticks, window.extent->last / ticks, step);
        for (const auto r : evictions) dirty.include(r.first / ticks, r.last / ticks, step);
    }

    bool valid(const Slot& slot) const {
        if (slot.expected != ticks || slot.key > maxId / ticks || slot.observed > ticks ||
            slot.conflicts > ticks - slot.observed || bool(slot.prices) != (slot.observed != 0) ||
            slot.complete() != (slot.observed == ticks) ||
            (slot.conflicts != 0) != (slot.coverage == TickState::Conflict)) return false;
        if (!slot.prices) return slot.conflicts && !slot.firstPresent && !slot.lastPresent && !slot.volume;
        const auto& p = *slot.prices;
        return p.firstId <= p.lastId && p.firstId / ticks == slot.key && p.lastId / ticks == slot.key &&
               slot.observed <= p.lastId - p.firstId + 1 && slot.firstPresent == (p.firstId % ticks == 0) &&
               slot.lastPresent == (p.lastId % ticks == ticks - 1) && slot.coverage != TickState::Unavailable &&
               p.firstMs > 0 && p.low > 0 && p.low <= std::min(p.open, p.close) &&
               p.high >= std::max(p.open, p.close) && slot.volume > 0;
    }

    // Validate the final cardinality before mutating any published state.
    // The feed sends sorted, coalesced inclusive removals, then sorted upserts.
    bool accepts(std::span<const Slot> changes, std::span<const Range> removed) const {
        if (changes.size() > maxObservedBars) return false;
        size_t count = prices.size() + conflicts.size();
        std::optional<uint64_t> prior;
        for (auto range : removed) {
            const auto lo = range.first / ticks, hi = range.last / ticks;
            if (range.first > range.last || range.last > maxId || (prior && lo <= *prior)) return false;
            prior = hi;
            count -= std::distance(prices.lower_bound(lo), prices.upper_bound(hi));
            count -= std::distance(conflicts.lower_bound(lo), conflicts.upper_bound(hi));
        }
        prior.reset();
        auto erase = removed.begin();
        for (const auto& slot : changes) {
            if (!valid(slot) || (prior && slot.key <= *prior)) return false;
            prior = slot.key;
            while (erase != removed.end() && erase->last / ticks < slot.key) ++erase;
            const bool erased = erase != removed.end() && erase->first / ticks <= slot.key;
            if (erased || (!prices.contains(slot.key) && !conflicts.contains(slot.key))) ++count;
        }
        return count <= maxObservedBars;
    }

    void mark(uint64_t key) {
        const auto found = prices.find(key);
        const bool interrupted = found != prices.end() ? issueFor(found->second.ticks.state) != Issue::None
            : conflicts.contains(key) || (key && prices.contains(key - 1));
        if (interrupted) breaks.insert(key);
        else breaks.erase(key);
    }

    void evict(std::span<const Range> removed, Dirty& dirty) {
        if (removed.empty()) return;
        for (auto r : removed) {
            const auto lo = r.first / ticks, hi = r.last / ticks;
            dirty.include(lo, hi, step);
            prices.erase(prices.lower_bound(lo), prices.upper_bound(hi));
            conflicts.erase(conflicts.lower_bound(lo), conflicts.upper_bound(hi));
            breaks.erase(breaks.lower_bound(lo), breaks.upper_bound(hi));
            mark(lo);
            mark(hi + 1);
        }
        evictions.insert(evictions.end(), removed.begin(), removed.end());
        std::sort(evictions.begin(), evictions.end(), [](auto a, auto b) { return a.first < b.first; });
        size_t n = 0;
        for (const auto r : evictions) {
            if (n && r.first <= evictions[n - 1].last + 1)
                evictions[n - 1].last = std::max(evictions[n - 1].last, r.last);
            else evictions[n++] = r;
        }
        evictions.resize(n);
        constexpr auto limit = sentinel::marketdata::ExecutionRunStore::MaxRecords / 1000;
        if (n > limit) {
            dirty.include(evictions.front().first / ticks, evictions[n - limit - 1].last / ticks, step);
            evictions.erase(evictions.begin(), evictions.end() - limit);
        }
    }

    void replace(const Slot& slot, Dirty& dirty) {
        const auto key = slot.key;
        dirty.include(key, key, step);
        if (const auto& p = slot.prices) {
            conflicts.erase(key);
            CandleBar bar;
            bar.timeStartMs = qint64(key * step);
            bar.timeEndMs = bar.timeStartMs + step;
            bar.exchangeMs = p->firstMs;
            bar.open = double(p->open) / 100;
            bar.high = double(p->high) / 100;
            bar.low = double(p->low) / 100;
            bar.close = double(p->close) / 100;
            bar.volume = double(slot.volume) / 100'000'000;
            bar.isClosed = slot.complete();
            bar.ticks = {uint16_t(slot.observed), uint16_t(ticks), uint16_t(slot.conflicts),
                         uint16_t(p->firstId % ticks), slot.coverage, slot.firstPresent, slot.lastPresent};
            prices.insert_or_assign(key, bar);
        } else {
            prices.erase(key);
            conflicts.insert(key);
        }
        mark(key);
        mark(key + 1);
    }

    Issue issue(uint64_t key) const {
        if (const auto it = prices.find(key); it != prices.end()) return issueFor(it->second.ticks.state);
        if (conflicts.contains(key)) return Issue::Conflict;
        const uint64_t id = key * ticks;
        if ((window.loadingBefore && id + ticks - 1 < *window.loadingBefore) ||
            (window.loadingAfter && id > *window.loadingAfter)) return Issue::Loading;
        if (window.unknownBefore && id < *window.unknownBefore) return Issue::Unknown;
        for (const auto r : evictions)
            if (key >= r.first / ticks && key <= r.last / ticks) return Issue::Unavailable;
        if (!window.extent || key < window.extent->first / ticks) return Issue::Unknown;
        return key > window.extent->last / ticks ? Issue::Future : Issue::Missing;
    }

    Issue visible(uint64_t first, uint64_t last) const {
        if (!window.extent) return Issue::Unknown;
        const auto begin = std::max(first, window.extent->first / ticks);
        const auto end = std::min(last, window.extent->last / ticks);
        if (begin <= end) {
            if (const auto left = issue(begin); left != Issue::None && left != Issue::Unknown) return left;
            // A long untracked gap can cross the retained-history boundary.
            // Its left edge is unknown, but a later part may be provably missing.
            if (window.unknownBefore) {
                const auto edge = (*window.unknownBefore + ticks - 1) / ticks;
                if (begin < edge && edge <= end)
                    if (const auto problem = issue(edge); problem != Issue::None) return problem;
            }
            for (auto it = breaks.lower_bound(begin); it != breaks.end() && *it <= end; ++it)
                if (const auto problem = issue(*it); problem != Issue::Unknown) return problem;
        }
        // Unobserved past and right-side follow padding are not holes.
        if (first < begin) {
            for (const auto r : evictions)
                if (r.first / ticks < begin && r.first / ticks <= last && r.last / ticks >= first)
                    return issue(std::max(first, r.first / ticks));
        }
        return Issue::None;
    }

    void slice(qint64 start, qint64 end, size_t limit, std::vector<CandleBar>& out,
               bool& more, qint64& next) const {
        auto it = prices.lower_bound(start > 0 ? uint64_t((start - 1) / step) + 1 : 0);
        for (; it != prices.end() && it->second.timeStartMs < end; ++it) {
            if (out.size() == limit) {
                more = true;
                next = it->second.timeStartMs;
                break;
            }
            out.push_back(it->second);
        }
    }
};

struct CandleSeriesBuffer::VolumeSeries {
    VolumeMap map;
    VolumeWindow window;

    static CandleBar bar(int64_t slot, const VolumeMap::Group& g) {
        CandleBar out;
        out.timeStartMs = slot * VolumeMap::unit;
        out.timeEndMs = out.timeStartMs + VolumeMap::unit;
        out.exchangeMs = g.firstMs; // of the first execution in id order
        out.open = double(g.open) / 100;
        out.high = double(g.high) / 100;
        out.low = double(g.low) / 100;
        out.close = double(g.close) / 100;
        out.volume = double(g.satoshis) / 100'000'000;
        out.isClosed = g.state != sentinel::marketdata::VolumeGroupState::Forming;
        return out;
    }
    // Bars that start in [start, end) positions. A separator yields nothing.
    void slice(qint64 start, qint64 end, size_t limit, std::vector<CandleBar>& out, bool& more, qint64& next) const {
        const auto ceil = [](qint64 at) { return at <= 0 ? 0 : (at - 1) / VolumeMap::unit + 1; };
        map.each(ceil(start), ceil(end), [&](int64_t slot, const VolumeMap::Group& group) {
            if (more) return;
            if (out.size() < limit) return out.push_back(bar(slot, group));
            more = true;
            next = slot * VolumeMap::unit;
        });
    }
};

CandleSeriesBuffer::~CandleSeriesBuffer() = default;

// The step of the live series that has a price: trade IDs or 1 BTC slots.
qlonglong CandleSeriesBuffer::pricedTickStep() const {
    if (m_volume && m_volume->map.newest()) return VolumeMap::unit;
    return m_ticks && !m_ticks->prices.empty() ? m_ticks->step : 0;
}

bool CandleSeriesBuffer::updateVolume(VolumeWindow window, std::span<const VolumeMap::Delta> hours, bool reset,
                                      std::optional<uint64_t> anchor, VolumeMap::Outcome* outcome) {
    if (!reset && !m_volume) return false;
    const auto before = pricedTickStep();
    if (!m_volume) m_volume = std::make_unique<VolumeSeries>();
    const auto result = m_volume->map.apply(hours, reset, anchor);
    if (outcome) *outcome = result;
    m_volume->window = result.applied ? std::move(window) : VolumeWindow{};
    if (!result.applied) m_volume.reset();
    // Even a change of facts alone refreshes the readout under a still pointer.
    emit candlesDirty(instrument::liveBtcVolume, VolumeMap::unit, result.dirtyFrom * VolumeMap::unit,
                      result.dirtyTo * VolumeMap::unit);
    if (pricedTickStep() != before) emit pricedTickStepChanged();
    return result.applied;
}

void CandleSeriesBuffer::clearVolume() {
    if (!m_volume) return;
    const auto from = m_volume->map.firstSlot(), to = m_volume->map.endSlot();
    const auto before = pricedTickStep();
    m_volume.reset();
    emit candlesDirty(instrument::liveBtcVolume, VolumeMap::unit, from * VolumeMap::unit, to * VolumeMap::unit);
    if (pricedTickStep() != before) emit pricedTickStepChanged();
}

const CandleSeriesBuffer::VolumeMap* CandleSeriesBuffer::volumeMap() const {
    return m_volume ? &m_volume->map : nullptr;
}

const CandleSeriesBuffer::VolumeWindow* CandleSeriesBuffer::volumeWindow() const {
    return m_volume ? &m_volume->window : nullptr;
}

bool CandleSeriesBuffer::updateObservedTicks(int ticks, TickWindow window, std::span<const Slot> changed,
                                             std::span<const IdRange> evicted, bool reset) {
    if (!ChartInterval::liveSize(ticks) || (window.extent && (window.extent->first > window.extent->last ||
        window.extent->last > maxId))) return false;
    if (window.unknownBefore > maxId + 1 || window.loadingBefore > maxId || window.loadingAfter > maxId ||
        (window.loadingBefore && window.loadingAfter && window.loadingBefore > window.loadingAfter)) return false;
    if (!reset && (!m_ticks || m_ticks->ticks != uint64_t(ticks) ||
                   (!window.extent && m_ticks->window.extent))) return false;
    if (!changed.empty() && (!window.extent || changed.front().key < window.extent->first / ticks ||
                             changed.back().key > window.extent->last / ticks)) return false;
    const auto before = pricedTickStep();
    auto replacement = reset ? std::make_unique<TickSeries>(ticks) : nullptr;
    auto& series = reset ? *replacement : *m_ticks;
    if (!series.accepts(changed, evicted)) return false;
    Dirty dirty;
    if (reset && m_ticks) m_ticks->includeExtent(dirty);
    if (series.window.loadingBefore != window.loadingBefore || series.window.loadingAfter != window.loadingAfter ||
        series.window.unknownBefore != window.unknownBefore) series.includeExtent(dirty);
    series.window = std::move(window);
    series.evict(evicted, dirty);
    for (const auto& slot : changed) series.replace(slot, dirty);
    if (reset) m_ticks = std::move(replacement);
    if (!dirty.end) series.includeExtent(dirty);
    // Even an all-empty status change refreshes the readout under a stationary pointer.
    emit candlesDirty(instrument::liveBtc, series.step, dirty.end ? dirty.start : 0, dirty.end);
    if (pricedTickStep() != before) emit pricedTickStepChanged();
    return true;
}

void CandleSeriesBuffer::clearObservedTicks() {
    if (!m_ticks) return;
    Dirty dirty;
    m_ticks->includeExtent(dirty);
    const auto step = m_ticks->step;
    const auto before = pricedTickStep();
    m_ticks.reset();
    emit candlesDirty(instrument::liveBtc, step, dirty.end ? dirty.start : 0, dirty.end);
    if (before) emit pricedTickStepChanged();
}

const CandleSeriesBuffer::TickWindow* CandleSeriesBuffer::tickWindow(int64_t step) const {
    return m_ticks && step == m_ticks->step ? &m_ticks->window : nullptr;
}

CandleSeriesBuffer::TickIssue CandleSeriesBuffer::tickIssue(int64_t step, int64_t position) const {
    if (position < 0 || !tickWindow(step)) return TickIssue::Unknown;
    return m_ticks->issue(uint64_t(position / step));
}

CandleSeriesBuffer::TickIssue CandleSeriesBuffer::visibleTickIssue(int64_t step, int64_t start, int64_t end) const {
    if (!tickWindow(step) || end <= start || end <= 0) return TickIssue::None;
    return m_ticks->visible(uint64_t(std::max<int64_t>(0, start) / step), uint64_t((end - 1) / step));
}

std::optional<uint64_t> CandleSeriesBuffer::nearestObservedId(int64_t step, IdRange visible) const {
    if (!tickWindow(step) || visible.last < visible.first) return {};
    const auto mid = visible.first + (visible.last - visible.first) / 2;
    const auto& prices = m_ticks->prices;
    const auto after = prices.lower_bound(mid / m_ticks->ticks);
    std::optional<uint64_t> best;
    uint64_t distance = UINT64_MAX;
    const auto consider = [&](auto it) {
        const auto id = it->first * m_ticks->ticks + it->second.ticks.firstOffset;
        const auto d = id > mid ? id - mid : mid - id;
        if (id >= visible.first && id <= visible.last && d < distance) {
            best = id;
            distance = d;
        }
    };
    if (after != prices.begin()) consider(std::prev(after));
    if (after != prices.end()) {
        consider(after);
        if (std::next(after) != prices.end()) consider(std::next(after));
    }
    return best;
}

CandleSeriesBuffer::CandleSeriesBuffer(QObject* parent)
    : QObject(parent) {
}

size_t CandleSeriesBuffer::capacityFor(int64_t timeframeMs) {
    if (timeframeMs <= 1000) return 60000;
    if (timeframeMs <= 60000) return 20000;
    return 10000;
}

const CandleSeriesBuffer::CandleBar& CandleSeriesBuffer::getAt(const Series& series, size_t index) {
    return series.ring[(series.head + index) % series.capacity];
}

CandleSeriesBuffer::CandleBar& CandleSeriesBuffer::getAt(Series& series, size_t index) {
    return series.ring[(series.head + index) % series.capacity];
}

size_t CandleSeriesBuffer::lowerBound(const Series& series, qint64 timeStartMs) {
    size_t lo = 0;
    size_t hi = series.count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (getAt(series, mid).timeStartMs < timeStartMs) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

size_t CandleSeriesBuffer::upperBound(const Series& series, qint64 timeEndMs) {
    size_t lo = 0;
    size_t hi = series.count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (getAt(series, mid).timeStartMs <= timeEndMs) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

void CandleSeriesBuffer::applyUpdate(const QString& symbol,
                                     int64_t timeframeMs,
                                     const CandleBar& bar,
                                     int64_t seq,
                                     bool isClosed) {
    if (symbol.isEmpty() || timeframeMs <= 0 || instrument::liveSeries(symbol)) {
        return;
    }

    auto& series = seriesFor(symbol, timeframeMs);

    if (seq <= series.lastSeq) {
        sLog_Probe("candles.drop",
                   "stale seq symbol=" << symbol << " tfMs=" << timeframeMs
                   << " seq=" << seq << " lastSeq=" << series.lastSeq
                   << " barStartMs=" << bar.timeStartMs);
        return;
    }
    series.lastSeq = seq;

    CandleBar updated = bar;
    updated.isClosed = isClosed || bar.isClosed;
    updated.seq = seq;
    updated.historyRefreshable = false;

    bool updatedExisting = false;
    if (series.count > 0) {
        size_t idx = lowerBound(series, updated.timeStartMs);
        if (idx < series.count && getAt(series, idx).timeStartMs == updated.timeStartMs) {
            CandleBar& existing = getAt(series, idx);
            // A REST snapshot can be labelled closed after crossing a boundary
            // in flight. The first live update still takes ownership of it.
            if (!existing.isClosed || existing.seq == 0) {
                existing = updated;
            }
            updatedExisting = true;
        }
    }

    const bool olderThanNewest = series.count > 0 &&
        updated.timeStartMs < getAt(series, series.count - 1).timeStartMs;
    if (!updatedExisting && olderThanNewest) {
        // Rare late bar: keep the ring sorted so lowerBound stays valid.
        std::vector<CandleBar> bars = linearize(series);
        bars.insert(bars.begin() + static_cast<std::ptrdiff_t>(lowerBound(series, updated.timeStartMs)), updated);
        rebuild(series, std::move(bars));
    } else if (!updatedExisting) {
        if (series.count < series.capacity) {
            getAt(series, series.count) = updated;
            series.count++;
        } else {
            series.ring[series.head] = updated;
            series.head = (series.head + 1) % series.capacity;
            trimEvictedCoverage(series);
        }
    }
    series.coverage.extendLive(updated.timeStartMs, updated.timeEndMs);

    emit candlesDirty(symbol, timeframeMs, updated.timeStartMs, updated.timeEndMs);

    sLog_Probe("candles.buffer",
               "symbol=" << symbol << " tfMs=" << timeframeMs
               << " seq=" << seq << " barStartMs=" << updated.timeStartMs
               << " replaced=" << updatedExisting
               << " count=" << series.count
               << " oldestMs=" << getAt(series, 0).timeStartMs
               << " newestMs=" << getAt(series, series.count - 1).timeStartMs);
}

CandleSeriesBuffer::Series& CandleSeriesBuffer::seriesFor(const QString& symbol, int64_t timeframeMs) {
    auto& series = m_series[SeriesKey{symbol, timeframeMs}];
    if (series.capacity == 0) {
        series.capacity = capacityFor(timeframeMs);
        series.ring.resize(series.capacity);
    }
    return series;
}

std::vector<CandleSeriesBuffer::CandleBar> CandleSeriesBuffer::linearize(const Series& series) {
    std::vector<CandleBar> bars;
    bars.reserve(series.count + 1);
    for (size_t i = 0; i < series.count; ++i) {
        bars.push_back(getAt(series, i));
    }
    return bars;
}

void CandleSeriesBuffer::rebuild(Series& series, std::vector<CandleBar>&& sorted) {
    const bool evicts = sorted.size() > series.capacity;
    if (evicts) {
        sorted.erase(sorted.begin(), sorted.end() - static_cast<std::ptrdiff_t>(series.capacity));
    }
    std::copy(sorted.begin(), sorted.end(), series.ring.begin());
    series.head = 0;
    series.count = sorted.size();
    if (evicts) trimEvictedCoverage(series);
}

void CandleSeriesBuffer::trimEvictedCoverage(Series& series) {
    if (series.count > 0) series.coverage.trimBefore(getAt(series, 0).timeStartMs);
}

void CandleSeriesBuffer::limitBarlessCoverage(Series& series) {
    series.coverage.limitBarlessSpans([&series](const CandleCoverage::Span& span) {
        const size_t index = lowerBound(series, span.startMs);
        return index < series.count && getAt(series, index).timeStartMs < span.endMs;
    });
}

void CandleSeriesBuffer::applyHistory(const QString& symbol,
                                      int64_t timeframeMs,
                                      const std::vector<CandleBar>& history,
                                      qint64 coverStartMs,
                                      qint64 coverEndMs) {
    if (symbol.isEmpty() || timeframeMs <= 0 || instrument::liveSeries(symbol)) {
        return;
    }
    if (history.empty()) {
        if (coverEndMs <= coverStartMs) return;
        auto& series = seriesFor(symbol, timeframeMs);
        series.coverage.add(coverStartMs, coverEndMs);
        limitBarlessCoverage(series);
        emit candlesDirty(symbol, timeframeMs, coverStartMs, coverEndMs);
        return;
    }
    auto& series = seriesFor(symbol, timeframeMs);
    std::vector<CandleBar> page = history;
    for (auto& bar : page) {
        bar.seq = 0; // Only applyUpdate grants live ownership.
        bar.historyRefreshable = false;
    }
    page.erase(std::remove_if(page.begin(), page.end(), [](const CandleBar& bar) {
        return bar.timeStartMs <= 0;
    }), page.end());
    std::stable_sort(page.begin(), page.end(), [](const CandleBar& a, const CandleBar& b) {
        return a.timeStartMs < b.timeStartMs;
    });
    // Merge once rather than shifting the entire retained series per older bar.
    std::vector<CandleBar> merged;
    merged.reserve(series.count + page.size());
    size_t existing = 0;
    for (const auto& bar : page) {
        while (existing < series.count && getAt(series, existing).timeStartMs <= bar.timeStartMs)
            merged.push_back(getAt(series, existing++));
        if (!merged.empty() && merged.back().timeStartMs == bar.timeStartMs) {
            // History must never close or replace a live-owned bucket. A REST
            // response fetched before the boundary may be older than live even
            // when the server labels it final after the fetch completes.
            if (merged.back().seq == 0 &&
                (merged.back().historyRefreshable || (bar.isClosed && !merged.back().isClosed)))
                merged.back() = bar;
        } else {
            merged.push_back(bar);
        }
    }
    while (existing < series.count) merged.push_back(getAt(series, existing++));
    if (!page.empty()) series.coverage.add(page.front().timeStartMs, page.back().timeEndMs);
    series.coverage.add(coverStartMs, coverEndMs);
    rebuild(series, std::move(merged));
    limitBarlessCoverage(series);
    if (series.count == 0) {
        return;
    }
    const qint64 first = getAt(series, 0).timeStartMs;
    const qint64 last = getAt(series, series.count - 1).timeEndMs;
    emit candlesDirty(symbol, timeframeMs, std::min(first, coverStartMs > 0 ? coverStartMs : first),
                      std::max(last, coverEndMs));
    sLog_Probe("candles.buffer",
               "history symbol=" << symbol << " tfMs=" << timeframeMs
               << " merged=" << history.size() << " count=" << series.count
               << " oldestMs=" << first << " newestMs=" << getAt(series, series.count - 1).timeStartMs
               << " lastSeq=" << series.lastSeq);
}

// A reset revokes live ownership: bars that drew as live (the forming candle, the price
// line) no longer are, so it is announced like any other change of the series.
void CandleSeriesBuffer::resetSequences() {
    std::vector<SeriesKey> reset;
    for (auto& [key, series] : m_series) {
        resetOwnership(series);
        if (series.count > 0) reset.push_back(key);
    }
    for (const auto& key : reset) announceSeries(key);
}

void CandleSeriesBuffer::resetSeriesForSelection(const QString& symbol, int64_t timeframeMs) {
    const auto it = m_series.find(SeriesKey{symbol, timeframeMs});
    if (it == m_series.end()) return;
    resetOwnership(it->second);
    if (it->second.count > 0) announceSeries(it->first);
}

void CandleSeriesBuffer::announceSeries(const SeriesKey& key) {
    const auto it = m_series.find(key);
    if (it == m_series.end() || it->second.count == 0) return;
    const auto& series = it->second;
    emit candlesDirty(key.symbol, key.timeframeMs, getAt(series, 0).timeStartMs,
                      getAt(series, series.count - 1).timeEndMs);
}

bool CandleSeriesBuffer::extendObserved(const QString& symbol, int64_t ms, const std::vector<CandleBar>& bars) {
    if (symbol.isEmpty() || ms <= 0 || bars.empty() || instrument::liveSeries(symbol)) return false;
    auto& series = m_series[SeriesKey{symbol, ms}];
    // Only a linear snapshot grows: a live ring keeps its fixed capacity.
    if (series.head != 0 || series.count != series.ring.size()) return false;
    for (size_t i = 1; i < bars.size(); ++i)
        if (bars[i].timeStartMs <= bars[i - 1].timeStartMs) return false;
    const bool replaces = series.count > 0 && bars.front().timeStartMs == series.ring.back().timeStartMs;
    if (!replaces && series.count > 0 && bars.front().timeStartMs < series.ring.back().timeStartMs) return false;
    if (series.count + bars.size() - (replaces ? 1 : 0) > maxObservedBars) return false;
    if (replaces) series.ring.pop_back();
    series.ring.insert(series.ring.end(), bars.begin(), bars.end());
    series.capacity = series.count = series.ring.size();
    emit candlesDirty(symbol, ms, bars.front().timeStartMs, bars.back().timeEndMs);
    return true;
}

void CandleSeriesBuffer::endLiveCoverage(const QString& symbol, int64_t timeframeMs) {
    const auto it = m_series.find(SeriesKey{symbol, timeframeMs});
    if (it != m_series.end()) {
        it->second.coverage.closeLive();
        limitBarlessCoverage(it->second);
    }
}

void CandleSeriesBuffer::endLiveCoverage() {
    for (auto& [key, series] : m_series) {
        series.coverage.closeLive();
        limitBarlessCoverage(series);
    }
}

void CandleSeriesBuffer::openLiveCoverage(const QString& symbol, int64_t timeframeMs, qint64 liveFromMs) {
    if (symbol.isEmpty() || timeframeMs <= 0 || instrument::liveSeries(symbol)) return;
    seriesFor(symbol, timeframeMs).coverage.openLive(liveFromMs);
    emit candlesDirty(symbol, timeframeMs, liveFromMs, liveFromMs + timeframeMs);
}

const CandleCoverage* CandleSeriesBuffer::coverage(const QString& symbol, int64_t timeframeMs) const {
    const auto it = m_series.find(SeriesKey{symbol, timeframeMs});
    return it == m_series.end() ? nullptr : &it->second.coverage;
}

void CandleSeriesBuffer::resetOwnership(Series& series) {
    series.coverage.closeLive(); // a new stream starts its own live run
    limitBarlessCoverage(series);
    series.lastSeq = 0;
    for (size_t i = 0; i < series.count; ++i) {
        auto& bar = getAt(series, i);
        bar.seq = 0;
        bar.historyRefreshable = true;
    }
}

qint64 CandleSeriesBuffer::oldestTimeMs(const QString& symbol, int64_t timeframeMs) const {
    if (instrument::liveVolume(symbol))
        return m_volume && timeframeMs == VolumeMap::unit && m_volume->map.newest()
            ? m_volume->map.firstSlot() * VolumeMap::unit : 0;
    if (instrument::liveTicks(symbol))
        return tickWindow(timeframeMs) && !m_ticks->prices.empty() ? m_ticks->prices.begin()->second.timeStartMs : 0;
    const auto it = m_series.find(SeriesKey{symbol, timeframeMs});
    return it == m_series.end() || it->second.count == 0 ? 0 : getAt(it->second, 0).timeStartMs;
}

bool CandleSeriesBuffer::newestBar(const QString& symbol, int64_t timeframeMs, CandleBar& out) const {
    if (instrument::liveVolume(symbol)) {
        const auto* newest = m_volume && timeframeMs == VolumeMap::unit ? m_volume->map.newest() : nullptr;
        if (newest) out = VolumeSeries::bar(*m_volume->map.pricedEnd() - 1, *newest);
        return newest;
    }
    if (instrument::liveTicks(symbol)) {
        if (!tickWindow(timeframeMs) || m_ticks->prices.empty()) return false;
        out = m_ticks->prices.rbegin()->second;
        return true;
    }
    const auto it = m_series.find(SeriesKey{symbol, timeframeMs});
    if (it == m_series.end() || it->second.count == 0) return false;
    out = getAt(it->second, it->second.count - 1);
    return true;
}

// A live tick stream ends in an agreed trade (LiveExecutionFeed::Stream::Live), so the slot of
// the last ID closes at it even when an earlier trade of that slot is missing or disputed.
std::optional<double> CandleSeriesBuffer::liveClose(const QString& symbol, int64_t step) const {
    const auto live = [](const auto& window) { return window.stream == QLatin1String("live"); };
    if (instrument::liveVolume(symbol)) {
        const auto* group = m_volume && step == VolumeMap::unit && live(m_volume->window)
            ? m_volume->map.confirmedNewest() : nullptr;
        return group ? std::optional(double(group->close) / 100) : std::nullopt;
    }
    const auto* window = instrument::liveTicks(symbol) ? tickWindow(step) : nullptr;
    if (!window || !window->extent || !live(*window)) return std::nullopt;
    const auto newest = m_ticks->prices.find(window->extent->last / m_ticks->ticks);
    return newest == m_ticks->prices.end() ? std::nullopt : std::optional(newest->second.close);
}

bool CandleSeriesBuffer::historyCapacityReached(const QString& symbol, int64_t timeframeMs) const {
    const auto it = m_series.find(SeriesKey{symbol, timeframeMs});
    return it != m_series.end() && it->second.count == it->second.capacity;
}

bool CandleSeriesBuffer::getVisibleSlice(const QString& symbol,
                                         int64_t timeframeMs,
                                         qint64 timeStartMs,
                                         qint64 timeEndMs,
                                         std::vector<CandleBar>& out) const {
    out.clear();
    if (symbol.isEmpty() || timeframeMs <= 0 || timeEndMs <= timeStartMs) {
        return false;
    }

    const qint64 past = timeEndMs == INT64_MAX ? timeEndMs : timeEndMs + 1;
    if (instrument::liveVolume(symbol)) {
        if (!m_volume || timeframeMs != VolumeMap::unit) return false;
        bool more = false;
        qint64 next = 0;
        m_volume->slice(timeStartMs, past, maxObservedBars, out, more, next);
        return !out.empty();
    }
    if (instrument::liveTicks(symbol)) {
        if (!tickWindow(timeframeMs)) return false;
        bool more = false;
        qint64 next = 0;
        m_ticks->slice(timeStartMs, past, maxObservedBars, out, more, next);
        return !out.empty();
    }
    SeriesKey key{symbol, timeframeMs};
    auto it = m_series.find(key);
    if (it == m_series.end()) {
        return false;
    }

    const Series& series = it->second;
    if (series.count == 0) {
        return false;
    }

    size_t start = lowerBound(series, timeStartMs);
    size_t end = upperBound(series, timeEndMs);
    if (start >= end || start >= series.count) {
        return false;
    }

    const size_t count = std::min(end, series.count) - start;
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        out.push_back(getAt(series, start + i));
    }
    return !out.empty();
}

bool CandleSeriesBuffer::getBoundedSlice(const QString& symbol, int64_t timeframeMs,
                                         qint64 startMs, qint64 endMs, size_t limit,
                                         std::vector<CandleBar>& out, bool& hasMore,
                                         qint64& nextStartMs) const {
    out.clear();
    hasMore = false;
    nextStartMs = 0;
    if (symbol.isEmpty() || timeframeMs <= 0 || startMs >= endMs || limit == 0) return false;
    if (instrument::liveVolume(symbol)) {
        if (!m_volume || timeframeMs != VolumeMap::unit) return false;
        m_volume->slice(startMs, endMs, limit, out, hasMore, nextStartMs);
        return true;
    }
    if (instrument::liveTicks(symbol)) {
        if (!tickWindow(timeframeMs)) return false;
        m_ticks->slice(startMs, endMs, limit, out, hasMore, nextStartMs);
        return true;
    }
    const auto it = m_series.find(SeriesKey{symbol, timeframeMs});
    if (it == m_series.end()) return false;
    const Series& series = it->second;
    const size_t first = lowerBound(series, startMs);
    const size_t last = lowerBound(series, endMs); // API end is exclusive.
    if (first >= last) return true;
    const size_t available = last - first;
    const size_t count = std::min(available, limit);
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) out.push_back(getAt(series, first + i));
    hasMore = available > count;
    if (hasMore) nextStartMs = getAt(series, first + count).timeStartMs;
    return true;
}

CandleSeriesBuffer::MemoryApprox CandleSeriesBuffer::approxMemory() const {
    MemoryApprox out;
    for (const auto& [key, series] : m_series) {
        ++out.series;
        out.bars += series.count;
        out.ringSlots += series.ring.capacity();
        out.ringBytes += series.ring.capacity() * sizeof(CandleBar);
    }
    return out;
}
