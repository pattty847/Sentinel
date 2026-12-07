#include "ChartPaneItem.hpp"
#include "PaneRenderSource.hpp"
#include "chart/layers/CvdLayer.hpp"
#include "chart/layers/FlowFooterLayer.hpp"
#include "FrameProfiler.hpp"
#include "SentinelLogging.hpp"
#include <QQuickWindow>
#include <array>

namespace chart_panes {
class Root;
struct Link {
    std::shared_ptr<PaneRenderSource> source;
    Root* root = nullptr;
    bool visible = true;
    void sync() const;
};
class Root final : public QSGNode {
public:
    Root(std::shared_ptr<Link> link, ChartPaneItem::Kind kind) : link_(std::move(link)), kind_(kind) {
        link_->root = this;
        if (kind == ChartPaneItem::Cvd) cvd_ = std::make_unique<chart::CvdLayer>(link_->source->cvd);
        if (kind == ChartPaneItem::Footer) footer_ = std::make_unique<chart::FlowFooterLayer>(link_->source->cvd);
        layer_ = cvd_ ? static_cast<chart::IChartLayer*>(cvd_.get()) : footer_.get();
        textRoot_ = text_.createRoot();
        appendChildNode(textRoot_);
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
        if (changed(frame, source)) draw(frame, source);
        if (profile) {
            profiler_.mark(FrameProfiler::TextEnd);
            const auto report = profiler_.endFrame();
            if (!report.isEmpty()) sLog_Render(report << " pane=" << name());
        }
    }
    uint64_t drawCount() const { return draws_; }
private:
    struct Key {
        QRectF bounds;
        double gutter, plotWidth;
        qint64 atlas, timeframe;
        uint64_t revision;
        chart::CvdPresentation look;
        std::array<double, 6> time;
        bool valid;
        bool operator==(const Key&) const = default;
    };
    bool changed(const chart::ChartFrame& frame, const PaneRenderSource& source) {
        source.cvd->sync();
        const auto& cam = frame.context.raster;
        const bool timeAxis = kind_ == ChartPaneItem::TimeAxis;
        const Key next{bounds_, gutter_, frame.context.surfaceBounds.width(), source.atlas.image().cacheKey(),
            frame.context.time.activeTimeframeMs, timeAxis ? source.timeText->revision : source.cvd->revision(),
            timeAxis ? chart::CvdPresentation{} : source.cvd->presentation(),
            {cam.leftF, cam.colPxF, double(cam.tfMs), cam.dpr, cam.drawnStartMs, cam.drawnEndMs}, cam.valid};
        if (draws_ && next == key_) return false;
        key_ = next;
        return true;
    }
    const char* name() const {
        return kind_ == ChartPaneItem::Cvd ? "cvd" : kind_ == ChartPaneItem::Footer ? "footer" : "timeAxis";
    }
    void draw(const chart::ChartFrame& frame, const PaneRenderSource& source) {
        ++draws_;
        text_.beginFrame(textRoot_, window_, source.atlas);
        if (layer_) {
            layer_->sync(frame);
            if (!container_) {
                container_ = layer_->createContainer();
                if (container_) insertChildNodeBefore(container_, textRoot_);
            }
            chart::LayerNodeContext context{window_, container_, text_, source.atlas, source.atlas.isBuilt()};
            if (container_) layer_->updateNodes(frame, context);
            if (cvd_) cvd_->submitLabels(frame, context);
            if (footer_) footer_->submitLabels(frame, context);
        } else source.timeText->submit(text_, source.atlas, bounds_);
        text_.endFrame();
    }
    std::shared_ptr<Link> link_;
    ChartPaneItem::Kind kind_;
    std::unique_ptr<chart::CvdLayer> cvd_;
    std::unique_ptr<chart::FlowFooterLayer> footer_;
    chart::IChartLayer* layer_ = nullptr;
    QSGNode* container_ = nullptr;
    ChartTextRenderer text_;
    QSGNode* textRoot_;
    QQuickWindow* window_ = nullptr;
    QRectF bounds_;
    double gutter_ = 0;
    FrameProfiler profiler_;
    Key key_{};
    uint64_t draws_ = 0;
};
void Link::sync() const { if (root && visible) root->sync(); }
uint64_t drawCount(const QSGNode* node) { return static_cast<const Root*>(node)->drawCount(); }
} // namespace chart_panes

ChartPaneItem::ChartPaneItem(QQuickItem* parent) : QQuickItem(parent), link_(std::make_shared<chart_panes::Link>()) {
    setFlag(ItemHasContents, true);
    setClip(true);
    connect(this, &QQuickItem::windowChanged, this, [this] { connectWindow(); });
    connect(this, &QQuickItem::visibleChanged, this, [this] { link_->visible = isVisible(); });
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
    kind_ = kind; update(); emit kindChanged();
}
void ChartPaneItem::setGutterWidth(double width) {
    if (!std::isfinite(width) || width < 0 || width == gutter_) return;
    gutter_ = width; update(); emit gutterWidthChanged();
}
void ChartPaneItem::connectWindow() {
    disconnect(sync_);
    link_ = std::make_shared<chart_panes::Link>();
    if (auto* provider = dynamic_cast<ITimeAxisMappingProvider*>(provider_.data()))
        link_->source = provider->paneRenderSource();
    link_->visible = isVisible();
    if (window()) sync_ = connect(window(), &QQuickWindow::afterSynchronizing, window(),
                                 [link = link_] { link->sync(); }, Qt::DirectConnection);
    update();
}
QSGNode* ChartPaneItem::updatePaintNode(QSGNode* node, UpdatePaintNodeData*) {
    auto* root = static_cast<chart_panes::Root*>(node);
    if (root && !root->uses(link_, kind_)) { delete root; root = nullptr; }
    if (!link_->source) return root;
    if (!root) root = new chart_panes::Root(link_, kind_);
    root->capture(window(), boundingRect(), gutter_);
    return root;
}
