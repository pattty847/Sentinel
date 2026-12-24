#include "chart/layers/CrosshairLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include "render/PaneRenderSource.hpp"
#include "themes/ThemePalette.hpp"
#include <QSGGeometryNode>
#include <QSGOpacityNode>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

namespace chart {
namespace {
constexpr int kQuadVertices = 6;
constexpr double kGuideAlpha = 0.6; // of the dim text role: subtle over the heatmap

using Vertex = QSGGeometry::ColoredPoint2D;

// One axis-aligned quad, logical px.
Vertex* quad(Vertex* v, float x0, float x1, float y0, float y1, const uchar (&rgba)[4]) {
    const float xs[kQuadVertices] = {x0, x1, x0, x0, x1, x1}, ys[kQuadVertices] = {y0, y0, y1, y1, y0, y1};
    for (int i = 0; i < kQuadVertices; ++i) v[i].set(xs[i], ys[i], rgba[0], rgba[1], rgba[2], rgba[3]);
    return v + kQuadVertices;
}
} // namespace

void CrosshairLayer::onRootRebuilt() {
    container_ = nullptr;
    gate_ = nullptr;
    mesh_ = nullptr;
    price_.onRootRebuilt();
    drawn_ = {};
    plot_ = {};
    badge_ = {};
}

QSGNode* CrosshairLayer::createContainer() {
    container_ = new QSGNode;
    gate_ = new QSGOpacityNode;
    gate_->setOpacity(0.0);
    mesh_ = CrosshairBadge::colouredMesh(kQuadVertices);
    gate_->appendChildNode(mesh_);
    container_->appendChildNode(gate_);
    container_->appendChildNode(price_.createRoot());
    return container_;
}

void CrosshairLayer::sync(const ChartFrame& frame) {
    const auto& cam = frame.context.raster;
    next_ = crosshair::place(cam, enabled_ ? pointer_ : crosshair::Pointer{}, cam.widthDev, cam.heightDev);
    nextPlot_ = {cam.widthDev, cam.heightDev, cam.dpr};
    float scale = 1;
    int column = 0;
    {
        std::lock_guard lock(panes_.timeText->mutex);
        scale = panes_.timeText->scale; // the axis labels' scale
        column = panes_.timeText->priceColumnPx;
    }
    const auto& bounds = frame.context.itemBounds;
    nextBadge_ = {next_, badgeTick(cam), format_, scale, bounds.width() + frame.context.rightGutterPx, double(column), bounds.height()};
    panes_.crosshairTime = next_.shown ? timeReadout(frame) : crosshair::TimeReadout{};
}

// Tick candles have no heatmap to supply a price tick. The rows are then one pixel of the
// span, an arbitrary fraction: read the price to the decimal place it resolves.
double CrosshairLayer::badgeTick(const chart_raster::RasterCamera& cam) const {
    if (!executions_.active || cam.tickSupplied || !(cam.tick > 0)) return cam.tick;
    return std::pow(10.0, std::floor(std::log10(cam.tick)));
}

crosshair::TimeReadout CrosshairLayer::timeReadout(const ChartFrame& frame) const {
    double timeMs = next_.timeMs;
    int64_t precisionMs = frame.context.time.activeTimeframeMs;
    if (executions_.active) {
        const auto exchangeMs = executions_.at(next_.timeMs);
        if (!exchangeMs) return {};
        timeMs = double(*exchangeMs);
        precisionMs = 1;
    }
    return {true, (next_.xDev + 0.5) / frame.context.raster.dpr, timeMs, precisionMs, zone_.offsetAt(timeMs)};
}

void CrosshairLayer::updateNodes(const ChartFrame&, LayerNodeContext& context) {
    if (!container_) return;
    if (!next_.shown) {
        if (drawn_.shown) gate_->setOpacity(0.0);
        price_.hide(context.window, context.atlas);
        drawn_ = next_;
        badge_ = {};
        return;
    }
    // The readout moves with the camera; the guides only with the pointer or the plot.
    const bool moved = !drawn_.shown || next_.xDev != drawn_.xDev || next_.yDev != drawn_.yDev;
    if (moved || nextPlot_ != plot_) placeGuides(nextPlot_);
    if (!drawn_.shown) gate_->setOpacity(1.0);
    drawn_ = next_;
    if (nextBadge_ != badge_ || !price_.shown()) placePrice(nextBadge_, context);
}

// A dashed row and column through the pointer's device pixel. The dash pattern starts
// at the plot's top-left, so the dashes never crawl as the pointer moves.
void CrosshairLayer::placeGuides(const Plot& plot) {
    const auto d = crosshair::dashes(plot.dpr);
    const int quads = d.count(plot.widthDev) + d.count(plot.heightDev);
    auto* geometry = mesh_->geometry();
    if (plot != plot_) {
        geometry->allocate(std::max(1, quads) * kQuadVertices);
        std::memset(geometry->vertexData(), 0, size_t(geometry->vertexCount()) * sizeof(Vertex));
        plot_ = plot;
        ++meshBuilds_;
    }
    const QColor c = theme::text3();
    const uchar a = uchar(255 * kGuideAlpha);
    const uchar rgba[4] = {uchar(c.red() * kGuideAlpha), uchar(c.green() * kGuideAlpha), uchar(c.blue() * kGuideAlpha), a};
    const float dpr = float(plot.dpr);
    const float rowTop = float(next_.yDev) / dpr, rowBottom = float(next_.yDev + 1) / dpr;
    const float colLeft = float(next_.xDev) / dpr, colRight = float(next_.xDev + 1) / dpr;
    auto* v = geometry->vertexDataAsColoredPoint2D();
    for (int at = 0; at < plot.widthDev; at += d.stepDev())
        v = quad(v, float(at) / dpr, float(std::min(at + d.dashDev, plot.widthDev)) / dpr, rowTop, rowBottom, rgba);
    for (int at = 0; at < plot.heightDev; at += d.stepDev())
        v = quad(v, colLeft, colRight, float(at) / dpr, float(std::min(at + d.dashDev, plot.heightDev)) / dpr, rgba);
    geometry->markVertexDataDirty();
    mesh_->markDirty(QSGNode::DirtyGeometry);
    ++vertexWrites_;
}

// The price at the pointer, left-aligned in the price axis column on the horizontal
// guide's row, kept wholly inside the price plot's height. A price wider than the column
// (a fine tick's digits) extends inward over the plot so every digit shows; a scaled
// symbol's badge stays above the unit tag at the axis' bottom.
void CrosshairLayer::placePrice(const BadgeKey& key, LayerNodeContext& context) {
    badge_ = key;
    if (!context.atlasReady) return price_.hide(context.window, context.atlas);
    const int length = crosshair::formatPrice(key.guides.price, key.tick, key.format.unit, text_);
    const QSizeF size = price_.measure(context.atlas, {text_, size_t(length)}, key.scale);
    if (size.isEmpty()) return price_.hide(context.window, context.atlas);
    const double dpr = plot_.dpr > 0 ? plot_.dpr : 1;
    const double centre = (key.guides.yDev + 0.5) / dpr;
    const double bottom = key.plotHeight - (key.format.unit.scaled() ? kUnitTagReservePx : 0);
    const double top = crosshair::clampedStart(centre, size.height(), 0, bottom);
    double left = key.axisLeft + 1;
    if (key.axisWidth > 0) left = std::min(left, key.axisLeft + key.axisWidth - 1 - size.width());
    price_.show(context.window, context.atlas, {QPointF(left, top), size}, dpr);
}
} // namespace chart
