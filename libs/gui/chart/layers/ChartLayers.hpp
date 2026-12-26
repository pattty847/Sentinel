#pragma once
#include "chart/layers/DrawingLayer.hpp"
#include "chart/shell/ChartInputRouter.hpp"
#include "chart/layers/ProfileLayer.hpp"
#include "render/PaneRenderSource.hpp"
#include "chart/layers/FootprintCellsLayer.hpp"
#include "chart/layers/HeatmapLayer.hpp"
#include "chart/layers/ChartTextLayer.hpp"
#include "chart/layers/LadderLayer.hpp"
#include "chart/layers/PriceLineLayer.hpp"
#include "chart/layers/CrosshairLayer.hpp"
#include "chart/feeds/BookLadderFeed.hpp"
#include "chart/feeds/ProfileFeed.hpp"
#include "chart/layers/ChartLayerSet.hpp"
namespace chart {
struct ChartLayers {
    HeatmapLayer heatmap;
    FootprintCellsLayer footprintCells;
    std::shared_ptr<PaneRenderSource> panes = std::make_shared<PaneRenderSource>();
    CrosshairLayer crosshair{*panes};
    DrawingLayer drawings;
    std::unique_ptr<ChartInputRouter> input;
    LadderLayer ladder;
    PriceLineLayer priceLine;
    ChartTextLayer text{heatmap, ladder, footprintCells, panes->atlas};
    LayerRegistry registry;
    BookLadderFeed ladderFeed{ladder.mailbox()};
    FlowFeed flowFeed{footprintCells.mailbox()};
    ProfileLayer profiles{&heatmap};
    ProfileFeed profileFeed;
    CvdFeed cvdFeed{panes->cvd->mailbox(), panes->cvd->presentation()};
    // Every replica update: the global top and ladder, and the heatmap's now column (true: it changed).
    bool publishBook(const LiveOrderBook& book) {
        ladderFeed.publish(book);
        return heatmap.publishBook(book);
    }
    void beginBook() {
        ladderFeed.beginGeneration();
        heatmap.nowBook.reset();
    }
    void bindFlowFeeds(ChartViewController& view, const PublishedFrame& frames, LayerVisibility& visibility, ProfileLookSettings& profileSettings, CandleBufferSource& candles) {
        heatmap.bindView(view);
        profileFeed.bind(view);
        profiles.bind(profileFeed, visibility);
        flowFeed.bind(view, frames, visibility, footprintCells.presentation());
        cvdFeed.bind(view, frames, visibility, profileSettings);
        text.bindCandles(view, candles, visibility);
    }
    void onFlowFrameChanged() { flowFeed.onFrameChanged(); cvdFeed.onFrameChanged(); profileFeed.onFrameChanged(); }
    ChartLayers() { registerChartLayers(registry, *this); }
};
} // namespace chart
