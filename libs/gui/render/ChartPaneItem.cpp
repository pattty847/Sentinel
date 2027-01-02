#include "ChartPaneItem.hpp"
#include "PaneRenderSource.hpp"
#include "chart/layers/CvdLayer.hpp"
#include "chart/layers/FlowFooterLayer.hpp"
#include "chart/layers/RsiLayer.hpp"
#include "chart/layers/StockSessionLayer.hpp"
#include "chart/layers/VolumeBarLayer.hpp"
#include "chart/layers/CrosshairBadge.hpp"
#include "chart/layers/PaneTimeGuide.hpp"
#include "chart/layers/PaneFurniture.hpp"
#include "chart/core/CandleReadout.hpp"
#include "chart/core/PaneLayout.hpp"
#include "chart/core/PaneValueAxis.hpp"
#include "render/heatmap/HeatmapSettingsModel.hpp"
#include "FrameProfiler.hpp"
#include "SentinelLogging.hpp"
#include <QQuickWindow>
#include <array>

namespace chart_panes {
class Root;
struct Link {
    std::shared_ptr<PaneRenderSource> source;
    std::shared_ptr<chart::PaneValueAxis> axis;
    Root* root = nullptr;
    bool visible = true;
    void sync() const;
};
class Root final : public QSGNode {
public:
    Root(std::shared_ptr<Link> link, ChartPaneItem::Kind kind) : link_(std::move(link)), kind_(kind) {
        link_->root = this;
        if (kind == ChartPaneItem::Volume) {
            volume_ = std::make_unique<chart::VolumeBarLayer>(link_->source->volume);
            volumeLabels_ = std::make_unique<chart::PaneFurniture>();
            sessions_ = std::make_unique<chart::StockSessionLayer>(link_->source->sessions);
            appendChildNode(volume_->createContainer());
            appendChildNode(guide_.createRoot());
            appendChildNode(textRoot_ = text_.createRoot());
            return;
        }
        if (kind == ChartPaneItem::Cvd) cvd_ = std::make_unique<chart::CvdLayer>(link_->source->cvd);
        if (kind == ChartPaneItem::Footer) footer_ = std::make_unique<chart::FlowFooterLayer>(link_->source->cvd);
        if (kind == ChartPaneItem::Rsi) rsi_ = std::make_unique<chart::RsiLayer>(link_->source->rsi);
        layer_ = cvd_ ? static_cast<chart::IChartLayer*>(cvd_.get()) : rsi_ ? static_cast<chart::IChartLayer*>(rsi_.get()) : footer_.get();
        if (kind != ChartPaneItem::TimeAxis) appendChildNode(guideRoot_ = guide_.createRoot()); // over the data, under the text
        textRoot_ = text_.createRoot();
        appendChildNode(textRoot_);
        if (footer_) appendChildNode(readoutRoot_ = readoutText_.createRoot());
        if (kind == ChartPaneItem::TimeAxis) appendChildNode(time_.createRoot()); // above the tick labels
    }
    ~Root() override { if (link_->root == this) link_->root = nullptr; }
    bool uses(const std::shared_ptr<Link>& link, ChartPaneItem::Kind kind) const { return link_ == link && kind_ == kind; }
    void capture(QQuickWindow* window, const QRectF& bounds, double gutter) {
        window_ = window; bounds_ = bounds; gutter_ = gutter;
    }
    void sync() {
        const bool profile = FrameProfiler::enabled();
        if (profile) profiler_.beginFrame();
        const auto& source = *link_->source;
        auto plot = bounds_;
        plot.setWidth(source.mapping.surfaceBounds.width());
        auto frame = paneFrame(source.mapping, plot, gutter_);
        frame.context.itemBounds.setWidth(bounds_.width() - gutter_);
        if (profile) profiler_.mark(FrameProfiler::Context);
        if (volume_) {
            // The bar layer swaps its own snapshot and compares its complete
            // presentation key, independently of CVD and the text atlas.
            const auto& drawn = source.mapping.mapping.drawRect;
            frame.context.mapping.drawRect = {drawn.left(), plot.top(), drawn.width(), plot.height()};
            drawSessions(frame);
            if (volume_->render(frame, link_->axis.get())) ++draws_;
            drawVolumeLabels(frame.context, source.atlas);
        } else if (changed(frame, source)) draw(frame, source);
        if (footer_) drawFooterReadout(source);
        // Outside the pane's key: a moving pointer redraws no curve and no table.
        guide_.sync(source.crosshairTime, plot, frame.context.surfaceDpr);
        if (profile) {
            profiler_.mark(FrameProfiler::TextEnd);
            const auto report = profiler_.endFrame();
            if (!report.isEmpty()) sLog_Render(report << " pane=" << name());
        }
    }
    uint64_t drawCount() const { return draws_; }
    const chart::CvdLayer* cvd() const { return cvd_.get(); }
    const chart::RsiLayer* rsi() const { return rsi_.get(); }
    const chart::FlowFooterLayer* footer() const { return footer_.get(); }
private:
    struct VolumeLabelKey {
        chart::PaneValueMap map;
        QRectF plot, gutter;
        qint64 atlas;
        bool operator==(const VolumeLabelKey&) const = default;
    };
    // The price plot's stock hours, behind the bars.
    void drawSessions(const chart::ChartFrame& frame) {
        sessions_->sync(frame);
        if (!sessions_->mesh())
            if (auto* node = sessions_->createContainer()) prependChildNode(node);
        sessions_->render(frame);
    }
    void drawVolumeLabels(const FrameContext& frame, const ChartTextAtlas& atlas) {
        const QRectF gutter{frame.itemBounds.right(), bounds_.top(), gutter_, bounds_.height()};
        const VolumeLabelKey next{link_->axis->drawn(), frame.surfaceBounds, gutter, atlas.image().cacheKey()};
        if (next == volumeKey_) return;
        volumeKey_ = next;
        text_.beginFrame(textRoot_, window_, atlas);
        volumeLabels_->volumeLabels(next.plot, gutter, next.map, text_, atlas);
        text_.endFrame();
    }
    struct Key {
        QRectF bounds;
        double gutter, plotWidth;
        qint64 atlas, timeframe;
        uint64_t revision;
        chart::CvdPresentation look;
        std::array<double, 6> time;
        chart::crosshair::TimeReadout crosshair;
        uint64_t axis;
        bool valid;
        bool operator==(const Key&) const = default;
    };
    bool changed(const chart::ChartFrame& frame, const PaneRenderSource& source) {
        // Only what this kind draws: RSI data never redraws the CVD pane, nor the other way round.
        if (rsi_) source.rsi->sync(); else source.cvd->sync();
        const auto& cam = frame.context.raster;
        const bool timeAxis = kind_ == ChartPaneItem::TimeAxis;
        const bool readsCursor = timeAxis || cvd_ || rsi_;
        const Key next{bounds_, gutter_, frame.context.surfaceBounds.width(), source.atlas.image().cacheKey(),
            frame.context.time.activeTimeframeMs, timeAxis ? source.timeText->revision : rsi_ ? source.rsi->revision() : source.cvd->revision(),
            timeAxis || rsi_ ? chart::CvdPresentation{} : source.cvd->presentation(),
            {cam.leftF, cam.colPxF, double(cam.tfMs), cam.dpr, cam.drawnStartMs, cam.drawnEndMs},
            readsCursor ? source.crosshairTime : chart::crosshair::TimeReadout{}, link_->axis->revision(), cam.valid};
        if (draws_ && next == key_) return false;
        key_ = next;
        return true;
    }
    const char* name() const {
        if (volume_) return "volume";
        return kind_ == ChartPaneItem::Cvd ? "cvd" : rsi_ ? "rsi" : kind_ == ChartPaneItem::Footer ? "footer" : "timeAxis";
    }
    void draw(const chart::ChartFrame& frame, const PaneRenderSource& source) {
        ++draws_;
        text_.beginFrame(textRoot_, window_, source.atlas);
        if (layer_) {
            if (cvd_) cvd_->setInteraction(source.crosshairTime, link_->axis.get());
            if (rsi_) rsi_->setInteraction(source.crosshairTime, link_->axis.get());
            layer_->sync(frame);
            if (!container_) {
                container_ = layer_->createContainer();
                if (container_) insertChildNodeBefore(container_, guideRoot_);
            }
            chart::LayerNodeContext context{window_, container_, text_, source.atlas, source.atlas.isBuilt()};
            if (container_) layer_->updateNodes(frame, context);
            if (cvd_) cvd_->submitLabels(frame, context);
            if (rsi_) rsi_->submitLabels(frame, context);
            if (footer_) footer_->submitLabels(frame, context);
        } else {
            drawCrosshairTime(frame, source); // first: the labels make room for a candle's badge
            // The gutter is the part of the row under the corner buttons: no label reaches it.
            source.timeText->submit(text_, source.atlas, bounds_.adjusted(0, 0, -gutter_, 0),
                                    source.crosshairTime.onBar ? time_.pill() : QRectF());
        }
        text_.endFrame();
    }
    // The footer's one moving line has its own small text nodes: resubmitting the table's text, whose
    // buckets hold room for every column, would upload all of that room on each pointer move.
    void drawFooterReadout(const PaneRenderSource& source) {
        if (readoutDraws_ == draws_ && readoutCursor_ == source.crosshairTime) return;
        readoutDraws_ = draws_; readoutCursor_ = source.crosshairTime;
        readoutText_.beginFrame(readoutRoot_, window_, source.atlas);
        footer_->submitReadout(source.crosshairTime, source.atlas, readoutText_);
        readoutText_.endFrame();
    }
    // The crosshair's time under the vertical guide, centred on it in the axis and kept
    // wholly over the plot's width; an axis too narrow for the date drops it (time first).
    void drawCrosshairTime(const chart::ChartFrame& frame, const PaneRenderSource& source) {
        const auto& readout = source.crosshairTime;
        if (!readout.shown) return time_.hide(window_, source.atlas);
        float scale = 1;
        {
            std::lock_guard lock(source.timeText->mutex);
            scale = source.timeText->scale;
        }
        const double left = bounds_.left(), width = frame.context.itemBounds.width();
        QSizeF size;
        for (const bool brief : {false, true}) {
            char text[chart::crosshair::kTextCap];
            const int64_t precision = brief ? readout.timeframeMs : readout.precisionMs();
            const int length = chart::crosshair::formatTime(readout.timeMs, precision, readout.offsetSeconds, text, brief);
            size = time_.measure(source.atlas, {text, size_t(length)}, scale);
            if (size.width() <= width) break;
        }
        if (size.isEmpty()) return time_.hide(window_, source.atlas);
        const double x = chart::crosshair::clampedStart(left + readout.x, size.width(), left, left + width);
        const double y = std::max(bounds_.top(), bounds_.center().y() - size.height() / 2);
        time_.show(window_, source.atlas, {QPointF(x, y), size}, frame.context.surfaceDpr);
    }
    std::shared_ptr<Link> link_;
    ChartPaneItem::Kind kind_;
    std::unique_ptr<chart::CvdLayer> cvd_;
    std::unique_ptr<chart::RsiLayer> rsi_;
    std::unique_ptr<chart::FlowFooterLayer> footer_;
    std::unique_ptr<chart::VolumeBarLayer> volume_;
    std::unique_ptr<chart::PaneFurniture> volumeLabels_;
    std::unique_ptr<chart::StockSessionLayer> sessions_;
    VolumeLabelKey volumeKey_{};
    chart::IChartLayer* layer_ = nullptr;
    QSGNode* container_ = nullptr;
    ChartTextRenderer text_;
    QSGNode* textRoot_ = nullptr;
    ChartTextRenderer readoutText_;
    QSGNode* readoutRoot_ = nullptr;
    uint64_t readoutDraws_ = 0;
    chart::crosshair::TimeReadout readoutCursor_;
    chart::CrosshairBadge time_;
    chart::PaneTimeGuide guide_;
    QSGNode* guideRoot_ = nullptr;
    QQuickWindow* window_ = nullptr;
    QRectF bounds_;
    double gutter_ = 0;
    FrameProfiler profiler_;
    Key key_{};
    uint64_t draws_ = 0;
};
void Link::sync() const { if (root && visible) root->sync(); }
uint64_t drawCount(const QSGNode* node) { return static_cast<const Root*>(node)->drawCount(); }
const chart::CvdLayer* cvdLayer(const QSGNode* node) { return static_cast<const Root*>(node)->cvd(); }
const chart::RsiLayer* rsiLayer(const QSGNode* node) { return static_cast<const Root*>(node)->rsi(); }
const chart::FlowFooterLayer* footerLayer(const QSGNode* node) { return static_cast<const Root*>(node)->footer(); }
} // namespace chart_panes

