#include "chart/layers/RsiLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/core/RsiSeries.hpp"
#include "chart/layers/CrosshairBadge.hpp"
#include "chart/layers/PaneMesh.hpp"
#include "chart/layers/PaneColors.hpp"
#include "render/ChartTextAtlas.hpp"
#include "themes/ThemePalette.hpp"
#include <QSGGeometryNode>
#include <cstdio>
#include <cstring>

namespace chart {
namespace {
using namespace pane_mesh;
constexpr double kLevels[] = {RsiLayer::kLow, RsiLayer::kHigh};
constexpr PaneValueRange kAutomatic{0, 100};
constexpr PaneStripStyle kStyle{};
constexpr int kFirstCapacity = 256 * kQuad;
// The bars [from, to) whose centres or joining lines can touch the drawn window.
std::span<const RsiSample> shownSamples(const std::vector<RsiSample>& all, double startMs, double endMs) {
    const auto before = [](const RsiSample& s, double t) { return double(s.timeMs) < t; };
    auto from = std::lower_bound(all.begin(), all.end(), startMs, before), to = std::lower_bound(from, all.end(), endMs, before);
    for (int i = 0; i < 2 && from != all.begin(); ++i) --from; // the bar the edge cuts, and its neighbour
    if (to != all.end()) ++to;
    return {from, to};
}
}
void RsiLayer::onRootRebuilt() {
    root_ = nullptr; node_ = nullptr; furniture_.onRootRebuilt(); vertices_ = capacity_ = 0; built_ = false;
}
QSGNode* RsiLayer::createContainer() {
    root_ = new QSGNode;
    node_ = CrosshairBadge::colouredMesh(capacity_ = kFirstCapacity);
    furniture_.install(*root_, *node_);
    return root_;
}
void RsiLayer::sync(const ChartFrame& frame) {
    state_->sync();
    const auto& now = state_->current();
    drawing_ = frame.context.raster.valid && frame.context.raster.dpr > 0 && now.samples && !now.samples->empty() &&
        now.timeframeMs == frame.context.time.activeTimeframeMs;
}
void RsiLayer::updateNodes(const ChartFrame& frame, LayerNodeContext&) {
    strip_ = frame.context.surfaceBounds;
    gutter_ = {frame.context.itemBounds.right(), strip_.top(), frame.context.rightGutterPx, strip_.height()};
    if (!node_ || strip_.isEmpty()) return;
    const auto& cam = frame.context.raster;
    const Key key{cam.leftF, cam.colPxF, cam.tfMs, cam.dpr, cam.drawnStartMs, cam.drawnEndMs, strip_, gutter_,
                  state_->revision(), axis_ ? axis_->revision() : 0, drawing_};
    if (!built_ || !(key == key_)) {
        key_ = key; built_ = true;
        geometry(frame);
    }
    readCursor();
    PaneFurniture::Scene scene{strip_, gutter_, kStyle, map_, ticks_, last_, {}, kLevels, drawing_};
    if (hovered_ >= 0) {
        const auto& sample = (*current().samples)[size_t(hovered_)];
        scene.sample = {double(sample.timeMs) + double(current().timeframeMs) * 0.5, sample.value};
    }
    furniture_.place(scene, cam);
}
void RsiLayer::geometry(const ChartFrame& frame) {
    ++builds_;
    std::span<const RsiSample> shown;
    const auto& cam = frame.context.raster;
    if (drawing_) shown = shownSamples(*current().samples, cam.drawnStartMs, cam.drawnEndMs);
    auto* geom = node_->geometry();
    const int needed = int(shown.size()) * kQuad;
    if (needed > capacity_) {
        geom->allocate(capacity_ = std::max(needed, 2 * capacity_));
        vertices_ = capacity_; // newly allocated storage needs its tail zeroed on Qt < 6.10
    }
    auto* begin = geom->vertexDataAsColoredPoint2D();
    auto* out = begin;
    map_ = {}; ticks_ = {}; last_.reset();
    if (drawing_) drawSeries(frame, out, shown);
    if (axis_) axis_->publish(map_);
    const int used = int(out - begin);
    submit(*node_, used, vertices_);
    vertices_ = used;
}
void RsiLayer::drawSeries(const ChartFrame& frame, Vertex*& out, std::span<const RsiSample> shown) {
    const auto& cam = frame.context.raster;
    const double duration = double(current().timeframeMs);
    const PaneStripLayout layout{strip_.height(), kStyle};
    map_ = {axis_ ? axis_->range(kAutomatic) : kAutomatic, strip_.top() + layout.lineY(1), strip_.top() + layout.lineY(0)};
    ticks_ = PaneTicks::of(map_, kStyle.labelRowPx * PaneTicks::kSpacingRows);
    for (const double level : kLevels) ticks_.include(level, map_, kStyle.labelRowPx);
    const auto at = [&](double timeMs, double value) {
        return QPointF(strip_.left() + cam.xDev(timeMs) / cam.dpr, map_.y(value));
    };
    const QRectF band(strip_.left(), map_.top - 1e-6, strip_.width(), map_.bottom - map_.top + 2e-6);
    const RsiSample* previous = nullptr;
    for (const auto& sample : shown) {
        if (std::isfinite(sample.value)) {
            const double time = double(sample.timeMs);
            // Neighbours that both have a value are one run (RsiSeries): the line never crosses a break.
            QPointF b = at(time + duration * 0.5, sample.value);
            QPointF a = previous && std::isfinite(previous->value)
                ? at(double(previous->timeMs) + duration * 0.5, previous->value) : at(time, sample.value);
            if (cutTo(band, a, b)) ribbon(out, a, b, layout.stroke(), pane_colors::blue());
            if (time < cam.drawnEndMs && time + duration > cam.drawnStartMs) last_ = sample.value;
        }
        previous = &sample;
    }
}
// What the cursor reads: the closed bar that holds its time. A gap, a quiet bar, the forming bar
// and the future have none; a bar of a run that is still warming up is known but has no value.
void RsiLayer::readCursor() {
    hovered_ = -1; readout_.clear();
    if (cursor_.shown && (cursor_.ahead || cursor_.candleAhead)) return; // time to come: the title alone
    char value[24] = {};
    if (cursor_.shown && cursor_.timeframeMs > 0) {
        int bar = -1;
        if (drawing_) bar = paneBarAt(*current().samples, int(current().samples->size()), cursor_.timeMs, current().timeframeMs);
        if (bar >= 0 && std::isfinite((*current().samples)[size_t(bar)].value)) {
            hovered_ = bar;
            std::snprintf(value, sizeof(value), "%.1f", (*current().samples)[size_t(bar)].value);
        }
        readout_.at(cursor_, cursor_.timeframeMs, value, "", bar >= 0 ? "warming up" : "no data");
    } else if (last_) {
        std::snprintf(value, sizeof(value), "%.1f", *last_);
        readout_.rest("last in view", value, "");
    } else readout_.rest("no data", drawing_ ? "in view" : "", "");
}
void RsiLayer::submitLabels(const ChartFrame&, LayerNodeContext& context) {
    furniture_.clearLabels();
    if (strip_.isEmpty() || !context.atlasReady || context.atlas.fontPx() <= 0) return;
    char period[16];
    std::snprintf(period, sizeof(period), "%d", RsiSeries::kDefaultPeriod);
    furniture_.beginLabels(context.text);
    furniture_.addTitle({"RSI", period, period, cursor_.shown || !last_ ? readout_.c_str() : readout_.value(),
                         cursor_.shown, axis_ && !axis_->automatic()}, context.atlas);
    furniture_.addAxisLabels(context.atlas);
    furniture_.submit(context.text);
}
} // namespace chart
