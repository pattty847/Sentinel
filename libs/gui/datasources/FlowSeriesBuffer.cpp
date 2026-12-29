#include "FlowSeriesBuffer.hpp"
#include <algorithm>
using Source = SentinelStreamClient::FlowSource;
using Status = SentinelStreamClient::FlowStatus;

void FlowSeriesBuffer::apply(const Batch& batch, int64_t, int64_t from, int64_t to) {
    if (batch.replayReady || batch.timeframeMs <= 0) return;
    if (!m_symbol.isEmpty() && batch.symbol != m_symbol) clear();
    m_symbol = batch.symbol;
    auto& s = m_series[batch.timeframeMs];
    // Live delivers one envelope. FHE1 delivers ordered bars and ranges,
    // including ranges with no trade. Consume each bar and its own coverage
    // together so a rejected replay cannot damage the winning live update.
    const auto cover = [&](Range range) {
        range.fromMs = std::max(range.fromMs, from); range.toMs = std::min(range.toMs, to);
        if (range.fromMs < range.toMs) s.coverage[range.fromMs] = range;
    };
    auto range = batch.ranges.begin();
    for (const auto& in : batch.bars) {
        const auto time = in.bar.startMs;
        while (range != batch.ranges.end() && range->fromMs < time) cover(*range++);
        const auto* evidence = range != batch.ranges.end() && range->fromMs == time ? &*range++ : nullptr;
        if (time < from || time >= to) {
            if (evidence) cover(*evidence);
            continue;
        }
        const bool historyOnly = in.historyOnly || (batch.secondHistory && in.source == Source::Live);
        const auto held = s.bars.find(time);
        bool forming = in.forming;
        if (held != s.bars.end()) {
            const auto& old = held->second;
            if (old.source == Source::Store && in.source == Source::Live) continue;
            if (old.source == in.source && sentinel::flow::olderFlowUpdate(in, old, historyOnly)) continue;
            // A newer RAM correction can change the totals, but FHE1 carries
            // no closed flag. Keep a known pending close pending.
            if (historyOnly) forming = old.forming;
        }
        auto& record = s.bars[time];
        record = in;
        record.historyOnly = historyOnly;
        record.forming = forming;
        if (evidence) cover(*evidence);
        else s.coverage[time] = {time, time + batch.timeframeMs, in.complete ? Status::Complete : Status::Live};
    }
    for (; range != batch.ranges.end(); ++range) cover(*range);
    while (s.bars.size() > kMaxBuckets) s.bars.erase(s.bars.begin());
    while (s.coverage.size() > kMaxBuckets) s.coverage.erase(s.coverage.begin());
}
const FlowSeriesBuffer::Series* FlowSeriesBuffer::series(int64_t tf) const {
    const auto it = m_series.find(tf);
    return it == m_series.end() ? nullptr : &it->second;
}
void FlowSeriesBuffer::setCoverage(const QString& symbol, int64_t tf, const Range& range) {
    if (!m_symbol.isEmpty() && symbol != m_symbol) clear();
    m_symbol = symbol;
    auto& coverage = m_series[tf].coverage;
    coverage[range.fromMs] = range;
    while (coverage.size() > kMaxBuckets) coverage.erase(coverage.begin());
}
void FlowSeriesBuffer::retain(int64_t tf, int64_t from, int64_t to) {
    const auto it = m_series.find(tf); if (it == m_series.end()) return;
    std::erase_if(it->second.bars, [&](const auto& p) { return p.first < from || p.first >= to; });
    std::erase_if(it->second.coverage, [&](const auto& p) { return p.second.toMs <= from || p.second.fromMs >= to; });
    for (auto& [time, range] : it->second.coverage) {
        range.fromMs = std::max(range.fromMs, from); range.toMs = std::min(range.toMs, to);
    }
}
void FlowSeriesBuffer::clear() { m_symbol.clear(); m_series.clear(); }
size_t FlowSeriesBuffer::approxBarBytes(const Record& record) {
    return sizeof(std::pair<const int64_t, Record>) + kMapNodeOverheadBytes +
        record.bar.rows.capacity() * sizeof(sentinel::flow::Row) +
        record.bar.notable.capacity() * sizeof(sentinel::flow::Notable);
}
FlowSeriesBuffer::MemoryApprox FlowSeriesBuffer::approxMemory() const {
    MemoryApprox out;
    constexpr size_t node = kMapNodeOverheadBytes;
    for (const auto& [tf, s] : m_series) {
        ++out.series;
        out.bars += s.bars.size();
        out.coverageRanges += s.coverage.size();
        out.nodeBytes += s.bars.size() * (sizeof(decltype(s.bars)::value_type) + node) +
            s.coverage.size() * (sizeof(decltype(s.coverage)::value_type) + node) +
            s.vwapPrefixes.size() * (sizeof(decltype(s.vwapPrefixes)::value_type) + node);
        for (const auto& [start, record] : s.bars) {
            out.rows += record.bar.rows.size();
            out.rowBytes += record.bar.rows.capacity() * sizeof(sentinel::flow::Row);
            out.notableBytes += record.bar.notable.capacity() * sizeof(sentinel::flow::Notable);
        }
        if (!s.coverage.empty()) {
            const auto from = s.coverage.begin()->second.fromMs, to = s.coverage.rbegin()->second.toMs;
            out.coveredFromMs = out.coveredFromMs ? std::min(out.coveredFromMs, from) : from;
            out.coveredToMs = std::max(out.coveredToMs, to);
        }
    }
    return out;
}

void FlowSeriesBuffer::replace(const QString& symbol, int64_t tf, sentinel::flow::FlowViewSnapshot snapshot) {
    clear(); m_symbol = symbol;
    auto& s = m_series[tf];
    s.anchorMs = snapshot.anchorMs; s.prefixThroughMs = snapshot.prefixThroughMs;
    s.loadedFromMs = snapshot.loadedFromMs; s.prefixDelta = snapshot.prefixDelta;
    s.vwapPrefixes = std::move(snapshot.vwapPrefixes);
    for (auto& [time, bucket] : snapshot.buckets) {
        using S = sentinel::flow::chunks::Status;
        const auto status = bucket.status == S::Complete ? Status::Complete :
            bucket.status == S::Partial ? Status::Partial : bucket.status == S::Unrecorded ? Status::Unrecorded : Status::Building;
        auto& range = s.coverage.emplace_hint(s.coverage.end(), time, Range{time, time + tf, status})->second;
        range.sealed = bucket.sealed;
        if (bucket.value && bucket.value->bar.count) {
            auto& v = *bucket.value;
            s.bars.emplace_hint(s.bars.end(), time, Record{std::move(v.bar), v.revision, v.complete,
                                v.sealed ? Source::Store : Source::Live, v.forming, v.historyOnly});
        } else if (bucket.value && status == Status::Complete) {
            const auto& v = *bucket.value;
            // An open, withdrawn or contradictory zero-count record cannot prove quiet.
            if (!v.complete || v.bar.startMs != time || v.bar.timeframeMs != tf || v.bar.priceScale <= 0 ||
                v.bar.baseScale <= 0 || v.bar.quoteScale <= 0 || v.bar.baseVolume || v.bar.quoteVolume)
                range.status = Status::Partial;
            else if (v.forming || v.historyOnly) range.status = Status::Live;
        }
    }
}
