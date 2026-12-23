#include "FlowHistoryPage.hpp"
#include "flow/FlowCodec.hpp"
#include "flow/FlowCompose.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>
#include <utility>

namespace flow_history {
void append32(std::string& out, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) out.push_back(char(value >> (8 * i)));
}
// FHE1: magic, LE u32 JSON length, UTF-8 header, length-prefixed FLB1 records.
std::string envelope(Json header, const std::vector<std::vector<uint8_t>>& bars) {
    std::string body;
    for (const auto& bytes : bars) {
        if (body.size() + bytes.size() + 4 > MaxFrameBytes)
            throw std::runtime_error("flow history frame exceeds 15 MiB cap; reduce limit");
        append32(body, uint32_t(bytes.size()));
        body.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    const auto json = header.dump();
    if (body.size() + json.size() + 8 > MaxFrameBytes)
        throw std::runtime_error("flow history frame exceeds 15 MiB cap; reduce limit");
    std::string out = protocol::SentinelProtocol::kFlowHistoryMagic;
    append32(out, uint32_t(json.size()));
    return out + json + body;
}
Json header(const Request& q) {
    return {{"type", "flow_history_chunk"}, {"schema_version", 1}, {"req", q.req},
            {"symbol", q.symbol}, {"timeframe_ms", q.tf}, {"oldest_ms", q.from},
            {"price_scale", 0}, {"row_tick_units", 0}, {"sealed_through_ms", 0},
            {"ranges", Json::array()},
            {"bars", Json::array()}};
}
std::string refused(const Request& q, const std::string& error) {
    auto h = header(q);
    h["status"] = "refused";
    h["error"] = error;
    h["ranges"].push_back({{"from_ms", q.from}, {"to_ms", q.to}, {"status", "refused"}});
    return envelope(std::move(h));
}
void append(Reply& to, Reply from, int64_t begin, int64_t end) {
    for (size_t i = 0; i < from.bars.size(); ++i) {
        if (from.bars[i].startMs < begin || from.bars[i].startMs >= end) continue;
        to.bars.push_back(std::move(from.bars[i]));
        to.revisions.push_back(from.revisions[i]);
    }
    for (auto& range : from.ranges) {
        range.fromMs = std::max(begin, range.fromMs);
        range.toMs = std::min(end, range.toMs);
        if (range.fromMs < range.toMs) to.ranges.push_back(std::move(range));
    }
}
// A mixed recorded/unrecorded interval is partial; it must not prove
// complete coverage merely because the absent part has a terminal answer.
std::string rangeStatus(const Json& ranges) {
    bool building = false, partial = false, unrecorded = false, complete = false;
    for (const auto& range : ranges) {
        const auto status = range.at("status").get<std::string>();
        building |= status == "building";
        partial |= status == "partial";
        unrecorded |= status == "unrecorded";
        complete |= status == "complete";
    }
    return building ? "building" : partial || (unrecorded && complete) ? "partial" :
        unrecorded ? "unrecorded" : "complete";
}
void appendSourceGaps(Reply& source, const Reply& stored, const Reply& live, int64_t seam) {
    for (const auto& range : stored.ranges) {
        if (range.status != "unrecorded" && range.status != "partial") continue;
        auto from = std::max(range.fromMs, seam);
        const auto add = [&](int64_t to) {
            if (from >= to) return;
            auto gap = range;
            gap.fromMs = from; gap.toMs = to;
            source.ranges.push_back(std::move(gap));
        };
        for (const auto& held : live.ranges) {
            if (held.toMs <= from || held.fromMs >= range.toMs) continue;
            add(held.fromMs);
            from = std::max(from, held.toMs);
        }
        add(range.toMs);
    }
}
Page buildPage(const Request& q, const ServerDataModel::FlowHistorySnapshot& snapshot,
               int64_t sealedThroughMs, std::stop_token stop) {
    Reply source;
    int64_t replayEnd = q.from;
    if (q.tf == 1000) {
        replayEnd = std::clamp(snapshot.retainedFromMs, q.from, q.to);
        if (q.from < replayEnd && snapshot.store) {
            auto replay = snapshot.store->buildWindow(q.symbol, q.from, replayEnd, stop);
            if (replay.secondRevision != snapshot.data.secondRevision)
                throw std::runtime_error("1s history changed during replay; retry");
            append(source, std::move(replay), q.from, replayEnd);
        }
        append(source, snapshot.data, replayEnd, q.to);
    } else {
        auto stored = snapshot.store ? snapshot.store->window(q.symbol, q.from, q.to) : Reply{};
        const auto seam = std::clamp(sealedThroughMs, q.from, q.to);
        // Absence is independent of the built-through watermark: an empty
        // store has seal zero. Preserve actual RAM coverage where it exists.
        appendSourceGaps(source, stored, snapshot.data, seam);
        append(source, std::move(stored), q.from, seam);
        append(source, snapshot.data, seam, q.to);
    }
    std::sort(source.ranges.begin(), source.ranges.end(), [](const auto& a, const auto& b) {
        return a.fromMs < b.fromMs;
    });
    // Sources are disjoint and individually ordered; composition must be chronological.
    std::map<int64_t, std::vector<std::pair<sentinel::flow::FlowBar, uint32_t>>> buckets;
    for (size_t i = 0; i < source.bars.size(); ++i) {
        auto& bar = source.bars[i];
        buckets[bar.startMs / q.tf * q.tf].emplace_back(std::move(bar), source.revisions[i]);
    }
    auto h = header(q);
    std::vector<sentinel::flow::FlowBar> bars;
    for (auto start = q.from; start < q.to; start += q.tf) {
        const auto end = start + q.tf;
        // The currently forming bucket is complete through the snapshot's observed clock.
        const auto neededEnd = snapshot.observedThroughMs > start && snapshot.observedThroughMs < end ?
            snapshot.observedThroughMs : end;
        auto covered = start;
        bool building = false, partial = false, unrecorded = false, recorded = false;
        sentinel::flow::FlowScales scales{};
        for (const auto& r : source.ranges) {
            if (r.toMs <= start || r.fromMs >= neededEnd) continue;
            if (r.fromMs > covered) building = true;
            covered = std::max(covered, r.toMs);
            building |= r.status == "building";
            partial |= r.status == "partial";
            unrecorded |= r.status == "unrecorded";
            recorded |= r.status != "unrecorded";
            if (r.scales.priceScale) scales = r.scales;
        }
        building |= covered < neededEnd;
        partial |= unrecorded && recorded;
        const std::string status = building ? "building" : partial ? "partial" :
            unrecorded ? "unrecorded" : "complete";
        h["ranges"].push_back({{"from_ms", start}, {"to_ms", end}, {"status", status},
            {"price_scale", scales.priceScale}, {"row_tick_units", scales.rowTickUnits}});
        auto it = buckets.find(start);
        if (it == buckets.end()) continue; // known empty is a range, never a fabricated bar
        auto& entries = it->second;
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
            return a.first.startMs < b.first.startMs;
        });
        std::vector<sentinel::flow::FlowBar> parts;
        uint64_t revision = 0, storeRevision = 0;
        for (auto& [bar, rev] : entries) {
            parts.push_back(std::move(bar)); revision += rev;
            storeRevision = std::max<uint64_t>(storeRevision, rev);
        }
        if (end <= sealedThroughMs && q.tf != 1000) {
            for (const auto& range : source.ranges)
                if (range.fromMs < end && range.toMs > start)
                    storeRevision = std::max<uint64_t>(storeRevision, range.revision);
            revision = storeRevision;
        }
        const bool provisional = start < sealedThroughMs && sealedThroughMs < end;
        if (provisional) {
            const auto it = snapshot.liveRevisions.find(start);
            revision = building || partial || it == snapshot.liveRevisions.end() ? 0 : it->second;
        }
        if (revision > UINT32_MAX) throw std::runtime_error("flow history revision overflow");
        auto bar = q.tf == parts.front().timeframeMs ? std::move(parts.front()) :
            sentinel::flow::composeFlowBars(parts, q.tf);
        const bool ramSecond = q.tf == 1000 && start >= replayEnd;
        const bool storeSource = end <= sealedThroughMs && (!ramSecond || status == "complete");
        // A RAM copy has no FLD1 generation. Reserve zero so a later journal
        // replay (generation one or higher) can replace it within store source.
        if (ramSecond && storeSource) revision = 0;
        h["bars"].push_back({{"bucket_start_ms", start}, {"revision", revision},
                              {"complete", !building && !partial && !provisional},
                              {"source", storeSource ? "store" : "live"}});
        bars.push_back(std::move(bar));
    }
    h["status"] = rangeStatus(h["ranges"]);
    if (!bars.empty()) {
        h["price_scale"] = bars.front().priceScale;
        h["row_tick_units"] = std::llround(bars.front().nativeTick * bars.front().priceScale);
    }
    return {std::move(h), std::move(bars)};
}
std::string build(const Request& q, const ServerDataModel::FlowHistorySnapshot& snapshot,
                  std::stop_token stop) {
    auto h = header(q);
    h["status"] = "complete";
    const auto sealedThroughMs = snapshot.store ? snapshot.store->sealedThroughMs(q.symbol) : 0;
    h["sealed_through_ms"] = sealedThroughMs;
    if (q.tf == 1000) h["second_revision"] = snapshot.data.secondRevision;
    std::vector<std::vector<uint8_t>> bars;
    size_t encodedBytes = 0;
    // Bound source memory to a single UTC day even for a 512-day page.
    for (auto from = q.from; from < q.to;) {
        const auto to = std::min(q.to, (from / 86'400'000 + 1) * 86'400'000);
        auto part = q;
        part.from = from; part.to = to;
        auto page = buildPage(part, snapshot, sealedThroughMs, stop);
        for (auto& range : page.metadata["ranges"]) h["ranges"].push_back(std::move(range));
        for (auto& entry : page.metadata["bars"]) h["bars"].push_back(std::move(entry));
        for (auto& bar : page.bars) {
            if (bars.empty()) {
                h["price_scale"] = bar.priceScale;
                h["row_tick_units"] = std::llround(bar.nativeTick * bar.priceScale);
            }
            auto bytes = sentinel::flow::encodeFlowBar(bar);
            encodedBytes += 4 + bytes.size();
            if (encodedBytes > MaxFrameBytes)
                throw std::runtime_error("flow history frame exceeds 15 MiB cap; reduce limit");
            bars.push_back(std::move(bytes));
        }
        from = to;
    }
    h["status"] = rangeStatus(h["ranges"]);
    return envelope(std::move(h), bars);
}
} // namespace flow_history
