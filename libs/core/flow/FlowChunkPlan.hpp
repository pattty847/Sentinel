#pragma once
// Sealed-run planner: coarsest dividing level wins; holes fall back to finer
// levels, never overlap a selected coarse chunk. Pure, bounded recording range.
#include "protocol/ChunkClientWire.hpp"
#include <functional>
namespace sentinel::flow {
inline constexpr size_t kMaxVwapHistoryKeys = 2048;
inline constexpr size_t kMaxVwapAnchors = 2048;
struct FlowChunkWant {
    std::string instrument, channel;
    int64_t timeframeMs = 0, fromMs = 0, toMs = 0;
    int pan = 0; // negative older, positive newer
    bool padding = true; // anchor prefixes need only their exact interval
    bool background = false; // after all foreground visible/padding demand
    // Optional sparse 1m rows interest. Empty keeps availability subscribed
    // without pinning bodies; consumers release hours after deriving their data.
    std::optional<std::vector<int64_t>> hours = std::nullopt;
    // Distinct ascending starts before the detailed VWAP window. Never
    // expand fromMs to an old anchor: that would request years of minutes.
    std::vector<int64_t> vwapAnchors = {};
    bool operator==(const FlowChunkWant&) const = default;
};
struct PlannedFlowChunk {
    protocol::chunks::Key key;
    int tier = 0; // foreground visible/pan/opposite = 0/1/2; background adds 3
    uint64_t order = 0;
};
struct VwapSlice {
    protocol::chunks::Key key;
    int64_t fromMs, toMs;
};
struct VwapPlan {
    std::vector<PlannedFlowChunk> detail;
    // Newest first. Each accepted anchor ends a slice, even in a shared chunk.
    std::vector<VwapSlice> slices;
    int64_t limitedThroughMs = -1;
};
int64_t vwapDetailFrom(const FlowChunkWant&, const protocol::chunks::Availability&);
VwapPlan planVwapHistory(const FlowChunkWant&, const protocol::chunks::Availability&);
bool validWant(const FlowChunkWant&);
size_t flowChunkEstimate(const protocol::chunks::Key&);
// Composition supplies a readable-body predicate; fetch planning omits it so
// advertised coarse chunks are still requested while finer bodies are drawn.
std::vector<PlannedFlowChunk> planFlowChunks(const FlowChunkWant&, const protocol::chunks::Availability&,
    const std::function<size_t(const protocol::chunks::Key&)>& estimate, size_t paddingBudget = 32ull << 20,
    const std::function<bool(const protocol::chunks::Key&)>& usable = {});
}
