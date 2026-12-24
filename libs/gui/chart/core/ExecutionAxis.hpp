#pragma once
// The horizontal axis of tick candles. A position is an execution's verified rank times
// kUnitsPerExecution. It is NOT a time: the camera, the zoom rungs and the candle buffer
// carry these positions in the fields that hold epoch milliseconds on a clock axis, and
// only ExecutionClock turns one back into an exchange time.
//
// Every candle of N executions owns the slot [k*N, (k+1)*N), whatever its count so far, so
// candles have equal widths and a position means the same execution at every N. A view
// that is not following therefore stays put while candles arrive or N changes.
#include "chart/core/ChartPorts.hpp"
#include "chart/core/ChartSession.hpp"
#include "models/ChartInstrument.hpp"
#include <array>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace chart {

// The exchange times behind the candles of a window, by position. Where no candle
// exists (after the newest, before the input) there is no time and nothing is shown.
struct ExecutionClock {
    struct Candle {
        int64_t start = 0;      // axis position of the candle's slot
        int64_t exchangeMs = 0; // its first execution
        bool operator==(const Candle&) const = default;
    };
    bool active = false; // the chart's axis counts executions
    int64_t interval = 0;
    std::vector<Candle> candles; // ascending by start
    std::optional<int64_t> at(double position) const;
    // Earliest and latest exchange time (they can run backwards between candles).
    std::pair<int64_t, int64_t> range() const;
    bool operator==(const ExecutionClock&) const = default;
};

struct ExecutionAxis {
    // Fine enough that a one-pixel drag of a wide candle is a whole number of units.
    static constexpr int64_t kUnitsPerExecution = instrument::unitsPerExecution;
    static constexpr std::array<int64_t, 3> kCandleSizes{100, 250, 1000};
    static constexpr int kInitialClosedCandles = 200;

    static constexpr int64_t interval(int64_t executions) { return executions * kUnitsPerExecution; }
    static constexpr int64_t executions(int64_t interval) { return interval / kUnitsPerExecution; }
    // The slot of the candle of `executions` that holds `ordinal`.
    static constexpr int64_t slotStart(uint64_t ordinal, int64_t executions) {
        return int64_t(ordinal / uint64_t(executions)) * interval(executions);
    }
    static std::vector<int64_t> intervals();
    // Room for at least kInitialClosedCandles, the forming candle and the follow padding.
    // The camera draws whole device pixels per candle, so the span is one that fits them:
    // a width that rounds up would drop candles off the left.
    static int64_t initialSpan(int64_t interval, double paddingFrac, double widthDevicePx);

    // The candles that touch [start, end). Inactive for an instrument on a clock axis.
    static void capture(const ChartSession& session, const ICandleSource* source, int64_t start, int64_t end,
                        std::vector<CandleBar>& scratch, ExecutionClock& out);

    // Candles between labels: 1, 2 or 5 times a power of ten, at least gapPx apart.
    static int64_t labelStep(double candlePx, double gapPx);
    // A label belongs to a candle by its place on the axis, so labels do not shift while
    // the view pans or follows.
    static bool labelled(const ExecutionClock::Candle& candle, int64_t interval, int64_t step) {
        return interval > 0 && step > 0 && (candle.start / interval) % step == 0;
    }
};

} // namespace chart
