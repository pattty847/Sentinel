#pragma once
// Sealed-run planner: coarsest dividing level wins; holes fall back to finer
// levels, never overlap a selected coarse chunk. Pure, bounded recording range.
#include "protocol/ChunkClientWire.hpp"
#include <functional>
namespace sentinel::flow {
struct FlowChunkWant {
    std::string instrument, channel;
    int64_t timeframeMs = 0, fromMs = 0, toMs = 0;
    int pan = 0; // negative older, positive newer
    bool padding = true; // anchor prefixes need only their exact interval
    bool background = false; // after all foreground visible/padding demand
    // Optional sparse 1m rows interest. Empty keeps availability subscribed
    // without pinning bodies; consumers release hours after deriving their data.
    std::optional<std::vector<int64_t>> hours = std::nullopt;
    // Reset boundaries (CVD calendar/session starts) inside chart buckets, sorted and unique,
    // at most kMaxFlowSplits. Each also plans the 1m/1h summary chunks that cover the bucket's
    // part before it, so a reset can start at its exact minute rather than at a bucket edge.
    std::vector<int64_t> splits = {};
    bool operator==(const FlowChunkWant&) const = default;
};
struct PlannedFlowChunk {
    protocol::chunks::Key key;
    int tier = 0; // foreground visible/pan/opposite = 0/1/2; background adds 3
    uint64_t order = 0;
};
inline constexpr size_t kMaxFlowSplits = 512;
bool validWant(const FlowChunkWant&);
// The summary sub-wants that cover [bucket start, split) for one split of a want with this
// timeframe: whole hours at 1h, the rest at 1m. Empty parts are left out.
std::vector<FlowChunkWant> flowSplitWants(const std::string& instrument, int64_t timeframeMs, int64_t split);
size_t flowChunkEstimate(const protocol::chunks::Key&);
std::vector<PlannedFlowChunk> planFlowChunks(const FlowChunkWant&, const protocol::chunks::Availability&,
    const std::function<size_t(const protocol::chunks::Key&)>& estimate, size_t paddingBudget = 32ull << 20);
}
