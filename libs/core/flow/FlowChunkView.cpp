#include "FlowChunkView.hpp"
#include "heatmap/ChartSurface.hpp"
#include "FlowCompose.hpp"
#include "servermodel/Hmc2Store.hpp"
#include "SentinelLogging.hpp"
#include <algorithm>
namespace sentinel::flow {
namespace {
using Status = chunks::Status;
struct Parts {
    int64_t covered = 0, missingSealed = 0;
    bool partial = false, recorded = false, unrecorded = false;
    std::vector<FlowBar> bars;
};
// A confirmed not_modified can leave the immutable body's original epoch
// intact. Trust the entry's confirmation, never stale reads or row aliases.
FlowChunkCache::Body verifiedSummary(FlowChunkCache& cache, const protocol::chunks::Key& key,
                                     const protocol::chunks::Availability& a) {
    const auto held = cache.inspect(key);
    if (!held || held->hidden || held->stale || held->epoch != a.epoch(key) ||
        held->body->key != key || !a.contains(key)) return {};
    return held->body;
}

struct Sum {
    double value = 0, correction = 0;
    void add(double volume) {
        const auto increment = volume - correction;
        const auto next = value + increment;
        correction = (next - value) - increment;
        value = next;
    }
};

bool accumulateSlice(const chunks::FlowChunk& c, const VwapSlice& slice, Sum& base, Sum& quote) {
    const auto first = (slice.fromMs - c.key.startMs) / c.key.levelMs;
    const auto last = (slice.toMs - c.key.startMs) / c.key.levelMs;
    if (first < 0 || last > c.slotCount || last <= first) return false;
    // The decoder guarantees sorted, contiguous coverage. An absent bar
    // contributes zero only if its own slot is explicitly complete.
    auto covered = first;
    for (const auto& run : c.coverage) {
        if (run.toSlot <= first || run.fromSlot >= last) continue;
        if (run.fromSlot > covered || run.status != Status::Complete) return false;
        covered = run.toSlot;
    }
    if (covered < last) return false;
    auto bar = std::lower_bound(c.slot.begin(), c.slot.end(), first);
    for (; bar != c.slot.end() && *bar < last; ++bar) {
        const auto i = size_t(bar - c.slot.begin());
        const auto& grid = c.grids[c.grid.empty() ? 0 : c.grid[i]];
        base.add(double(c.baseVol[i]) / grid.baseScale);
        quote.add(double(c.quoteVol[i]) / grid.quoteScale);
    }
    return true;
}
Status coverage(const chunks::FlowChunk& chunk, int slot) {
    for (const auto& run : chunk.coverage)
        if (slot >= run.fromSlot && slot < run.toSlot) return run.status;
    return Status::Building;
}
void collect(std::map<int64_t, Parts>& parts, const chunks::FlowChunk& chunk,
             int64_t tf, int64_t from, int64_t to, bool rows) {
    const auto step = chunk.key.levelMs;
    for (int slot = 0; slot < chunk.slotCount; ++slot) {
        const auto time = chunk.key.startMs + slot * step;
        if (time + step <= from || time >= to) continue;
        auto& p = parts[time / tf * tf];
        p.covered += std::min(time + step, to) - std::max(time, from);
        const auto status = coverage(chunk, slot);
        p.partial |= status == Status::Partial;
        p.unrecorded |= status == Status::Unrecorded;
        p.recorded |= status != Status::Unrecorded;
    }
    for (size_t i = 0; i < chunk.bars; ++i) {
        const auto time = chunk.key.startMs + chunk.slot[i] * step;
        if (time + step <= from || time >= to) continue;
        const auto& g = chunk.grids[chunk.grid.empty() ? 0 : chunk.grid[i]];
        const auto rowStep = std::max<uint64_t>(1, chunk.key.priceStep);
        FlowBar bar;
        bar.startMs = time; bar.timeframeMs = step;
        bar.priceScale = g.priceScale; bar.baseScale = g.baseScale; bar.quoteScale = g.quoteScale;
        bar.nativeTick = double(g.rowTickUnits) * rowStep / g.priceScale;
        bar.open = double(chunk.open[i]) / g.priceScale; bar.high = double(chunk.high[i]) / g.priceScale;
        bar.low = double(chunk.low[i]) / g.priceScale; bar.close = double(chunk.close[i]) / g.priceScale;
        bar.lowRow = chunk.low[i] / g.rowTickUnits / int64_t(rowStep);
        bar.baseVolume = chunk.baseVol[i]; bar.quoteVolume = chunk.quoteVol[i];
        bar.buyVol = chunk.buyVol[i]; bar.sellVol = chunk.sellVol[i]; bar.delta = bar.buyVol - bar.sellVol;
        bar.count = chunk.count[i];
        if (rows && !chunk.rowBegin.empty()) {
            bar.rows.reserve(chunk.rowBegin[i + 1] - chunk.rowBegin[i]);
            for (auto r = chunk.rowBegin[i]; r < chunk.rowBegin[i + 1]; ++r) {
                const auto& row = chunk.row[r];
                bar.rows.push_back({chunk.offset[r], row.bidVol, row.askVol, row.bidCount, row.askCount});
                bar.maxRowVol = std::max(bar.maxRowVol, row.bidVol + row.askVol);
            }
        }
        parts[time / tf * tf].bars.push_back(std::move(bar));
    }
}
FlowViewBucket sealedBucket(Parts& parts, int64_t tf) {
    FlowViewBucket out;
    out.sealed = true;
    out.status = parts.partial || (parts.recorded && parts.unrecorded) ? Status::Partial :
        parts.unrecorded ? Status::Unrecorded : Status::Complete;
    if (!parts.bars.empty()) {
        std::sort(parts.bars.begin(), parts.bars.end(), [](const auto& a, const auto& b) { return a.startMs < b.startMs; });
        // The planner can mix stored levels within a target bucket. Their
        // disjoint aggregates compose identically on the finest constituent grid.
        int64_t finest = tf;
        for (const auto& bar : parts.bars) finest = std::min(finest, bar.timeframeMs);
        for (auto& bar : parts.bars) bar.timeframeMs = finest;
        out.value = FlowViewBar{composeFlowBars(parts.bars, tf), 0, out.status == Status::Complete, true};
    }
    return out;
}
}
FlowChunkWant paddedFlowView(FlowChunkWant want) {
    const auto tf = want.timeframeMs;
    if (tf < 1000 || want.fromMs < 0 || want.toMs <= want.fromMs || want.toMs > INT64_MAX - tf) return want;
    const auto to = (want.toMs - 1) / tf * tf + tf;
    const auto count = (to - want.fromMs / tf * tf) / tf;
    const auto pad = std::min(count, std::max<int64_t>(0, (heatmap::kMaxChartSurfaceBars - count) / 2)) * tf;
    want.fromMs = std::max<int64_t>(tf >= 60000 ? recording::kHmc2MinMs : 0, want.fromMs / tf * tf - pad);
    want.toMs = to + std::min(pad, (INT64_MAX - tf - to) / tf * tf);
    want.fromMs = std::max(want.fromMs, want.toMs - int64_t(heatmap::kMaxChartSurfaceBars) * tf);
    return want;
}
void FlowChunkView::resetLive() { live_.clear(); prefix_ = {}; clearVwap(); }

void FlowChunkView::prepareVwap(FlowChunkCache& cache, const FlowChunkWant& want,
                                const protocol::chunks::Availability& availability) {
    const auto channel = availability.channels.find(want.channel);
    if (channel == availability.channels.end() || availability.instrument != want.instrument || !validWant(want)) {
        clearVwap();
        return;
    }
    const auto generation = cache.generation();
    if (vwap_ && vwap_->generation == generation && vwap_->want == want &&
        vwap_->availability == channel->second) return;
    auto& state = vwap_.emplace();
    state.want = want;
    state.generation = generation;
    state.availability = channel->second;
    auto plan = planVwapHistory(want, availability);
    state.detail = std::move(plan.detail);
    for (const auto anchor : want.vwapAnchors) {
        auto& prefix = state.prefixes[anchor];
        if (anchor <= plan.limitedThroughMs) prefix.state = VwapPrefix::State::Limited;
    }
    auto slice = plan.slices.begin();
    auto end = want.fromMs;
    Sum base, quote;
    for (auto it = want.vwapAnchors.rbegin(); it != want.vwapAnchors.rend(); ++it) {
        if (*it <= plan.limitedThroughMs) break;
        const auto previous = end;
        while (end > *it) {
            if (slice == plan.slices.end() || slice->toMs != end || slice->fromMs < *it) return;
            const auto body = verifiedSummary(cache, slice->key, availability);
            if (!body || !accumulateSlice(*body, *slice, base, quote)) return;
            end = slice->fromMs;
            ++slice;
        }
        // Replay minutes may have moved out of the detailed window as
        // their hour sealed. A later fence must not revive those previews.
        auto live = live_.lower_bound(end);
        while (live != live_.end() && live->first < previous) {
            retired_[live->first] = live->first + want.timeframeMs;
            live = live_.erase(live);
        }
        state.prefixes[*it] = {VwapPrefix::State::Complete, want.fromMs, base.value, quote.value};
    }
}
void FlowChunkView::retention(int64_t from) {
    if (from > liveFromMs_ && prefix_.through > liveFromMs_) prefix_ = {};
    liveFromMs_ = std::max(liveFromMs_, from);
    std::erase_if(live_, [&](const auto& p) {
        return p.second.value && p.first + p.second.value->bar.timeframeMs <= liveFromMs_;
    });
    std::erase_if(retired_, [&](const auto& p) { return p.second <= liveFromMs_; });
}
void FlowChunkView::live(FlowViewBar incoming, Status status) {
    const auto start = incoming.bar.startMs, end = start + incoming.bar.timeframeMs;
    if (end <= liveFromMs_ || retired_.contains(start)) return;
    const auto held = live_.find(start);
    if (held != live_.end() && held->second.value) {
        const auto& old = *held->second.value;
        if (olderFlowUpdate(incoming, old, incoming.historyOnly)) return;
        if (incoming.historyOnly) incoming.forming = old.forming;
    }
    if (start < prefix_.through) prefix_ = {};
    live_[start] = {status, std::move(incoming)};
    // One-second flow is RAM only; a quiet source still has a hard bucket cap.
    while (live_.size() > 1802) live_.erase(live_.begin());
}
FlowViewSnapshot FlowChunkView::compose(FlowChunkCache& cache, const FlowChunkWant& want,
                                      const protocol::chunks::Availability& availability, int64_t anchor) {
    FlowViewSnapshot out;
    const auto tf = want.timeframeMs;
    if (tf < 1000 || tf > heatmap::kDayMs || want.fromMs < 0 ||
        want.toMs > INT64_MAX - tf || want.toMs <= want.fromMs ||
        (anchor >= 0 && want.fromMs - anchor > 32 * heatmap::kDayMs)) return out;
    const auto to = (want.toMs - 1) / tf * tf + tf;
    const auto from = std::max(want.fromMs / tf * tf, to - int64_t(heatmap::kMaxChartSurfaceBars) * tf);
    auto scanFrom = anchor >= 0 ? std::min(from, (anchor + tf - 1) / tf * tf) : from;
    // This compositor has no second chunks. The separate one-second history
    // adapter owns journal replay; here only the live RAM window is available.
    if (tf == 1000 && !live_.empty()) scanFrom = std::max(scanFrom, std::min(from, live_.begin()->first));
    const auto generation = cache.generation();
    const auto channel = availability.channels.find(want.channel);
    const auto unrecorded = tf >= heatmap::kMinuteMs && availability.instrument == want.instrument &&
        channel != availability.channels.end() ? channel->second.unrecordedBeforeMs : std::nullopt;
    const bool reuse = anchor >= 0 && prefix_.instrument == want.instrument && prefix_.anchor == anchor &&
        prefix_.tf == tf && prefix_.generation == generation && prefix_.through >= anchor && prefix_.through <= from &&
        prefix_.unrecordedBeforeMs == unrecorded && prefix_.channel == want.channel;
    out.anchorMs = anchor; out.prefixThroughMs = from; out.loadedFromMs = reuse ? prefix_.loaded : scanFrom;
    out.prefixDelta = reuse ? prefix_.delta : 0; out.prefixComplete = !reuse || prefix_.complete;
    if (reuse) scanFrom = prefix_.through;
    auto scan = want; scan.fromMs = scanFrom; scan.toMs = to;
    std::map<int64_t, Parts> parts;
    const auto recordedFrom = std::max(scanFrom, unrecorded.value_or(scanFrom));
    if (!want.vwapAnchors.empty()) {
        prepareVwap(cache, want, availability);
        if (vwap_) {
            out.vwapPrefixes = vwap_->prefixes;
            for (const auto& item : vwap_->detail) {
                if (const auto body = verifiedSummary(cache, item.key, availability)) {
                    collect(parts, *body, tf, recordedFrom, to, false);
                } else {
                    // A stale or outstanding sealed key cannot be replaced by
                    // an earlier live value. Mixed unsealed buckets stay live.
                    const auto lo = std::max(recordedFrom, item.key.startMs);
                    const auto hi = std::min(to, item.key.startMs + heatmap::chunkSpanMs(item.key.levelMs));
                    for (auto t = lo / tf * tf; t < hi; t += tf)
                        parts[t].missingSealed += std::min(hi, t + tf) - std::max(t, lo);
                }
            }
        }
    } else {
        for (const auto& item : planFlowChunks(scan, availability, flowChunkEstimate, 0,
                 [&](const auto& key) { return bool(cache.read(key)); })) {
            if (auto body = cache.read(item.key)) collect(parts, *body, tf, recordedFrom, to, want.channel == "flow.rows");
        }
    }
    // Only the verified prefix supplies negative coverage. An absent sealed
    // hour after it remains Building, including newest-first recovery holes.
    for (auto time = scanFrom; time < to; time += tf) {
        FlowViewBucket bucket;
        if (unrecorded && time >= recording::kHmc2MinMs && time < *unrecorded) {
            auto& p = parts[time];
            p.covered += std::min(tf, *unrecorded - time);
            p.unrecorded = true;
        }
        const auto p = parts.find(time);
        if (p != parts.end() && p->second.covered == tf) {
            try { bucket = sealedBucket(p->second, tf); }
            catch (const std::exception& e) {
                static sentinel::log_throttle::Site warning;
                uint32_t suppressed = 0;
                if (warning.admit(5000, sentinel::log_throttle::nowMs(), suppressed))
                    sLog_Warning("Flow composition rejected instrument=" << QString::fromStdString(want.instrument)
                                 << " bucket=" << time << " reason=" << e.what());
            }
            live_.erase(time);
            if (time + tf > liveFromMs_) retired_[time] = time + tf;
        } else if (const auto live = live_.find(time); live != live_.end() && !retired_.contains(time) &&
                   (want.vwapAnchors.empty() || p == parts.end() || p->second.covered + p->second.missingSealed < tf)) {
            bucket = live->second;
        }
        if (time < from) {
            out.prefixComplete &= bucket.status == Status::Complete || bucket.status == Status::Unrecorded;
            if (bucket.status == Status::Building) out.loadedFromMs = time + tf;
            if (bucket.value && bucket.value->bar.baseScale > 0)
                out.prefixDelta += double(bucket.value->bar.delta) / bucket.value->bar.baseScale;
        } else out.buckets.emplace(time, std::move(bucket));
    }
    if (anchor >= 0) prefix_ = {want.instrument, anchor, tf, from, out.loadedFromMs,
                                generation, out.prefixDelta, out.prefixComplete, unrecorded, want.channel};
    return out;
}
}