ChartPaneItem::ChartPaneItem(QQuickItem* parent) : QQuickItem(parent), link_(std::make_shared<chart_panes::Link>()),
    axis_(std::make_shared<chart::PaneValueAxis>()) {
    link_->axis = axis_;
    setFlag(ItemHasContents, true);
    setClip(true);
    connect(this, &QQuickItem::windowChanged, this, [this] { connectWindow(); });
    connect(this, &QQuickItem::visibleChanged, this, [this] {
        link_->visible = isVisible();
        if (!isVisible()) hoverEnd(); // a hidden item gets no leave event
    });
    if (window()) connectWindow();
}
ChartPaneItem::~ChartPaneItem() {
    disconnect(this, nullptr, this, nullptr);
    disconnect(destroyed_);
    disconnect(sync_);
}
void ChartPaneItem::setMappingProvider(QObject* provider) {
    if (provider_ == provider) return;
    disconnect(destroyed_);
    provider_ = provider;
    connectWindow();
    if (provider) destroyed_ = connect(provider, &QObject::destroyed, this, [this] {
        provider_ = nullptr;
        connectWindow();
        emit mappingProviderChanged();
    });
    emit mappingProviderChanged();
}
void ChartPaneItem::setKind(Kind kind) {
    if (kind_ == kind) return;
    kind_ = kind;
    syncScaleMemory(false);
    update(); emit kindChanged();
}
int ChartPaneItem::paneId() const {
    using Layout = chart::PaneLayout;
    switch (kind_) {
    case Cvd: return Layout::kCvd;
    case Footer: return Layout::kFooter;
    case Volume: return Layout::kVolume;
    case Rsi: return Layout::kRsi;
    case TimeAxis: return 0;
    }
    return 0;
}
void ChartPaneItem::setSettingsModel(QObject* model) {
    if (settings_ == model) return;
    settings_ = model;
    syncScaleMemory(false);
    emit settingsModelChanged();
}
void ChartPaneItem::setSymbol(const QString& symbol) {
    if (symbol_ == symbol) return;
    symbol_ = symbol;
    syncScaleMemory(false);
    emit symbolChanged();
}
void ChartPaneItem::setTimeframeMs(qint64 timeframe) {
    if (timeframeMs_ == timeframe) return;
    timeframeMs_ = timeframe;
    syncScaleMemory(false);
    emit timeframeMsChanged();
}
QString ChartPaneItem::volumeUnit() const { return chart::candle_readout::baseUnit(symbol_); }
void ChartPaneItem::syncScaleMemory(bool save) {
    using Store = heatmap::HeatmapSettingsStore;
    if (kind_ != Volume && kind_ != Rsi) return;
    auto* model = qobject_cast<heatmap::HeatmapSettingsModel*>(settings_.data());
    const auto field = kind_ == Volume ? Store::PaneAxis::Volume : Store::PaneAxis::Rsi;
    const Store::ScaleKey key{model ? model->chartId() : QString(), symbol_, timeframeMs_, field};
    if (save) {
        if (model) model->store().savePaneScale(key, axis_->remembered(kind_ == Volume));
        return;
    }
    scaling_ = false;
    const bool automatic = valueAutomatic();
    axis_->restore(model ? model->store().loadPaneScale(key) : chart::PaneValueRange{}, kind_ == Volume);
    update();
    if (automatic != valueAutomatic()) emit valueAutomaticChanged();
}
void ChartPaneItem::setGutterWidth(double width) {
    if (!std::isfinite(width) || width < 0 || width == gutter_) return;
    gutter_ = width; update(); emit gutterWidthChanged();
}
void ChartPaneItem::connectWindow() {
    disconnect(sync_);
    link_ = std::make_shared<chart_panes::Link>();
    link_->axis = axis_;
    if (auto* provider = dynamic_cast<ITimeAxisMappingProvider*>(provider_.data()))
        link_->source = provider->paneRenderSource();
    link_->visible = isVisible();
    if (window()) sync_ = connect(window(), &QQuickWindow::afterSynchronizing, window(),
                                 [link = link_] { link->sync(); }, Qt::DirectConnection);
    update();
}
bool ChartPaneItem::valueAutomatic() const { return axis_->automatic(); }
void ChartPaneItem::beginValueScale(double y) { axis_->begin(y, kind_ == Volume); }
void ChartPaneItem::scaleValueTo(double y) {
    const bool automatic = axis_->automatic();
    if (!axis_->drag(y)) return;
    scaling_ = true;
    update();
    if (automatic) emit valueAutomaticChanged();
}
void ChartPaneItem::endValueScale() {
    axis_->end();
    if (scaling_) syncScaleMemory(true);
    scaling_ = false;
}
void ChartPaneItem::stepValueScale(bool zoomIn) {
    const bool automatic = valueAutomatic();
    if (!axis_->step(zoomIn, kind_ == Volume)) return;
    syncScaleMemory(true);
    update();
    if (automatic) emit valueAutomaticChanged();
}
void ChartPaneItem::resetValueScale() {
    if (!axis_->reset()) return;
    scaling_ = false;
    syncScaleMemory(true);
    update();
    emit valueAutomaticChanged();
}
void ChartPaneItem::hoverAt(double x, double y) {
    if (auto* provider = dynamic_cast<ITimeAxisMappingProvider*>(provider_.data()))
        provider->setPaneCursor(this, x, isVisible() && y >= 0 && y < height());
}
void ChartPaneItem::hoverEnd() {
    if (auto* provider = dynamic_cast<ITimeAxisMappingProvider*>(provider_.data())) provider->setPaneCursor(this, 0, false);
}
QString ChartPaneItem::coverageDetail() const {
    if (kind_ != Cvd || !link_->source) return {};
    const auto& shown = link_->source->cvd->presentation();
    if (!shown.hasData || shown.dataReset != shown.reset) return {};
    auto text = QString::fromLatin1(shown.label.data());
    if (text.endsWith(QLatin1String("loaded")))
        text += QStringLiteral("\nPartial: earlier trades of this period are not loaded");
    return text;
}
QSGNode* ChartPaneItem::updatePaintNode(QSGNode* node, UpdatePaintNodeData*) {
    auto* root = static_cast<chart_panes::Root*>(node);
    if (root && !root->uses(link_, kind_)) { delete root; root = nullptr; }
    if (!link_->source) return root;
    if (!root) root = new chart_panes::Root(link_, kind_);
    root->capture(window(), boundingRect(), gutter_);
    return root;
}
