#pragma once
#include "chart/layers/IChartLayer.hpp"
#include "chart/core/FootprintLod.hpp"
#include "chart/core/ChartPorts.hpp"
#include "render/ChartTextRenderer.hpp"
#include "render/AxisTextService.hpp"
#include <QRectF>
#include <memory>
#include <mutex>
#include <span>

class QSGSimpleRectNode;
namespace chart {
class HeatmapLayer;
class LadderLayer;
class FootprintCellsLayer;
class ChartViewController;
class CandleBufferSource;
class LayerVisibility;
class ChartTextLayer final : public IChartLayer {
public:
    ChartTextLayer(HeatmapLayer& heatmap, LadderLayer& ladder, FootprintCellsLayer& footprint,
                   ChartTextAtlas& sharedAtlas)
        : atlas(sharedAtlas), heatmap_(heatmap), ladder_(ladder), footprint_(footprint) {
        emptyGlyphs_.reserve(128);
    }
    std::string_view name() const override { return "text"; }
    void onRootRebuilt() override { pauseBackground_ = nullptr; renderer.onRootRebuilt(); }
    QSGNode* createContainer() override { return renderer.createRoot(); }
    void updateNodes(const ChartFrame&, LayerNodeContext&) override;
    void sync(const ChartFrame&) override;
    void bindCandles(ChartViewController&, CandleBufferSource&, LayerVisibility&);
    void refreshCandles();
    void setLabelCandles(bool enabled, const class ChartLookSettings& look);
    uint64_t candleRefreshCount() const { return candleRefreshCount_; }
    void candlesDirty(const QString& symbol, int64_t timeframeMs, int64_t start, int64_t end);
    void setCandleEnvelope(std::vector<CandleBar> bars, int64_t end);
    void buildMsdfAtlas();
    QString getMsdfAtlasMemory() const;
    const std::vector<ChartGlyphInstance>& emptyGlyphs() const { return emptyGlyphs_; }
    std::span<const QRectF> heatmapOcclusion() const { return heatmapOcclusion_; }
    ChartTextAtlas& atlas;
    bool atlasBuilt = false;
    ChartTextRenderer renderer;
    std::unique_ptr<AxisTextService> axes;
    const QRectF* axisReserved = nullptr; // a label drawn on the price axis: ticks under it are left out
private:
    void submitOverlayLabels(const ChartFrame&, LayerNodeContext&);
    void submitEmptyLabels(const ChartFrame&, LayerNodeContext&);
    QRectF preparePause(const ChartFrame&, LayerNodeContext&);
    QSGSimpleRectNode* pauseBackground_ = nullptr;
    std::vector<ChartGlyphInstance> emptyGlyphs_;
    std::vector<QRectF> heatmapOcclusion_;
    std::mutex candleMutex_;
    std::vector<CandleBar> captureCandles_, pendingCandles_, candles_;
    std::vector<CandleBar> filledCandles_; // GUI scratch retained across viewport changes
    int64_t pendingEnd_ = 0, candleEnd_ = 0;
    bool candlePending_ = false;
    bool candleCaptureEnabled_ = false;
    bool labelCandles_ = false, visible_ = false, footprintEnabled_ = false;
    int candleStyle_ = 0, wickWidth_ = 1;
    double fraction_ = 0.85, maxBody_ = 71, opacity_ = 1;
    std::vector<QRectF> strokes_;
    void fillQuietBars(int64_t start, int64_t end, int64_t tf);
    bool needsCandleStrokes(const ChartFrame&) const;
    void prepareStrokes(const ChartFrame&);
    uint64_t candleRefreshCount_ = 0;
    ChartViewController* candleView_ = nullptr;
    CandleBufferSource* candleSource_ = nullptr;
    HeatmapLayer& heatmap_;
    LadderLayer& ladder_;
    FootprintCellsLayer& footprint_;
};
} // namespace chart
