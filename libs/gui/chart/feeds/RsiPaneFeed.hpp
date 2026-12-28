#pragma once
// Feeds the RSI pane from the chart's candle buffer through RsiFeed. GUI thread. The viewport is
// not an input: a pan or a zoom publishes nothing.
#include "chart/feeds/RsiFeed.hpp"
#include "chart/feeds/RsiState.hpp"
#include <QObject>
#include <functional>

namespace chart {
class CandleBufferSource;
class ChartViewController;
class LayerVisibility;
class RsiPaneFeed final : public QObject {
public:
    explicit RsiPaneFeed(RsiState& state) : state_(state) {}
    void bind(ChartViewController&, LayerVisibility&, const CandleBufferSource&);
    // The buffer, symbol, timeframe or the pane's visibility may have changed.
    void refresh();
    void candlesDirty(const QString& symbol, int64_t timeframeMs, qint64 dirtyStartMs);
    const RsiSeries& series() const { return feed_.series(); }
    uint64_t published() const { return published_; }
private:
    void publish();
    struct Selection {
        const CandleSeriesBuffer* buffer = nullptr; // null: the pane is off or has no candles
        QString symbol;
        int64_t timeframeMs = 0;
        bool operator==(const Selection&) const = default;
    };
    struct Content { // changes exactly when a closed bar was added, revised or evicted
        int rebuilds = 0;
        size_t count = 0;
        int64_t first = 0, last = 0;
        bool operator==(const Content&) const = default;
    };
    Content content() const;
    RsiState& state_;
    RsiFeed feed_;
    Selection selected_;
    std::function<Selection()> read_;
    std::function<void()> update_;
    uint64_t published_ = 0;
};
} // namespace chart
