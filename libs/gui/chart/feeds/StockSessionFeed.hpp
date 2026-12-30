#pragma once
// Publishes the selected stock's announced hours from the chart's candle buffer, which holds them with
// the bars they arrived with. GUI thread. Pans and zooms are not inputs.
#include "chart/feeds/StockSessionState.hpp"
#include <QObject>
#include <functional>

namespace chart {
class CandleBufferSource;
class ChartViewController;
class StockSessionFeed final : public QObject {
public:
    explicit StockSessionFeed(StockSessionState& state) : state_(state) {}
    void bind(ChartViewController&, const CandleBufferSource&, std::function<void()> requestUpdate);
    // The buffer, symbol or interval may have changed. Anything but an intraday stock publishes no hours.
    void refresh();
    void candlesDirty(const QString& symbol, int64_t timeframeMs);
    void setStyle(const StockSessionStyle&);
    const StockSessionSnapshot& published() const { return state_.published(); }
private:
    StockSessionState& state_;
    const ChartViewController* view_ = nullptr;
    const CandleBufferSource* candles_ = nullptr;
    std::function<void()> requestUpdate_;
};
} // namespace chart
