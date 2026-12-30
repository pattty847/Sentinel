#pragma once

#include "chart/core/ChartPorts.hpp"
#include <functional>

namespace chart {
class ChartViewController;

class PriceFitter {
public:
    static constexpr double kAutoScrollPaddingFrac = 0.08;
    static constexpr double kFitPriceMargin = 0.06;
    static constexpr int kRecentCandles = 100;
    struct PriceCarry { double spanRatio = 0.0, heightFrac = 0.0; };

    PriceFitter(ChartViewController& controller, IChartEnvironment& environment, ITickOracle& ticks);
    void setCandleSource(const ICandleSource* source) { candles_ = source; }
    const ICandleSource* candleSource() const { return candles_; }
    std::optional<PriceCarry>& priceCarry() { return priceCarry_; }
    // Shared scratch for the placement policy's newest-close lookup.
    std::vector<CandleBar>& scratchBars() { return bars_; }

    qint64 gpuLiveEndMs(qint64 spanMs) const;
    std::optional<std::pair<qint64, qint64>> gpuFitTimeWindow() const;
    // The window of the newest kRecentCandles held candles that the chart draws, with the
    // follow-live padding after them. Candles are counted, not intervals: closed hours and
    // weekends take width but hold none. It reads what is held and never asks for history.
    std::optional<std::pair<qint64, qint64>> recentCandleWindow();
    std::optional<std::pair<double, double>> gpuFitPriceWindow(qint64 start, qint64 end, bool candlesOnly,
                                                            std::optional<double> anchorFracX = std::nullopt);
    bool autoPriceFit(qint64 start, qint64 end, double& priceMin, double& priceMax);
    void refitAutoPrice();
    uint64_t autoPriceFitRevision() const { return autoPriceFitRevision_; }
    void candlesDirty(const QString& symbol, int64_t timeframeMs, qint64 dirtyStart, qint64 dirtyEnd);
    // The price is outside the stored view: the visible candles' extent (or the live price
    // without candles) is not inside it.
    bool priceOutsideView();
    // The newest visible candle's close (0 none): the price reference without a live price.
    double newestClose();

private:
    struct PriceRange { double lo = 0, hi = 0, centre = 0, span = 0; };
    struct VisibleBars { size_t used = 0; double newestClose = 0; };
    struct FitContext {
        double drawnStart, drawnEnd;
    };
    struct SpanBounds { int64_t least, most; };
    SpanBounds timeSpanBounds(int64_t tf) const;
    void collectRecentBars(const CandleBar& newest, int64_t tf);
    // The bars a window of camera ms (GridViewState) shows.
    VisibleBars collectVisibleBars(int64_t tf, double cameraStart, double cameraEnd, double& lo, double& hi);
    bool centreAndSpan(PriceRange& range, size_t used, double current, bool candlesOnly) const;
    void applySpanLimits(PriceRange& range) const;
    std::pair<double, double> snapToRows(PriceRange& range, const FitContext& context);
    void fitPredictedRows(PriceRange& range, const FitContext& context, int H);

    uint64_t autoPriceFitRevision_ = 0;
    ChartViewController& controller_;
    IChartEnvironment& environment_;
    ITickOracle& ticks_;
    const ICandleSource* candles_ = nullptr;
    std::vector<CandleBar> bars_;
    std::optional<PriceCarry> priceCarry_;
};
} // namespace chart
