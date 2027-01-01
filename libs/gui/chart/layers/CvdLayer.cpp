#include "chart/layers/CvdLayer.hpp"
#include "chart/layers/PaneMesh.hpp"
#include "chart/layers/PaneColors.hpp"
#include "chart/layers/CrosshairBadge.hpp"
#include "chart/core/ChartNumberFormat.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/shell/ChartLookSettings.hpp"
#include "render/ChartTextRenderer.hpp"
#include <QSGOpacityNode>
#include <QSGGeometryNode>
#include <algorithm>
#include <array>
#include <cstring>
namespace chart {
namespace {
using namespace pane_mesh;
// A segment crosses zero and both band edges at most once each: four filled pieces.
constexpr int kVertices = CvdSeries::kCapacity * 24;
constexpr double kZeroRow[] = {0};
constexpr double kEdgeSlackPx = 1e-6;    // rounding of the mapped extremes, not a value outside the range
struct Ink { bool area; int edgeSign; double stroke; double top; double bottom; };
int edgeSign(const CvdGutterValues& values, CvdFillAnchor anchor) {
    if (!values.valid || (anchor != CvdFillAnchor::Auto && anchor != CvdFillAnchor::Edge)) return 0;
    if (values.max < 0) return -1;
    if (values.min > 0) return 1;
    return 0;
}
CvdScale plotScale(CvdScale zeroScale, const CvdGutterValues& values, bool area, bool edge) {
    if (!area || !edge || !values.valid) return zeroScale;
    CvdScale scale{values.min, values.max};
    if (scale.min == scale.max) {
        const double halfSpan = std::max(std::abs(scale.min) * 0.01, 1e-9);
        scale.min -= halfSpan; scale.max += halfSpan;
    }
    return scale;
}
void segment(Vertex*& out, QPointF a, QPointF b, double zero, Ink ink) {
    const bool positive = ink.edgeSign ? ink.edgeSign > 0 : zero >= (a.y() + b.y()) * 0.5;
    const auto color = pane_colors::curve(a.y() == zero && b.y() == zero ? 0 : positive ? 1 : -1);
    if (ink.area) {
        auto fill = color; fill.setAlpha(110);
        const double anchor = ink.edgeSign ? (positive ? ink.bottom : ink.top) : std::clamp(zero, ink.top, ink.bottom);
        triangle(out, a, {a.x(), anchor}, b, fill);
        triangle(out, b, {a.x(), anchor}, {b.x(), anchor}, fill);
    } else {
        ribbon(out, a, b, ink.stroke, color);
    }
}
void drawPiece(Vertex*& out, QPointF a, QPointF b, double zero, Ink ink) {
    const double middle = (a.y() + b.y()) * 0.5;
    if (middle >= ink.top - kEdgeSlackPx && middle <= ink.bottom + kEdgeSlackPx)
        return segment(out, a, b, zero, ink);
    if (!ink.area) return;
    // Even beyond the edge, the fill between the curve and its anchor can cover the band.
    const double edge = middle < ink.top ? ink.top : ink.bottom;
    if (!ink.edgeSign && std::clamp(zero, ink.top, ink.bottom) == edge) return;
    segment(out, {a.x(), edge}, {b.x(), edge}, zero, ink);
}
void signedSegment(Vertex*& out, QPointF a, QPointF b, double zero, const QRectF& strip, Ink ink) {
    if (b.x() <= strip.left() || a.x() >= strip.right() || b.x() <= a.x()) return;
    const double slope = (b.y() - a.y()) / (b.x() - a.x());
    if (a.x() < strip.left()) a = {strip.left(), a.y() + (strip.left() - a.x()) * slope};
    if (b.x() > strip.right()) b = {strip.right(), b.y() + (strip.right() - b.x()) * slope};
    // A held range leaves values outside the band: cut there, never flatten the curve onto the edge.
    std::array<double, 3> cuts{zero, ink.top - kEdgeSlackPx, ink.bottom + kEdgeSlackPx};
    std::sort(cuts.begin(), cuts.end());
    if (b.y() < a.y()) std::reverse(cuts.begin(), cuts.end());
    const QPointF from = a;
    for (const double cut : cuts) {
        if (!((a.y() < cut && b.y() > cut) || (a.y() > cut && b.y() < cut))) continue;
        const QPointF cross(from.x() + (b.x() - from.x()) * (cut - from.y()) / (b.y() - from.y()), cut);
        drawPiece(out, a, cross, zero, ink);
        a = cross;
    }
    drawPiece(out, a, b, zero, ink);
}
}
CvdLayer::CvdLayer(std::shared_ptr<CvdState> state) : state_(std::move(state)) {}
void CvdLayer::onRootRebuilt() {
    gate_ = nullptr; node_ = nullptr; furniture_.onRootRebuilt(); vertices_ = 0; dirty_ = true;
}
QSGNode* CvdLayer::createContainer() {
    if (!captured_.stripPx) return nullptr;
    gate_ = new QSGOpacityNode;
    node_ = CrosshairBadge::colouredMesh(kVertices);
    furniture_.install(*gate_, *node_);
    return gate_;
}
void CvdLayer::sync(const ChartFrame& frame) {
    state_->sync();
    captured_ = state_->presentation();
    current_ = &state_->current();
    if (!(capturedStyle_ == style_)) { capturedStyle_ = style_; dirty_ = true; }
    if (revision_ != state_->revision()) { dirty_ = true; revision_ = state_->revision(); }
    drawing_ = captured_.stripPx > 0 && frame.context.raster.valid && frame.context.raster.dpr > 0 &&
        current_->timeframeMs == std::max<int64_t>(1000, frame.context.time.activeTimeframeMs) && current_->reset == captured_.reset &&
        current_->series.count > 0;
}
void CvdLayer::geometry(const ChartFrame& frame) {
    auto* geom = node_->geometry();
    auto* begin = geom->vertexDataAsColoredPoint2D();
    auto* out = begin;
    values_ = {}; map_ = {}; ticks_ = {};
    if (drawing_) drawSeries(frame, out);
    if (axis_) axis_->publish(map_);
    const int used = int(out - begin);
    submit(*node_, used, vertices_);
    vertices_ = used;
}
void CvdLayer::drawSeries(const ChartFrame& frame, Vertex*& out) {
    values_ = CvdGutterValues::visible(current_->series, frame.context.raster.drawnStartMs,
                                      frame.context.raster.drawnEndMs, current_->timeframeMs);
    const bool held = axis_ && !axis_->automatic();
    // A held range can show zero beside one-sign data: fill to zero, or to the edge it lies beyond.
    const int sign = held ? 0 : edgeSign(values_, captured_.fillAnchor);
    const bool area = captured_.area && captured_.fillAnchor != CvdFillAnchor::None;
    const auto fitted = plotScale(current_->series.scale(frame.context.raster.drawnStartMs, frame.context.raster.drawnEndMs,
                                               current_->timeframeMs), values_, area, sign != 0);
    const auto range = axis_ ? axis_->range({fitted.min, fitted.max}) : PaneValueRange{fitted.min, fitted.max};
    camera_.fit(range.min, range.max);
    const CvdStripLayout layout{strip_.height(), capturedStyle_};
    map_ = {{camera_.snapshot().min, camera_.snapshot().max}, strip_.top() + layout.lineY(1), strip_.top() + layout.lineY(0)};
    ticks_ = PaneTicks::of(map_, capturedStyle_.labelRowPx * PaneTicks::kSpacingRows);
    const double stroke = layout.stroke();
    const Ink ink{area, area ? sign : 0, stroke, map_.top, map_.bottom};
    const auto y = [&](double value) { return map_.y(value); };
    const double zero = y(0);
    const auto& cam = frame.context.raster;
    const auto x = [&](double time) { return frame.context.surfaceBounds.left() + cam.xDev(time) / cam.dpr; };
    const auto& series = current_->series;
    for (int i = 0; i < series.count; ++i) {
        const auto& p = series.points[size_t(i)];
        const QPointF b(x(double(p.timeMs) + current_->timeframeMs * 0.5), y(p.value));
        const bool connected = i && series.points[size_t(i - 1)].resetMs == p.resetMs &&
            p.timeMs - series.points[size_t(i - 1)].timeMs == current_->timeframeMs;
        if (connected) {
            const auto& previous = series.points[size_t(i - 1)];
            signedSegment(out, {x(double(previous.timeMs) + current_->timeframeMs * 0.5), y(previous.value)}, b, zero, strip_, ink);
        } else signedSegment(out, {x(double(p.timeMs)), b.y()}, b, zero, strip_, ink);
    }
}
void CvdLayer::updateNodes(const ChartFrame& frame, LayerNodeContext&) {
    strip_ = frame.context.surfaceBounds;
    gutter_ = {frame.context.itemBounds.right(), strip_.top(), frame.context.rightGutterPx, strip_.height()};
    if (!gate_) return;
    const bool visible = captured_.stripPx > 0 && !strip_.isEmpty();
    gate_->setOpacity(visible ? 1 : 0);
    if (!visible) return;
    const auto& cam = frame.context.raster;
    const Key key{cam.leftF, cam.colPxF, cam.tfMs, cam.dpr, cam.drawnStartMs, cam.drawnEndMs, strip_, gutter_, captured_.area, drawing_, captured_.fillAnchor,
                  axis_ ? axis_->revision() : 0};
    if (dirty_ || !(key == key_)) {
        key_ = key; dirty_ = false;
        geometry(frame);
    }
    readCursor();
    PaneFurniture::Scene scene{strip_, gutter_, capturedStyle_, map_, ticks_, {}, {}, kZeroRow, drawing_};
    if (values_.valid) scene.last = values_.last;
    if (hovered_ >= 0) {
        const auto& point = current_->series.points[size_t(hovered_)];
        scene.sample = {double(point.timeMs) + current_->timeframeMs * 0.5, point.value};
    }
    furniture_.place(scene, cam);
}
// What the cursor reads: the bar that holds its time, or nothing. A gap is never bridged.
void CvdLayer::readCursor() {
    hovered_ = -1; readout_.clear();
    if (cursor_.shown && cursor_.ahead) return; // time to come: the title alone
    char value[24] = {};
    if (!drawing_) {
        if (cursor_.shown && cursor_.timeframeMs > 0) readout_.at(cursor_, cursor_.timeframeMs, value, "");
        return;
    }
    if (cursor_.shown) {
        hovered_ = paneSampleAt(current_->series.points, current_->series.count, cursor_.timeMs, current_->timeframeMs);
        if (hovered_ >= 0) formatChartNumber(current_->series.points[size_t(hovered_)].value, value);
        readout_.at(cursor_, current_->timeframeMs, value, current_->unit.data());
    } else if (values_.valid) {
        formatChartNumber(values_.last, value);
        readout_.rest("last in view", value, current_->unit.data());
    }
}
void CvdLayer::submitLabels(const ChartFrame&, LayerNodeContext& context) {
    furniture_.clearLabels();
    if (captured_.stripPx <= 0 || strip_.isEmpty() || !context.atlasReady || context.atlas.fontPx() <= 0) return;
    furniture_.beginLabels(context.text);
    const auto* full = current_->label.data();
    const auto* mode = footerResetLabel(captured_.reset);
    char detail[80], compact[32];
    std::snprintf(detail, sizeof(detail), "%s", std::strncmp(full, "CVD ", 4) == 0 ? full + 4 : mode);
    const bool routine = std::strncmp(detail, "since", 5) == 0;
    if (routine) detail[0] = 'S';
    // A partial period says so, and over time to come the mode alone names the total. Since when
    // is on hover (ChartPaneItem::coverageDetail). A warning is always written out.
    const bool partial = std::strstr(detail, "loaded");
    std::snprintf(compact, sizeof(compact), "%s%s", mode, partial ? " partial" : "");
    const bool brief = partial || (routine && cursor_.shown && cursor_.ahead);
    furniture_.addTitle({"CVD", brief ? compact : detail, compact, cursor_.shown ? readout_.c_str() : readout_.value(),
                         cursor_.shown, axis_ && !axis_->automatic()}, context.atlas);
    furniture_.addAxisLabels(context.atlas);
    furniture_.submit(context.text);
}
} // namespace chart
