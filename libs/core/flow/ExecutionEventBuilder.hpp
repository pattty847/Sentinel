#pragma once
// Standalone consumer of the canonical hour scan's ACCEPTED trades. The scan
// owns feed parsing, grid/overflow rejection and source coverage. Deliver every
// record's receive time BEFORE its accepted fills (including records with none).
// The monotonic receive watermark excludes fills at/after their minute end +
// sealWindowMs (default 300 s), exactly as FlowChunkStore's canonical hour scan.
// Nonempty accepted IDs are deduplicated across the entire hour; anonymous fills
// remain distinct. No additional price/size threshold is applied here.
// finish takes the canonical scan's final coverage (only known after scanning)
// and refuses an unsealed scan; input exceptions propagate. A damaged source
// must throw, not finish with Unrecorded coverage. Replay from a fresh builder is
// deterministic for the same accepted stream, including receive regressions.
#include "ExecutionEvent.hpp"
#include <functional>
#include <unordered_set>

namespace sentinel::flow::events {
class Builder {
public:
    explicit Builder(int64_t startMs, uint32_t sealWindowMs = 300'000);
    void receive(int64_t receiveMs);
    bool accepted(const ExecutionEvent& event);
    Hour finish(Coverage coverage) &&;
private:
    Hour hour_;
    uint32_t sealWindowMs_;
    int64_t watermark_ = INT64_MIN;
    std::unordered_set<std::string> ids_;
};
// Injectable scan: production can forward canonical accepted fills without a
// second journal read; tests supply receive/fill callbacks without a server.
Hour buildHour(int64_t startMs, Coverage coverage, const std::function<void(Builder&)>& scan,
               uint32_t sealWindowMs = 300'000);
} // namespace sentinel::flow::events
