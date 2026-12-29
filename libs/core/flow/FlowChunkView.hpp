#pragma once
// A disposable composed view. Decoded history belongs only to FlowChunkCache;
// composition runs on the flow data thread, never on the GUI/render threads.
#include "FlowChunkCache.hpp"
#include "FlowChunkPlan.hpp"
#include "FlowBar.hpp"
#include <map>
namespace sentinel::flow {
// Equal-revision forming messages are cumulative replacements. An explicit
// close wins that tie, and an unflagged history snapshot cannot undo either.
inline bool olderFlowUpdate(const auto& incoming, const auto& held, bool historyOnly) {
    if (incoming.revision != held.revision) return incoming.revision < held.revision;
    if (historyOnly != held.historyOnly) return historyOnly;
    if (!historyOnly && incoming.forming != held.forming) return incoming.forming;
    return held.complete && !incoming.complete;
}
struct FlowViewBar {
    FlowBar bar;
    uint32_t revision = 0;
    bool complete = false;
    bool sealed = false;
    bool forming = false;
    bool historyOnly = false;
};
struct FlowViewBucket {
    chunks::Status status = chunks::Status::Building;
    std::optional<FlowViewBar> value;
    bool sealed = false; // resolved coverage, including buckets without trades
};
struct VwapPrefix {
    enum class State { Missing, Complete, Limited };
    State state = State::Missing;
    int64_t throughMs = 0; // exclusive, start of the first detailed bucket
    double base = 0, quote = 0;
};
using VwapPrefixes = std::map<int64_t, VwapPrefix>;
struct FlowViewSnapshot {
    std::map<int64_t, FlowViewBucket> buckets;
    // Summary delta before the first drawn bucket, since the caller's fixed
    // UTC-day/session anchor. Visible-reset mode supplies no anchor.
    int64_t anchorMs = -1, prefixThroughMs = 0, loadedFromMs = 0;
    double prefixDelta = 0;
    bool prefixComplete = false;
    VwapPrefixes vwapPrefixes;
};
// One screen on each side of the drawn range, sharing the chart surface cap.
FlowChunkWant paddedFlowView(FlowChunkWant);
class FlowChunkView {
public:
    void resetLive();
    void clearVwap() { vwap_.reset(); }
    void live(FlowViewBar bar, chunks::Status status);
    void retention(int64_t liveFromMs);
    FlowViewSnapshot compose(FlowChunkCache&, const FlowChunkWant&,
                             const protocol::chunks::Availability&, int64_t anchorMs = -1);
private:
    std::map<int64_t, FlowViewBucket> live_;
    // A held sealed bucket retires its preview permanently within the retained
    // live window, including if a later epoch temporarily fences the chunk.
    std::map<int64_t, int64_t> retired_;
    int64_t liveFromMs_ = 0;
    // Scalar running prefix only: no second history body or retained prefix bars.
    struct Prefix {
        std::string instrument;
        int64_t anchor = -1, tf = 0, through = 0, loaded = 0;
        uint64_t generation = 0;
        double delta = 0;
        bool complete = false;
        std::optional<int64_t> unrecordedBeforeMs;
        std::string channel;
    } prefix_;
    struct VwapState {
        FlowChunkWant want;
        protocol::chunks::Channel availability;
        uint64_t generation = 0;
        std::vector<PlannedFlowChunk> detail;
        VwapPrefixes prefixes;
    };
    std::optional<VwapState> vwap_;
    void prepareVwap(FlowChunkCache&, const FlowChunkWant&, const protocol::chunks::Availability&);
};
}
