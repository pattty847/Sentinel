#pragma once
// Tick candles from an ExecutionTape up to a replay clock. No thread, timer or I/O: the
// feed's worker drives it. An execution arrives, in id order, once the clock has reached
// its exchange time and that of every execution before it. Nothing after that point
// reaches a candle, a count or the status.
#include "ExecutionTape.hpp"
#include "CandleSeriesBuffer.hpp"
#include <memory>
#include <optional>
#include <vector>

struct EventReplayStatus {
    enum class Trust {
        Provisional, // no complete candle yet
        Verified,    // every closed candle shown is complete
        Gap,         // the input breaks here: the open candle stays incomplete
        Failed       // the reducer refused verified input; nothing more is shown
    };
    Trust trust = Trust::Provisional;
    uint64_t completeCandles = 0;
    uint64_t formingCount = 0;
    int64_t candleSize = 0;
    bool formingClipped = false; // the open candle began before the input: it is not shown
    int64_t lastExchangeMs = 0;  // the newest arrived execution; 0 before the first
    bool ended = false;          // the usable input is used up
    std::optional<ExecutionTape::Gap> gap; // only once the replay has reached it
    QString text() const;
};

class EventReplaySession {
public:
    using Bars = std::vector<CandleSeriesBuffer::CandleBar>;
    explicit EventReplaySession(std::shared_ptr<const ExecutionTape> tape);

    // Every candle of `candleSize` executions that has arrived, then the forming one. The
    // arrived executions stay the same: a new size regroups them.
    Bars select(int64_t candleSize);
    // The candles changed by the executions that arrive up to `clockMs`: those that closed,
    // then the forming one. The clock never runs backwards.
    Bars advanceTo(int64_t clockMs);

    size_t arrived() const { return arrived_; }
    EventReplayStatus status() const;
    // Every bar the reducer closed or holds open, unfiltered (tests against a reference).
    std::function<void(const sentinel::marketdata::EventCandle&)> observe;

private:
    void feed(size_t from, size_t to, Bars& out);
    void appendForming(Bars& out) const;
    CandleSeriesBuffer::CandleBar bar(const sentinel::marketdata::EventCandle&) const;

    std::shared_ptr<const ExecutionTape> tape_;
    std::optional<sentinel::marketdata::EventCandleReducer> reducer_;
    std::vector<sentinel::marketdata::EventExecution> batch_;
    int64_t candleSize_ = 0;
    size_t arrived_ = 0;
    uint64_t complete_ = 0;
    bool failed_ = false;
};
