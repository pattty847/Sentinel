#pragma once
#include "HeatmapGpuSource.hpp"
#include "heatmap/HeatmapSpanPlanner.hpp"
#include "heatmap/LiveEdge.hpp"

namespace heatmap {
// Only the controller owns this token. Neither a stale job nor a retained
// picture can keep a reset controller lifetime alive.
struct LiveLifetime {};
struct LivePublication {
    std::weak_ptr<const LiveLifetime> lifetime;
    uint64_t version = 0;
};
struct LiveContinuity {
    static constexpr int64_t kLimit = 64;
    static constexpr size_t kSources = 4;
    LivePublication publication;
    int64_t first = 0, count = 0; // absolute closed buckets [first, first + count)
    std::array<uint64_t, kLimit> since{};
    uint64_t start(int64_t bucket) const;
    bool includes(const LivePublication &other, uint64_t earliest) const;
};

struct LiveSourceSnapshot {
    std::string source;
    uint64_t revision = 0; // server revision; identity for uploads is LiveSnapshot::version
    int64_t startMs = 0, openEndMs = 0; // [L, openEnd), not rounded to tf
    std::shared_ptr<const SparseColumns> columns;
    std::shared_ptr<const gpu::GpuSource> gpu;
    int64_t commonUnits = 0;
    bool carried = false; // frozen previous publication; no new observation or extended coverage
    std::shared_ptr<const ResolutionSummary> resolution; // cached with the immutable source, including when carried
    std::weak_ptr<const LiveEpoch> epoch;
};
// Published separately: a live revision never changes the SpanSet pointer or
// makes the node re-index spans. Keep old snapshots with held/fading pictures.
struct LiveSnapshot {
    uint64_t version = 0, serial = 0;
    int64_t publishedNs = 0; // steady clock at publication (telemetry: publish-to-draw latency)
    std::string symbol;
    int64_t tfMs = 0;
    std::vector<LiveSourceSnapshot> sources; // coarsest common tick first
    ResolutionSummary resolution; // live columns; latestResolution() merges history
    LiveContinuity continuity;
};

// Worker only. Both snapshots consist of validated sparse columns and their
// upload images produced by buildGpuSource. A cold job passes no predecessor.
LiveContinuity closedContinuity(const LiveSnapshot &next, LivePublication publication,
                                const LiveSnapshot *previous);
bool currentEpochs(const LiveSnapshot &live);
size_t continuityBytes(size_t sources);
} // namespace heatmap
