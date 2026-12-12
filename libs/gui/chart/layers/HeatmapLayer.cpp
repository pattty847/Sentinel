#include "chart/layers/HeatmapLayer.hpp"
#include "chart/layers/RenderSequence.hpp"
#include "chart/core/ChartFrame.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "render/ChartTextRenderer.hpp"
#include "SentinelLogging.hpp"
#include <QSGOpacityNode>
#include <QQuickWindow>

namespace chart {
HeatmapLayer::HeatmapLayer() = default;
HeatmapLayer::~HeatmapLayer() = default;
void HeatmapLayer::initialize() {
    gpu = std::make_unique<heatmap::gpu::HeatmapGpuLayer>();
    QObject::connect(gpu.get(), &heatmap::gpu::HeatmapGpuLayer::frameRequested, gpu.get(),
                     [this] { if (queueUpdate) queueUpdate(); });
    tileStats_ = gpu->tileStatsPtr();
}
void HeatmapLayer::onRootRebuilt() {
    gate_ = nullptr;
    tile_ = nullptr;
    prepared_ = false;
    m_gpuLabelsIncomplete.store(false);
    m_gpuLabelSignature.store(0);
    m_heatmapLabelGlyphs.clear();
    if (gpu) gpu->retireFrame();
}
QSGNode* HeatmapLayer::createContainer() {
    gate_ = new QSGOpacityNode();
    gate_->setOpacity(0);
    return gate_;
}
void HeatmapLayer::updateNodes(const ChartFrame& sync, LayerNodeContext&) {
    if (!gpu) return;
    const auto& frame = sync.context;
    const auto& cam = frame.raster;
    heatmap::gpu::HeatmapTileNode::Frame tileFrame;
    std::optional<heatmap::gpu::ViewWindow> binView;
    if (sync.binView) binView = heatmap::gpu::ViewWindow{sync.binView->timeLo, sync.binView->timeHi,
                                                      sync.binView->priceLo, sync.binView->priceHi};
    const heatmap::gpu::ViewWindow view{cam.drawnStartMs, cam.drawnEndMs, cam.drawnMinPrice, cam.drawnMaxPrice};
    // Source suspension releases residency. A transient drawn/bin rejection only
    // closes the gate: destroying an admitted source's tile would trigger GPU-loss builds.
    if (!gpu->admitFrame(frame.surfaceBounds, view, binView)) {
        if (tile_ && gpu->densitySuspended()) {
            gate_->removeChildNode(tile_);
            delete tile_;
            tile_ = nullptr;
            gpu->retireFrame();
        }
        if (gate_->opacity() != 0) {
            gate_->setOpacity(0);
            gpu->retireFrame(bool(tile_));
        }
        prepared_ = false;
        m_heatmapLabelGlyphs.clear();
        m_gpuLabelSerial = 0;
        m_gpuLabelSignature.store(0);
        m_gpuLabelsIncomplete.store(false);
        return;
    }
    prepared_ = prepareHeatmap(sync.drawHeatmap, cam.valid,
        [&](auto& target) {
            return gpu->prepareFrame(target, frame.surfaceBounds, view, sync.coverageGamma, binView);
        }, *gate_, [&](auto&& target) {
            if (!tile_) {
                tile_ = new heatmap::gpu::HeatmapTileNode(tileStats_);
                gate_->appendChildNode(tile_);
            }
            tile_->setFrame(std::move(target));
        }, tileFrame);
}
void HeatmapLayer::afterRendering() {
    finishHeatmapFrame(tileStats_, m_gpuLabelsIncomplete,
        [this] { if (prepared_ && tile_ && queueUpdate) queueUpdate(); },
        [this] { if (prepared_ && tile_ && queueLabelCheck) queueLabelCheck(); });
}
ChartTextRule HeatmapLayer::textRule() const { return gpu ? chart::textRule(gpu->settings()) : ChartTextRule{}; }
bool HeatmapLayer::labelsChangedSinceDraw() const {
    return gpu && gpu->labelSignature() != m_gpuLabelSignature.load();
}

void HeatmapLayer::submitLabels(const ChartFrame& snapshot, LayerNodeContext& context, std::span<const QRectF> cards) {
    const auto& frame = snapshot.context;
    const bool prepared = prepared_;
    if (m_heatmapLabelGlyphs.capacity() < heatmap::gpu::HeatmapLabelLayout::kMaxGlyphs)
        m_heatmapLabelGlyphs.reserve(heatmap::gpu::HeatmapLabelLayout::kMaxGlyphs);
    const auto labels = prepared && context.atlasReady && context.window ? gpu->labelsForFrame() : nullptr;
    m_gpuLabelSerial = labels ? labels->key.serial : 0;
    if (!labels) {
        m_heatmapLabelGlyphs.clear();
        m_gpuLabelSignature.store(0);
        // Held back by a transition: after the frame, check whether they can draw.
        m_gpuLabelsIncomplete.store(prepared && gpu->labelsPending());
        return;
    }
    // Only the columns showing the picture the labels describe (drawn last frame
    // and this frame's target: the node prepares after this layout).
    if (m_gpuLabelColumns.capacity() < heatmap::gpu::HeatmapGpuLayer::kMaxLabelCells)
        m_gpuLabelColumns.reserve(heatmap::gpu::HeatmapGpuLayer::kMaxLabelCells);
    const size_t matched = gpu->matchLabelColumns(*labels, m_gpuLabelColumns);
    const auto& settings = gpu->settings();
    heatmap::gpu::LabelStyle style;
    style.occlusion = cards;
    style.usd = settings.labelCurrency != "asset";
    style.currencySymbol = settings.labelCurrencySymbol;
    style.rule = chart::textRule(settings);
    style.window = {gpu->drawStyle().codeFloor, gpu->drawStyle().codeRange};
    style.tick = gpu->drawStyle().tick;
    style.palette = gpu->palette();
    m_gpuLabels.layout(labels, context.atlas, frame.mapping, frame.surfaceDpr, style,
                       m_heatmapLabelGlyphs, &m_gpuLabelColumns);
    const auto& st = m_gpuLabels.stats();
    m_gpuLabelSignature.store(heatmap::gpu::HeatmapGpuLayer::labelSignature(labels.get(), m_gpuLabelColumns, matched));
    m_gpuLabelsIncomplete.store(st.unmatched > 0);
    sLog_Probe("heatmap.labels.layout", "serial=" << labels->key.serial << " labels=" << st.labels
               << " glyphs=" << st.glyphs << " sizePx=" << st.sizePx << " form=" << st.form << " wanted=" << st.wanted << " hidden=" << st.hidden
               << " dropped=" << st.droppedBudget << " unmatched=" << st.unmatched << " matchedColumns=" << matched);
    context.text.submitGlyphs(m_heatmapLabelGlyphs, ChartTextRenderer::Priority::Low);
}
} // namespace chart
