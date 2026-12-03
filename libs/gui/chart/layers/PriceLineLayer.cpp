#include "chart/layers/PriceLineLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/feeds/CvdFeed.hpp"
#include "render/CandlePixelGeometry.hpp"
#include "render/TradeBubbleNode.hpp"
#include "themes/ThemePalette.hpp"
#include <QSGGeometryNode>
#include <QSGOpacityNode>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace chart {
namespace {
using Vertex = trade_bubble_mesh::Vertex;
constexpr int kVerticesPerDot = 6;

// The price plot's bottom in device px: above the CVD strip and the flow footer. The
// volume bars are not subtracted: they overlay the price pane on its own price rows, so a
// price there is a visible price and the line draws above the bars.
double plotBottomDev(const CvdPresentation* cvd, const ChartFrame& frame) {
    const auto& cam = frame.context.raster;
    const int64_t tf = frame.context.time.activeTimeframeMs;
    const double inset = cvd && cvd->matches(tf) ? cvd->bottomInset(tf, frame.context.surfaceBounds.height()) : 0;
    return double(cam.heightDev) - inset * cam.dpr;
}
}

PriceLineLayer::PriceLineLayer(const CvdPresentation* cvd, price_line::Style style) : cvd_(cvd), style_(style) {}
PriceLineLayer::~PriceLineLayer() = default;

void PriceLineLayer::onRootRebuilt() {
    gate_ = nullptr; mesh_ = nullptr;
    pattern_ = drawn_ = {};
    patternDpr_ = rowDev_ = 0;
    half_ = 0;
    capacity_ = 0;
}

// Lazy: no node until the line is on and the symbol has a price (the registry retries
// after each sync and inserts the container at its registered place).
QSGNode* PriceLineLayer::createContainer() {
    if (!wanted_) return nullptr;
    gate_ = new QSGOpacityNode;
    gate_->setOpacity(0.0);
    mesh_ = new QSGGeometryNode;
    // Never zero vertices: the batch renderer leaves a node that had none out of every
    // batch (see TradeBubbleNode). The empty mesh is one degenerate quad.
    capacity_ = kVerticesPerDot;
    auto* geometry = new QSGGeometry(trade_bubble_mesh::attributes(), capacity_);
    geometry->setDrawingMode(QSGGeometry::DrawTriangles);
    geometry->setVertexDataPattern(QSGGeometry::DynamicPattern);
    std::memset(geometry->vertexData(), 0, size_t(capacity_) * sizeof(Vertex));
    mesh_->setGeometry(geometry);
    mesh_->setFlag(QSGNode::OwnsGeometry);
    mesh_->setMaterial(trade_bubble_mesh::createMaterial());
    mesh_->setFlag(QSGNode::OwnsMaterial);
    gate_->appendChildNode(mesh_);
    return gate_;
}

void PriceLineLayer::sync(const ChartFrame& frame) {
    drawEnabled_ = enabled_;
    wanted_ = wanted_ || (enabled_ && frame.lastTrade > 0);
    requested_ = frame.lastTrade;
    // The prices the line can show this frame (rows [0, plot bottom)): a trade outside
    // them, with the line hidden, asks for no frame.
    const auto& cam = frame.context.raster;
    const bool mapped = cam.valid && cam.rowPxF > 0 && cam.tick > 0;
    viewMin_ = mapped ? cam.priceAtYDev(plotBottomDev(cvd_, frame)) : 0;
    viewMax_ = mapped ? cam.priceAtYDev(0) : 0;
}

bool PriceLineLayer::needsFrame(double price) {
    if (!enabled_ || !std::isfinite(price) || !(price > 0) || price == requested_) return false;
    requested_ = price;
    return shown() || (price > viewMin_ && price <= viewMax_);
}

void PriceLineLayer::updateNodes(const ChartFrame& frame, LayerNodeContext&) {
    if (!gate_) return;
    const auto& cam = frame.context.raster;
    const auto dots = drawEnabled_
        ? price_line::layout(cam, frame.lastTrade, plotBottomDev(cvd_, frame), style_, candle_pixels::axisSnap(cam).y)
        : price_line::Dots{};
    if (dots.count > 0) show(dots, cam.dpr);
    else hide();
}

void PriceLineLayer::show(const price_line::Dots& dots, double dpr) {
    const bool rebuild = dots.count != pattern_.count || dots.diameterDev != pattern_.diameterDev ||
        dots.stepDev != pattern_.stepDev || dpr != patternDpr_;
    if (rebuild) build(dots, dpr);
    if (!rebuild && shown() && drawn_.centreYDev == dots.centreYDev) { drawn_ = dots; return; }
    if (rebuild || rowDev_ != dots.centreYDev) placeRow(dots.centreYDev, dpr);
    if (!shown()) gate_->setOpacity(1.0);
    drawn_ = dots;
    ++dirtyMarks_;
}

void PriceLineLayer::hide() {
    if (!shown()) return;
    gate_->setOpacity(0.0);
    drawn_ = {};
    ++dirtyMarks_;
}

// One quad per dot: a disc of the dot's diameter whose antialiased edge is one device
// pixel wide, centred on the nominal edge. placeRow sets the y of every vertex.
void PriceLineLayer::build(const price_line::Dots& dots, double dpr) {
    pattern_ = dots;
    patternDpr_ = dpr;
    ++meshBuilds_;
    auto* geometry = mesh_->geometry();
    candle_pixels::setGeometryCount(*geometry, capacity_, dots.count * kVerticesPerDot);
    const QColor c = theme::text();
    const float a = float(std::clamp(style_.alpha, 0.0, 1.0));
    const float r = float(c.redF()) * a, g = float(c.greenF()) * a, b = float(c.blueF()) * a;
    const float half = float((dots.diameterDev * 0.5 + 0.5) / dpr);
    constexpr float corners[kVerticesPerDot][2] = {{-1, -1}, {1, -1}, {-1, 1}, {-1, 1}, {1, -1}, {1, 1}};
    auto* v = static_cast<Vertex*>(geometry->vertexData());
    for (int i = 0; i < dots.count; ++i) {
        const float x = float(dots.centreXDev(i) / dpr);
        for (const auto& uv : corners)
            *v++ = {x + uv[0] * half, 0, uv[0], uv[1], r, g, b, a, 0, 0, 0, 0, 0, 0};
    }
    half_ = half;
}

// A price or camera move rewrites only the y of each vertex. (A transform node over the
// mesh, changed per trade, cost several ms of render-thread time per frame in the GUI.)
void PriceLineLayer::placeRow(double centreYDev, double dpr) {
    rowDev_ = centreYDev;
    auto* geometry = mesh_->geometry();
    const float y = float(centreYDev / dpr);
    auto* v = static_cast<Vertex*>(geometry->vertexData());
    for (int i = 0, n = pattern_.count * kVerticesPerDot; i < n; ++i) v[i].y = y + v[i].v * half_;
    geometry->markVertexDataDirty();
    mesh_->markDirty(QSGNode::DirtyGeometry);
}
} // namespace chart
