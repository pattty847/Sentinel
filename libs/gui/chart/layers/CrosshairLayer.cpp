#include "chart/layers/CrosshairLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/core/FootprintLod.hpp"
#include "chart/core/PriceAxisLabel.hpp"
#include "render/CandlePixelGeometry.hpp"
#include "render/PaneRenderSource.hpp"
#include "chart/layers/PaneTimeGuide.hpp"
#include <QSGGeometryNode>
#include <QSGOpacityNode>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

namespace chart {
namespace {
constexpr int kQuadVertices = 6;

using Vertex = QSGGeometry::ColoredPoint2D;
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
    standOnCandle(frame);
    nextPlot_ = {cam.widthDev, cam.heightDev, cam.dpr};
    float scale = 1;
    int column = 0;
    {
        std::lock_guard lock(panes_.timeText->mutex);
        scale = panes_.timeText->scale; // the axis labels' scale
        column = panes_.timeText->priceColumnPx;
    }
    const auto& bounds = frame.context.itemBounds;
    nextBadge_ = {next_, badgeTick(cam), format_, scale, bounds.width() + frame.context.rightGutterPx, double(column), bounds.height(),
                  axisReserved ? *axisReserved : QRectF()};
    panes_.crosshairTime = next_.shown ? timeReadout(frame) : crosshair::TimeReadout{};
}

void CrosshairLayer::standOnCandle(const ChartFrame& frame) {
    const auto& cam = frame.context.raster;
    if (!next_.shown || !candles_.visible || executions_.active || !bar_.holds(next_.timeMs, cam.tfMs)) return;
    if (const auto column = wickColumn(frame)) next_ = crosshair::onBar(next_, bar_, *column, cam.widthDev);
}

// The device column of the wick CandlestickOverlayItem draws for the hovered candle in this
// frame, from the same mapping, widths and snapping. Empty where that candle has no wick of
// its own: a line chart, or candles that share a pixel column.
std::optional<int> CrosshairLayer::wickColumn(const ChartFrame& frame) const {
    const auto& f = frame.context;
    const auto& m = f.mapping;
    const double dpr = f.surfaceDpr > 0 && std::isfinite(f.surfaceDpr) ? f.surfaceDpr : 1.0;
    if (!m.valid || m.cellW * dpr < 1.0) return {};
    const bool spines = footprint && footprint->spine(f.raster);
    if (candles_.line && !spines) return {};
    const double start = double(bar_.startMs);
    const double left = m.timeToScreenX(start);
    const double right = m.timeToScreenX(format_.equity ? double(bar_.endMs) : start + m.appendMs);
    if ((right - left) * dpr < 1.0 - 1e-6) return {}; // a shortened session candle
    const bool snap = candle_pixels::axisSnap(f.raster).x;
    const auto body = spines && footprint->coverage.covers(f.raster, start)
        ? candle_pixels::footprintSpine(left, dpr, snap)
        : candle_pixels::body(left, right, 0, 0, dpr, snap, true, candles_.bodyFraction, candles_.maxBodyPx).x;
    return candle_pixels::wickColumn(body, candles_.wickWidth, dpr, snap);
}

// Tick candles and equities have no heatmap to supply a price tick. The rows are then one
// pixel of the span, an arbitrary fraction: read the price to the decimal place it resolves.
double CrosshairLayer::badgeTick(const chart_raster::RasterCamera& cam) const {
    if (!(executions_.active || format_.equity) || cam.tickSupplied || !(cam.tick > 0)) return cam.tick;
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
    // An axis of New York weekdays names New York dates, whatever the chart's zone is.
    const auto* weekdays = frame.context.raster.weekdays;
    const int offset = weekdays ? int(weekdays->offsetAt(timeMs) / 1000) : zone_.offsetAt(timeMs);
    // Without a clock or an interval nothing is known to lie ahead.
    const auto ahead = [timeMs, nowMs = frame.context.presentationTimeMs](int64_t bucketMs) {
        return nowMs > 0 && bucketMs > 0 && std::floor(timeMs / double(bucketMs)) * double(bucketMs) > double(nowMs);
    };
    const int64_t candleMs = frame.context.time.activeTimeframeMs;
    return {true, (next_.xDev + 0.5) / frame.context.raster.dpr, timeMs, precisionMs, offset, next_.xDev, next_.onBar,
            ahead(std::max<int64_t>(1000, candleMs)), ahead(candleMs)};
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
    // The readout moves with the camera; the guides only with the pointer, its candle or the plot.
    const bool moved = !drawn_.shown || next_.xDev != drawn_.xDev || next_.yDev != drawn_.yDev ||
        next_.timeOnly != drawn_.timeOnly;
    if (moved || nextPlot_ != plot_) placeGuides(nextPlot_);
    if (!drawn_.shown) gate_->setOpacity(1.0);
    drawn_ = next_;
    if (next_.timeOnly) {
        price_.hide(context.window, context.atlas);
        badge_ = {};
    } else if (nextBadge_ != badge_ || !price_.shown()) placePrice(nextBadge_, context);
}

// A dashed row and column through the guides' device pixels. The dash pattern starts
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
    const auto ink = GuideInk::standard();
    const float dpr = float(plot.dpr);
    const float rowTop = float(next_.yDev) / dpr, rowBottom = float(next_.yDev + 1) / dpr;
    auto* v = geometry->vertexDataAsColoredPoint2D();
    if (next_.timeOnly) { // the row's quads stay, degenerate
        const int row = d.count(plot.widthDev) * kQuadVertices;
        std::memset(v, 0, size_t(row) * sizeof(Vertex));
        v += row;
    } else for (int at = 0; at < plot.widthDev; at += d.stepDev())
        v = appendGuideQuad(v, float(at) / dpr, float(std::min(at + d.dashDev, plot.widthDev)) / dpr, rowTop, rowBottom, ink);
    appendGuideColumn(v, next_.xDev, plot.heightDev, plot.dpr, {}, ink);
    geometry->markVertexDataDirty();
    mesh_->markDirty(QSGNode::DirtyGeometry);
    ++vertexWrites_;
}

// The price at the pointer, right-aligned in the price axis column on the horizontal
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
    if (key.axisWidth > 0) left = key.axisLeft + key.axisWidth - 1 - size.width();
    if (axis_label::movePointerInside(top, size.height(), key.reserved.top(), key.reserved.bottom()))
        left = key.reserved.left() - size.width() - 2;
    price_.show(context.window, context.atlas, {QPointF(left, top), size}, dpr);
}
} // namespace chart
