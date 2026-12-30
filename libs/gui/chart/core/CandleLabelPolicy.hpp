#pragma once
// A live sequence number distinguishes a delivered bar from a page of history.
// Legend and countdown use the delivered boundaries, even for a short bar.
#include <cstdint>

namespace chart {
struct CandleWindow {
    int64_t timeStartMs = 0, timeEndMs = 0, seq = 0;
    bool isClosed = false;
    static CandleWindow from(const auto& bar) {
        return {bar.timeStartMs, bar.timeEndMs, bar.seq, bar.isClosed};
    }
    bool contains(int64_t time) const { return time >= timeStartMs && time < timeEndMs; }
    bool forming(int64_t now) const { return seq > 0 && !isClosed && contains(now); }
};

namespace candle_readout {
enum class State { Idle, Bar, Quiet, Future, Unknown, Missing, Conflict, Loading, Unavailable };

// Called only for an absent bar in an open live run. Beyond the last
// delivery, only a confirmed, still-forming bar establishes a future.
inline State liveGap(CandleWindow newest, int64_t time, int64_t now) {
    if (time < newest.timeStartMs) return State::Quiet;
    return newest.forming(now) && time >= newest.timeEndMs ? State::Future : State::Unknown;
}
} // namespace candle_readout

namespace bar_countdown {
inline constexpr int64_t kFinestMs = 60'000;
inline constexpr int64_t kStaleMs = 60'000; // same limit as MarketMoment::placeOpen
struct Inputs {
    bool clockAxis = false;
    bool live = false;
    int64_t timeframeMs = 0;
    CandleWindow bar;
    int64_t nowMs = 0, seenMs = 0; // corrected clock and newest exchange-timed trade
};

// Rounded up to whole seconds. Zero means hidden.
inline int64_t secondsLeft(const Inputs& in) {
    const auto& bar = in.bar;
    if (!in.clockAxis || !in.live || in.timeframeMs < kFinestMs || !bar.forming(in.nowMs)) return 0;
    if (bar.timeEndMs - bar.timeStartMs > in.timeframeMs || !bar.contains(in.seenMs) ||
        in.nowMs - in.seenMs >= kStaleMs) return 0;
    return (bar.timeEndMs - in.nowMs + 999) / 1000;
}
} // namespace bar_countdown
} // namespace chart
