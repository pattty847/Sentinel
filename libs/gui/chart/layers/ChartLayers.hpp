#pragma once
#include "chart/layers/DrawingLayer.hpp"
#include "chart/layers/DrawingReadouts.hpp"
#include "chart/shell/ChartInputRouter.hpp"
#include "chart/layers/ProfileLayer.hpp"
#include "render/PaneRenderSource.hpp"
#include "chart/layers/FootprintCellsLayer.hpp"
#include "chart/layers/HeatmapLayer.hpp"
#include "chart/layers/ChartTextLayer.hpp"
#include "chart/layers/LadderLayer.hpp"
#include "chart/layers/PriceLineLayer.hpp"
#include "chart/layers/CrosshairLayer.hpp"
#include "chart/layers/LastPriceLabel.hpp"
#include "chart/layers/StockSessionLayer.hpp"
#include "chart/core/BarCountdown.hpp"
#include "chart/feeds/BookLadderFeed.hpp"
#include "chart/feeds/ProfileFeed.hpp"
#include "chart/feeds/RsiPaneFeed.hpp"
#include "chart/feeds/StockSessionFeed.hpp"
#include "chart/layers/ChartLayerSet.hpp"
class QQuickItem;
namespace heatmap { struct HeatmapChartSettings; }
namespace chart {
class ChartLookSettings;
struct ChartLayers {
    HeatmapLayer heatmap;
    FootprintCellsLayer footprintCells;
    std::shared_ptr<PaneRenderSource> panes = std::make_shared<PaneRenderSource>();
    StockSessionLayer stockSessions{panes->sessions};
    CrosshairLayer crosshair{*panes};
    DrawingLayer drawings;
    DrawingReadouts readouts{drawings.mailbox,*panes};
    std::unique_ptr<ChartInputRouter> input;
    LadderLayer ladder;
    PriceLineLayer priceLine;
    ChartTextLayer text{heatmap, ladder, footprintCells, panes->atlas};
    LastPriceLabel lastPriceLabel{*panes};
    BarCountdown barCountdown;
    LayerRegistry registry;
    BookLadderFeed ladderFeed{ladder.mailbox()};
    FlowFeed flowFeed{footprintCells.mailbox()};
    ProfileLayer profiles{&heatmap};
    ProfileFeed profileFeed;
    CvdFeed cvdFeed{panes->cvd->mailbox(), panes->cvd->presentation()};
    RsiPaneFeed rsiFeed{*panes->rsi};
    StockSessionFeed stockSessionFeed{*panes->sessions};
    // The chart's candle buffer was set or replaced; one of its series changed.
    void refreshCandles() { text.refreshCandles(); rsiFeed.refresh(); stockSessionFeed.refresh(); }
    void candlesDirty(const QString& symbol, int64_t timeframeMs, qint64 start, qint64 end) {
        text.candlesDirty(symbol, timeframeMs, start, end);
        rsiFeed.candlesDirty(symbol, timeframeMs, start);
        stockSessionFeed.candlesDirty(symbol, timeframeMs);
    }
    // Every replica update: the global top and ladder, and the heatmap's now column (true: it changed).
    bool publishBook(const LiveOrderBook& book) {
        ladderFeed.publish(book);
        return heatmap.publishBook(book);
    }
    void beginBook() {
        ladderFeed.beginGeneration();
        heatmap.nowBook.reset();
    }
    void bindFlowFeeds(ChartViewController&, const PublishedFrame&, LayerVisibility&, ChartLookSettings&,
                       CandleBufferSource&, QQuickItem&);
    void bindAxisLabels(ChartViewController&, LayerVisibility&, QQuickItem&);
    void setHeatmapSettings(const heatmap::HeatmapChartSettings&, bool explicitManualTick, const ChartLookSettings&);
    void onFlowFrameChanged() { flowFeed.onFrameChanged(); cvdFeed.onFrameChanged(); profileFeed.onFrameChanged(); }
    ChartLayers() {
        text.axisReserved = &lastPriceLabel.reserved();
        crosshair.axisReserved = &lastPriceLabel.reserved();
        crosshair.footprint = drawings.footprint = &footprintCells.presentation();
        registerChartLayers(registry, *this);
    }
};
} // namespace chart
