#include "chart/core/ExecutionAxis.hpp"
#include <algorithm>
#include <cmath>

namespace chart {

std::optional<int64_t> ExecutionClock::at(double position) const {
    if (!active || !std::isfinite(position)) return std::nullopt;
    const auto after = std::upper_bound(candles.begin(), candles.end(), position,
                                        [](double p, const Candle& c) { return p < double(c.start); });
    if (after == candles.begin()) return std::nullopt;
    const auto& candle = *(after - 1);
    if (position >= double(candle.start + interval)) return std::nullopt;
    return candle.exchangeMs;
}

std::pair<int64_t, int64_t> ExecutionClock::range() const {
    if (candles.empty()) return {0, 0};
    const auto [lo, hi] = std::minmax_element(candles.begin(), candles.end(), [](const Candle& a, const Candle& b) {
        return a.exchangeMs < b.exchangeMs;
    });
    return {lo->exchangeMs, hi->exchangeMs};
}

std::vector<int64_t> ExecutionAxis::intervals() {
    std::vector<int64_t> out;
    for (const int64_t size : kCandleSizes) out.push_back(interval(size));
    return out;
}

int64_t ExecutionAxis::initialSpan(int64_t interval, double paddingFrac, double widthDevicePx) {
    const double wanted = std::ceil(double(kInitialClosedCandles + 1) / (1.0 - paddingFrac));
    const double candlePx = std::floor(widthDevicePx / wanted);
    return int64_t(std::ceil((candlePx >= 1 ? widthDevicePx / candlePx : wanted) * double(interval)));
}

void ExecutionAxis::capture(const ChartSession& session, const ICandleSource* source, int64_t start, int64_t end,
                            std::vector<CandleBar>& scratch, ExecutionClock& out) {
    out.active = instrument::executionAxis(session.symbol);
    out.interval = out.active ? session.timeframeMs : 0;
    out.candles.clear(); // keeps capacity
    scratch.clear();
    if (!out.active || !source || out.interval <= 0 || end <= start) return;
    source->visibleBars(session.symbol, out.interval, start - out.interval, end, scratch);
    for (const auto& bar : scratch)
        if (bar.exchangeMs > 0) out.candles.push_back({bar.timeStartMs, bar.exchangeMs});
}

int64_t ExecutionAxis::labelStep(double candlePx, double gapPx) {
    if (!(candlePx > 0) || !std::isfinite(candlePx)) return 0;
    const double wanted = gapPx / candlePx;
    int64_t decade = 1;
    while (decade < 1'000'000'000) {
        for (const int64_t step : {decade, 2 * decade, 5 * decade})
            if (double(step) >= wanted) return step;
        decade *= 10;
    }
    return decade;
}

} // namespace chart
