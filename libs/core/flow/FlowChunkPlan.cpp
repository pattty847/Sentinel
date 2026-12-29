#include "FlowChunkPlan.hpp"
#include "heatmap/ChartSurface.hpp"
#include "servermodel/Hmc2Store.hpp"
#include <algorithm>
#include <set>
#include <tuple>
namespace sentinel::flow {
namespace w = protocol::chunks;
static std::vector<PlannedFlowChunk> planDetail(const FlowChunkWant&, const w::Availability&,
    const std::function<size_t(const w::Key&)>&, size_t, const std::function<bool(const w::Key&)>&,
    bool* vwapLimit);
bool validWant(const FlowChunkWant& v) {
    if (!v.vwapAnchors.empty() && (v.channel != "flow.summary" || v.padding ||
        v.vwapAnchors.size() > kMaxVwapAnchors || v.timeframeMs <= 0 ||
        v.fromMs % v.timeframeMs || v.toMs % v.timeframeMs ||
        !std::is_sorted(v.vwapAnchors.begin(), v.vwapAnchors.end()) ||
        std::adjacent_find(v.vwapAnchors.begin(), v.vwapAnchors.end()) != v.vwapAnchors.end() ||
        std::any_of(v.vwapAnchors.begin(), v.vwapAnchors.end(), [&](auto t) {
            return t < 0 || t >= v.fromMs || t % v.timeframeMs;
        }))) return false;
    if (v.hours && (v.timeframeMs != heatmap::kMinuteMs || v.channel != "flow.rows" || v.padding ||
        !std::is_sorted(v.hours->begin(), v.hours->end()) ||
        std::adjacent_find(v.hours->begin(), v.hours->end()) != v.hours->end() ||
        std::any_of(v.hours->begin(), v.hours->end(), [&](auto t) {
            return t < recording::kHmc2MinMs || t > recording::kHmc2EndMs - heatmap::kHourMs ||
                t % heatmap::kHourMs || t + heatmap::kHourMs <= v.fromMs || t >= v.toMs;
        }))) return false;
    return w::validInstrument(v.instrument) && (v.channel == "flow.rows" || v.channel == "flow.summary") &&
        v.timeframeMs >= heatmap::kMinuteMs && v.timeframeMs <= heatmap::kDayMs &&
        v.timeframeMs % heatmap::kMinuteMs == 0 && heatmap::kDayMs % v.timeframeMs == 0 &&
        v.fromMs >= recording::kHmc2MinMs && v.toMs <= recording::kHmc2EndMs && v.fromMs < v.toMs;
}

int64_t vwapDetailFrom(const FlowChunkWant& v, const w::Availability& a) {
    // A want can precede the first snapshot. The fetcher will replan it
    // immediately on arrival, before the controller can adjust live demand.
    if (v.vwapAnchors.empty() || !validWant(v) || a.instrument != v.instrument ||
        !a.channels.contains(v.channel) || a.liveFromMs >= v.fromMs) return v.fromMs;
    // Live owns whole chart buckets touching unsealed hours. Include that
    // short tail in ordinary composition even when zoomed inside this hour.
    // Retention begins six hours before the watermark hour (plus its lag).
    const auto begin = std::max(a.liveFromMs, v.fromMs - 8 * heatmap::kHourMs);
    for (auto t = heatmap::chunkStartOf(heatmap::kMinuteMs, begin); t < v.fromMs; t += heatmap::kHourMs) {
        if (a.contains({v.instrument, v.channel, heatmap::kMinuteMs, 0, t}) ||
            a.contains({v.instrument, v.channel, heatmap::kHourMs, 0, heatmap::chunkStartOf(heatmap::kHourMs, t)}) ||
            a.contains({v.instrument, v.channel, heatmap::kDayMs, 0, heatmap::chunkStartOf(heatmap::kDayMs, t)})) continue;
        const auto floor = v.toMs - int64_t(heatmap::kMaxChartSurfaceBars) * v.timeframeMs;
        return std::max({recording::kHmc2MinMs, floor, t / v.timeframeMs * v.timeframeMs});
    }
    return v.fromMs;
}

VwapPlan planVwapHistory(const FlowChunkWant& v, const w::Availability& a) {
    VwapPlan out;
    if (v.vwapAnchors.empty() || !validWant(v) || a.instrument != v.instrument) return out;
    const auto channel = a.channels.find(v.channel);
    if (channel == a.channels.end()) return out;
    const auto boundary = channel->second.unrecordedBeforeMs.value_or(recording::kHmc2MinMs);
    bool limited = false;
    out.detail = planDetail(v, a, flowChunkEstimate, 0, {}, &limited);
    if (limited) {
        out.limitedThroughMs = v.fromMs;
        return out;
    }
    std::set<w::Key> keys;
    for (const auto& item : out.detail) keys.insert(item.key);
    auto end = v.fromMs;
    // Walk one chunk at a time, not one chart bucket. A partial day or
    // hour needs finer slots only at an edge or where a seal is missing.
    for (auto it = v.vwapAnchors.rbegin(); it != v.vwapAnchors.rend(); ++it) {
        const auto anchor = *it;
        if (anchor < boundary) break;
        const auto accepted = out.slices.size();
        while (anchor < end) {
            const auto previous = end;
            for (const auto step : {heatmap::kDayMs, heatmap::kHourMs, heatmap::kMinuteMs}) {
                if (end % step || end - anchor < step) continue;
                w::Key key{v.instrument, v.channel, step, 0, heatmap::chunkStartOf(step, end - 1)};
                if (!a.contains(key)) continue;
                if (keys.size() == kMaxVwapHistoryKeys && !keys.contains(key)) {
                    out.limitedThroughMs = anchor;
                    break;
                }
                keys.insert(key);
                end = std::max(key.startMs, (anchor + step - 1) / step * step);
                out.slices.push_back({std::move(key), end, previous});
                break;
            }
            if (end == previous) {
                // No earlier anchor can cross this gap or fit the budget.
                // Do not fetch a partial suffix that cannot serve any line.
                out.slices.resize(accepted);
                return out;
            }
        }
    }
    return out;
}
size_t flowChunkEstimate(const w::Key& key) {
    // Decoded summary: 75 bytes/bar plus grids/coverage. Rows use section 6's
    // 63 KB minute hour, and section 12's measured coarse payloads expanded to
    // fixed-width fields (roughly 3x). Warm keys use their allocation instead.
    if (key.channel == "flow.summary") return size_t(heatmap::chunkSpanMs(key.levelMs) / key.levelMs) * 75 + 1024;
    if (key.levelMs == heatmap::kMinuteMs) return 64ull << 10;
    if (key.levelMs == heatmap::kHourMs) return 320ull << 10;
    return 1280ull << 10;
}
std::vector<PlannedFlowChunk> planFlowChunks(const FlowChunkWant& v, const w::Availability& a,
    const std::function<size_t(const w::Key&)>& estimate, size_t budget,
    const std::function<bool(const w::Key&)>& usable) {
    if (v.vwapAnchors.empty()) return planDetail(v, a, estimate, budget, usable, nullptr);
    auto plan = planVwapHistory(v, a);
    std::set<w::Key> keys;
    for (const auto& item : plan.detail) keys.insert(item.key);
    for (const auto& part : plan.slices) {
        if (keys.insert(part.key).second)
            plan.detail.push_back({part.key, 1, uint64_t(recording::kHmc2EndMs - part.key.startMs)});
    }
    return std::move(plan.detail);
}
static std::vector<PlannedFlowChunk> planDetail(const FlowChunkWant& v, const w::Availability& a,
    const std::function<size_t(const w::Key&)>& estimate, size_t budget,
    const std::function<bool(const w::Key&)>& usable, bool* vwapLimit) {
    std::vector<PlannedFlowChunk> out;
    if (!validWant(v) || a.instrument != v.instrument || !a.channels.contains(v.channel)) return out;
    const auto boundary = a.channels.at(v.channel).unrecordedBeforeMs.value_or(recording::kHmc2MinMs);
    if (v.hours) {
        for (auto t : *v.hours) {
            if (t + heatmap::kHourMs <= boundary) continue;
            w::Key key{v.instrument, v.channel, heatmap::kMinuteMs, 1, t};
            if (a.contains(key) && (!usable || usable(key)))
                out.push_back({key, v.background ? 3 : 0, uint64_t(recording::kHmc2EndMs - t)});
        }
        std::reverse(out.begin(), out.end());
        return out;
    }
    const auto width = v.toMs - v.fromMs;
    const auto lo = std::max(boundary, v.fromMs - (budget ? width * (v.pan < 0 ? 4 : 2) : 0));
    const auto hi = std::min(recording::kHmc2EndMs, v.toMs + (budget ? width * (v.pan > 0 ? 4 : 2) : 0));
    if (lo >= hi) return out;
    std::vector<w::Run> remaining{{lo, hi}};
    auto levels = a.channels.at(v.channel).levels;
    std::sort(levels.begin(), levels.end(), [](const auto& x, const auto& y) { return x.levelMs > y.levelMs; });
    for (const auto& level : levels) {
        if (v.timeframeMs % level.levelMs) continue;
        std::vector<w::Run> next;
        for (const auto interval : remaining) {
            auto cursor = interval.fromMs;
            for (const auto& run : level.sealed) {
                const auto from = std::max(interval.fromMs, run.fromMs), to = std::min(interval.toMs, run.toMs);
                if (from >= to) continue;
                const auto first = heatmap::chunkStartOf(level.levelMs, from);
                const auto end = heatmap::chunkStartOf(level.levelMs, to - 1) + level.chunkSpanMs;
                if (cursor < first) next.push_back({cursor, first});
                for (auto start = first; start < end; start += level.chunkSpanMs) {
                    if (vwapLimit && out.size() == kMaxVwapHistoryKeys) {
                        *vwapLimit = true;
                        return {};
                    }
                    const w::Key key{v.instrument, v.channel, level.levelMs, v.channel == "flow.rows" ? 1u : 0u, start};
                    if (usable && !usable(key)) {
                        next.push_back({std::max(interval.fromMs, start), std::min(interval.toMs, start + level.chunkSpanMs)});
                        continue;
                    }
                    const bool visible = start < v.toMs && start + level.chunkSpanMs > v.fromMs;
                    const bool right = start >= v.toMs;
                    const auto distance = right ? uint64_t(start - v.toMs) : uint64_t(std::max<int64_t>(0, v.fromMs - start - level.chunkSpanMs));
                    out.push_back({key,
                        visible ? 0 : ((right == (v.pan > 0)) ? 1 : 2), visible ? uint64_t(recording::kHmc2EndMs - start) : distance});
                }
                cursor = std::max(cursor, end);
            }
            if (cursor < interval.toMs) next.push_back({cursor, interval.toMs});
        }
        remaining = std::move(next);
    }
    std::sort(out.begin(), out.end(), [](const auto& x, const auto& y) {
        return std::tie(x.tier, x.order, x.key) < std::tie(y.tier, y.order, y.key);
    });
    size_t bytes = 0;
    bool paddingStopped = false;
    std::erase_if(out, [&](const auto& item) {
        if (!item.tier) return false;
        if (paddingStopped) return true;
        const auto n = std::max<size_t>(1, estimate(item.key));
        if (n > budget - bytes) { paddingStopped = true; return true; }
        bytes += n; return false;
    });
    if (v.background) for (auto& item : out) item.tier += 3;
    return out;
}
}
