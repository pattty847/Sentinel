#pragma once
#include "chart/feeds/NowBookFeed.hpp"
#include "chart/layers/IChartLayer.hpp"
#include "render/heatmap/MarketTime.hpp"
#include "render/heatmap/HeatmapLabelLayout.hpp"
#include "chart/core/ChartTextRule.hpp"
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>

class QSGOpacityNode;
class QSGSimpleRectNode;
struct Trade;
namespace heatmap::gpu { class HeatmapGpuLayer; class HeatmapTileNode; struct HeatmapTileStats; }
namespace chart_raster { struct RasterCamera; }
namespace chart {
class ChartViewController;
// What the live book does not know of the prices in view, from its wholly known rows
// [knownLo, knownHi) (none: knownHi <= knownLo). Nothing rests below zero, so that space is
// never unknown.
struct UnknownBook { bool all = false, above = false, below = false; };
inline UnknownBook unknownBook(double knownLo, double knownHi, double drawnLo, double drawnHi) {
    if (!(drawnHi > 0)) return {};
    const double lo = drawnLo > 0 ? drawnLo : 0;
    if (!(knownHi > knownLo) || !(knownHi > lo) || !(knownLo < drawnHi)) return {true, false, false};
    return {false, knownHi < drawnHi, knownLo > lo};
}

class HeatmapLayer final : public IChartLayer {
public:
    HeatmapLayer();
    ~HeatmapLayer() override;
    void initialize();
    void bindView(ChartViewController& view); // below 1m a followed view moves with the open bucket
    std::string_view name() const override { return "heatmap"; }
    void onRootRebuilt() override;
    QSGNode* createContainer() override;
    void updateNodes(const ChartFrame&, LayerNodeContext&) override;
    void afterRendering() override;
    void submitLabels(const ChartFrame&, LayerNodeContext&, std::span<const QRectF> cards = {}, std::span<const QRectF> candles = {});
    bool labelsChangedSinceDraw() const;
    std::unique_ptr<heatmap::gpu::HeatmapGpuLayer> gpu;
    NowBookFeed nowBook;
    // GUI thread. True: the now column needs a frame.
    bool publishBook(const LiveOrderBook& book);
    bool noteTrade(const Trade& trade); // of the chart's symbol
    std::function<void()> queueUpdate, queueLabelCheck;
    const auto& labelLayout() const { return m_gpuLabels; }
    const auto& labelGlyphs() const { return m_heatmapLabelGlyphs; }
    uint64_t labelSerial() const { return m_gpuLabelSerial; }
    // The chart text rule of this chart's settings (render thread, GUI blocked).
    ChartTextRule textRule() const;
private:
    struct OpenBucket {
        int64_t fromMs = 0, tfMs = 0;
        bool confirmed = false, bookOnly = false, inView = false;
    };
    struct Notice {
        size_t card = 0; // which of noticeCards_
        QString text;
        double right = 0, y = 0;
        bool above = false;
    };
    static constexpr size_t kHistoryCard = 2;
    std::optional<OpenBucket> openBucket(const chart_raster::RasterCamera&) const;
    // Says in the pane where the heatmap is blank because nothing is known there.
    void submitNowNotice(const ChartFrame&, LayerNodeContext&);
    void addNotice(const Notice&, const ChartFrame&, LayerNodeContext&);
    void addBookNotices(bool confirmed, const ChartFrame&, LayerNodeContext&);
    void addHistoryNotice(const OpenBucket&, const ChartFrame&, LayerNodeContext&);
    std::shared_ptr<heatmap::gpu::HeatmapTileStats> tileStats_;
    QSGOpacityNode* gate_ = nullptr;
    heatmap::gpu::HeatmapTileNode* tile_ = nullptr;
    bool prepared_ = false;
    struct LabelWindow {
        int64_t column, tfMs;
        double tick, bottom, top;
    };
    bool canLabelBook(const std::optional<OpenBucket>&, const chart_raster::RasterCamera&, double tick) const;
    bool bookLabelsMatch(const LabelWindow&, const std::shared_ptr<const heatmap::LabelCells>&,
                         const std::shared_ptr<const heatmap::gpu::NowBook>&) const;
    void fillBookColumn(heatmap::LabelCells&, const heatmap::gpu::NowBook&, double tick);
    std::shared_ptr<const heatmap::LabelCells> bookLabels(
        const std::shared_ptr<const heatmap::LabelCells>& history, const chart_raster::RasterCamera& cam);
    std::shared_ptr<const heatmap::LabelCells> history_, bookLabels_;
    std::shared_ptr<const heatmap::gpu::NowBook> book_;
    std::vector<std::array<double, 2>> sums_;
    std::vector<uint32_t> words_;
    int64_t bookBucket_ = 0;
    heatmap::gpu::MarketMoment market_; // of the frame being synced
    std::vector<ChartGlyphInstance> noticeGlyphs_;
    std::array<QSGSimpleRectNode*, 3> noticeCards_{}; // children of gate_
    std::vector<ChartGlyphInstance> m_heatmapLabelGlyphs;
    heatmap::gpu::HeatmapLabelLayout m_gpuLabels;
    uint64_t m_gpuLabelSerial = 0;
    std::vector<uint8_t> m_gpuLabelColumns;
    std::atomic<uint64_t> m_gpuLabelSignature{0};
    std::atomic<bool> m_gpuLabelsIncomplete{false};
};
} // namespace chart
