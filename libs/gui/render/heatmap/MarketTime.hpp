#pragma once
// Which column the resting book belongs to. Book messages carry no time, so the client can
// only combine two facts:
// - seen: the newest exchange time of data that has one (a trade, or the average's newest
//   observation). The market is at least there.
// - the local clock. It is a guess, moved forward when an event proves it slow.
// The book is placed only where both name the same bucket. After the local clock passes a
// boundary nothing has confirmed, it is drawn nowhere until an event does.
// This holds for accepted times and a local clock that runs steadily. A local clock slower
// than the exchange by less than the delay of the quickest accepted event stays undetected:
// for that long after a boundary the book can still show in the bucket that just ended.
// Times more than kMaxLeadMs ahead are not accepted, so on a clock slower than that the
// quickest events do not count and this gap grows. Only a time on the book message closes it.
#include "servermodel/RecordingCodec.hpp"
#include <QDateTime>
#include <algorithm>
#include <cstdint>
#include <functional>

namespace heatmap::gpu {
// Depth is recorded and averaged from one minute up. Below that a chart has no heatmap
// history and no forming average: only the live book is drawn, in the open bucket.
inline constexpr int64_t kFinestHistoryMs = 60'000;
inline constexpr bool bookOnly(int64_t tfMs) { return tfMs > 0 && tfMs < kFinestHistoryMs; }

struct NowPlacement {
    bool confirmed = false;
    int64_t bookMs = 0;       // the book's bucket start (confirmed only)
    int64_t pendingEndMs = 0; // the forming bucket is over: [forming, this) waits for its average
};
struct MarketMoment {
    int64_t nowMs = 0, seenMs = 0; // 0: never seen
    // formingMs: the bucket the drawn average was still building.
    NowPlacement place(int64_t formingMs, int64_t tfMs) const {
        const auto bucket = [&](int64_t ms) { return recording::floorDiv(ms, tfMs) * tfMs; };
        const int64_t now = bucket(nowMs), seen = bucket(seenMs);
        NowPlacement p;
        p.confirmed = seenMs > 0 && now == seen && now >= formingMs;
        p.bookMs = p.confirmed ? now : 0;
        if (now > formingMs) p.pendingEndMs = std::max(seen, formingMs + tfMs);
        return p;
    }
    // A bookOnly timeframe: the bucket open now. Its buckets end faster than events arrive, so
    // the confirmation is an event within the last minute, the longest a 1m chart goes without one.
    NowPlacement placeOpen(int64_t tfMs) const {
        NowPlacement p;
        p.confirmed = seenMs > 0 && nowMs - seenMs < kFinestHistoryMs;
        p.bookMs = p.confirmed ? recording::floorDiv(nowMs, tfMs) * tfMs : 0;
        return p;
    }
};
class MarketTime {
public:
    static constexpr int64_t kMaxLeadMs = 5000; // further ahead of the local clock: not believed, as LivePlacement's trades
    std::function<int64_t()> clock = [] { return QDateTime::currentMSecsSinceEpoch(); };
    void reset() { seenMs_ = slowMs_ = 0; }
    void observe(int64_t eventMs) {
        const int64_t local = clock();
        if (eventMs <= 0 || eventMs > local + kMaxLeadMs) return;
        seenMs_ = std::max(seenMs_, eventMs);
        slowMs_ = std::max(slowMs_, eventMs - local);
    }
    MarketMoment moment() const { return {clock() + slowMs_, seenMs_}; }
private:
    int64_t seenMs_ = 0, slowMs_ = 0;
};
} // namespace heatmap::gpu
