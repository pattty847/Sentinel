/*
Sentinel — CandleSeriesBuffer
*/
#include "CandleSeriesBuffer.hpp"
#include "SentinelLogging.hpp"

#include <algorithm>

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
    if (symbol.isEmpty() || timeframeMs <= 0) {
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
    if (symbol.isEmpty() || timeframeMs <= 0) {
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
    if (symbol.isEmpty() || ms <= 0 || bars.empty()) return false;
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
    if (symbol.isEmpty() || timeframeMs <= 0) return;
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
    const auto it = m_series.find(SeriesKey{symbol, timeframeMs});
    return it == m_series.end() || it->second.count == 0 ? 0 : getAt(it->second, 0).timeStartMs;
}

bool CandleSeriesBuffer::newestBar(const QString& symbol, int64_t timeframeMs, CandleBar& out) const {
    const auto it = m_series.find(SeriesKey{symbol, timeframeMs});
    if (it == m_series.end() || it->second.count == 0) return false;
    out = getAt(it->second, it->second.count - 1);
    return true;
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
