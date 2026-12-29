#include "chart/layers/PaneFurniture.hpp"
#include "chart/core/ChartNumberFormat.hpp"
#include "chart/layers/CrosshairBadge.hpp"
#include "chart/layers/PaneMesh.hpp"
#include "chart/layers/PaneColors.hpp"
#include "chart/shell/ChartLookSettings.hpp"
#include "render/ChartTextRenderer.hpp"
#include <QSGGeometryNode>
#include <cstdio>
#include <cstring>

namespace chart {
using pane_mesh::quad;
namespace {
constexpr int kVertices = 3 * pane_mesh::kQuad; // badge, two mark squares
constexpr double kDotPitch = 4, kDashPitch = 8;

// Align both ends to device pixels. Even on fractional screens the guide is
// separated by clean gaps, and it stops at the plot edge before the value axis.
void guide(pane_mesh::Vertex*& out, const QRectF& plot, double y, double dpr, bool level) {
    const double pitch = level ? kDotPitch : kDashPitch;
    const double length = level ? 1 : 4;
    const QColor color = level ? QColor(0x75, 0x85, 0x99) : QColor(0x32, 0x3b, 0x47);
    const auto snap = [dpr](double x) { return std::round(x * dpr) / dpr; };
    const double top = snap(y);
    for (double x = 0; x < plot.width(); x += pitch) {
        const double left = std::max(plot.left(), snap(plot.left() + x));
        const double right = std::min(plot.right(), snap(plot.left() + x + length));
        if (left < right) quad(out, {left, top, right - left, snap(1)}, color);
    }
}
}
void PaneReadout::at(const crosshair::TimeReadout& cursor, int64_t timeframeMs, const char* value, const char* unit,
                     const char* none) {
    const double bar = std::floor(cursor.timeMs / double(timeframeMs)) * double(timeframeMs);
    char time[crosshair::kTextCap];
    crosshair::formatTime(bar, timeframeMs, cursor.offsetSeconds, time, true);
    rest(time, value[0] ? value : none, value[0] ? unit : "");
}
void PaneReadout::rest(const char* what, const char* value, const char* unit) {
    std::snprintf(text_.data(), text_.size(), unit[0] ? "%s %s %s" : "%s %s", what, value, unit);
    value_ = std::min(text_.size() - 1, std::strlen(what) + 1);
}

void PaneFurniture::onRootRebuilt() {
    grid_ = node_ = nullptr;
    gridDpr_ = 0;
    reserved_ = false;
}

void PaneFurniture::install(QSGNode& root, QSGGeometryNode& curve) {
    grid_ = CrosshairBadge::colouredMesh(gridCapacity_ = pane_mesh::kQuad);
    node_ = CrosshairBadge::colouredMesh(kVertices);
    root.appendChildNode(grid_);
    root.appendChildNode(&curve);
    root.appendChildNode(node_);
}

void PaneFurniture::drawGrid(double dpr) {
    const auto& plot = scene_.strip;
    const auto& map = scene_.map;
    auto& geometry = *grid_->geometry();
    const int levels = int(scene_.levels.size());
    const int dashes = int(std::ceil(plot.width() / kDashPitch)), dots = int(std::ceil(plot.width() / kDotPitch));
    // A fixed width can cover any fitted scale without a reallocation on new data.
    const int needed = (2 + PaneTicks::kMax * dashes + levels * dots) * pane_mesh::kQuad;
    if (needed > gridCapacity_) geometry.allocate(gridCapacity_ = std::max(needed, 2 * gridCapacity_));
    auto* begin = geometry.vertexDataAsColoredPoint2D();
    auto* out = begin;
    auto background = theme::bg0();
    background.setAlphaF(scene_.style.fillAlpha);
    quad(out, plot, background);
    if (scene_.drawing && map.valid()) {
        if (scene_.oscillator()) {
            if (const auto band = map.band(scene_.levels.front(), scene_.levels.back()))
                quad(out, {plot.left(), band->top, plot.width(), band->bottom - band->top}, QColor(76, 151, 255, 34));
        }
        for (int i = 0; i < scene_.ticks.count; ++i) {
            const double value = scene_.ticks.values[size_t(i)];
            if (std::find(scene_.levels.begin(), scene_.levels.end(), value) == scene_.levels.end())
                guide(out, plot, map.y(value), dpr, false);
        }
        for (const double value : scene_.levels)
            if (map.contains(value)) guide(out, plot, map.y(value), dpr, true);
    }
    pane_mesh::submit(*grid_, int(out - begin), gridCapacity_);
}

void PaneFurniture::place(const Scene& scene, const chart_raster::RasterCamera& cam) {
    if (!node_) return;
    const double dpr = cam.dpr > 0 ? cam.dpr : 1;
    const bool changed = dpr != gridDpr_ || scene.strip != scene_.strip || scene.map != scene_.map ||
        scene.style != scene_.style || scene.drawing != scene_.drawing;
    scene_ = scene;
    if (changed) {
        gridDpr_ = dpr;
        drawGrid(dpr);
    }
    drawMarks(cam);
}

// Only the badge and cursor mark sit above the curve.
void PaneFurniture::drawMarks(const chart_raster::RasterCamera& cam) {
    badge_ = {};
    auto* begin = node_->geometry()->vertexDataAsColoredPoint2D();
    auto* out = begin;
    const auto& strip = scene_.strip;
    const auto& map = scene_.map;
    const PaneStripLayout layout{strip.height(), scene_.style};
    if (scene_.drawing && layout.valueRows() > 0) {
        const auto snap = [dpr = cam.dpr](double v) { return std::round(v * dpr) / dpr; };
        if (scene_.last && map.contains(*scene_.last)) {
            const double height = scene_.style.labelRowPx, pad = scene_.style.paddingPx;
            const double top = std::clamp(map.y(*scene_.last) - height / 2, strip.top() + pad, strip.bottom() - pad - height);
            badge_ = {scene_.gutter.left() + 1, snap(top), std::max(0.0, scene_.gutter.width() - 2), height};
            quad(out, badge_, pane_colors::badge(scene_.oscillator(), *scene_.last));
        }
        if (scene_.sample && map.contains(scene_.sample->value)) {
            const QPointF at(strip.left() + cam.xDev(scene_.sample->timeMs) / cam.dpr, map.y(scene_.sample->value) + layout.stroke() / 2);
            if (at.x() >= strip.left() && at.x() < strip.right())
                for (const auto& [half, color] : {std::pair{4.0, theme::bg0()}, std::pair{2.5, theme::text()}})
                    quad(out, QRectF(at.x() - half, at.y() - half, 2 * half, 2 * half) & strip, color);
        }
    }
    std::memset(out, 0, size_t(kVertices - (out - begin)) * sizeof(*out));
    node_->geometry()->markVertexDataDirty();
    node_->markDirty(QSGNode::DirtyGeometry);
}

double PaneFurniture::addLabel(const char* text, const QRectF& box, const ChartTextAtlas& atlas, const QColor& color, bool center) {
    if (box.height() < scene_.style.labelPx || box.width() <= 0) return box.left();
    const double scale = scene_.style.labelPx / double(atlas.fontPx());
    double pen = 0;
    QRectF bounds;
    for (const char* c = text; *c; ++c) {
        const auto& g = atlas.glyph(QChar(*c));
        if (*c != ' ')
            bounds = bounds.united(QRectF(pen + g.bounds.left() * scale, g.bounds.top() * scale,
                                         g.bounds.width() * scale, g.bounds.height() * scale));
        pen += g.advance * scale;
    }
    // Fit the whole run before placing it; comparing local extents also avoids
    // cancellation at the box edges when its origin is fractional.
    if (bounds.width() > box.width() || bounds.height() > box.height()) return box.left();
    pen = center ? (box.width() - bounds.width()) / 2 : 0;
    for (const char* c = text; *c && glyphs_.size() < kGlyphs; ++c) {
        const auto& g = atlas.glyph(QChar(*c));
        if (*c == ' ') { pen += g.advance * scale; continue; }
        ChartGlyphInstance glyph;
        glyph.rect = QRectF(box.left() + (pen + g.bounds.left() * scale - bounds.left()),
                            box.top() + (box.height() - bounds.height()) / 2 + (g.bounds.top() * scale - bounds.top()),
                            g.bounds.width() * scale, g.bounds.height() * scale);
        glyph.uv = g.uv; glyph.color = color;
        glyphs_.push_back(glyph); pen += g.advance * scale;
    }
    return box.left() + bounds.width();
}

void PaneFurniture::beginLabels(ChartTextRenderer& text) {
    glyphs_.clear();
    if (reserved_) return;
    reserved_ = text.reserve(ChartLookSettings::footprintText(), 32) && text.reserve(theme::text3(), 32) &&
        text.reserve(pane_colors::quiet(), kGlyphs) && text.reserve(Qt::white, 32);
    if (!reserved_) return;
    if (scene_.oscillator()) reserved_ = text.reserve(pane_colors::blueText(), 64);
    else reserved_ = text.reserve(pane_colors::signedText(-1), 96) && text.reserve(pane_colors::signedText(1), 96);
}

QColor PaneFurniture::readingColor(bool cursor) const {
    const auto value = cursor ? (scene_.sample ? std::optional(scene_.sample->value) : std::nullopt) : scene_.last;
    if (!value) return pane_colors::quiet();
    return scene_.oscillator() ? pane_colors::blueText() : pane_colors::signedText(*value);
}

void PaneFurniture::addTitle(const Title& title, const ChartTextAtlas& atlas) {
    const auto& strip = scene_.strip;
    const double pad = scene_.style.paddingPx, row = scene_.style.labelRowPx;
    if (strip.height() < row + 2 * pad) return;
    const QRectF box{strip.left() + 7, strip.top() + pad, strip.width() - 14, row};
    const auto after = [&](double x) { return QRectF{x + 10, box.top(), box.right() - x - 10, row}; };
    const double name = addLabel(title.name, box, atlas, scene_.drawing ? ChartLookSettings::footprintText() : theme::text3());
    if (name == box.left() || (!scene_.drawing && !scene_.oscillator())) return;

    const bool tall = PaneStripLayout{strip.height(), scene_.style}.titleFits();
    const auto count = glyphs_.size();
    const auto color = readingColor(title.cursor);
    // On a narrow chart shorten the basis before giving up the reading. Never
    // show an unqualified CVD value when its reset identity would not fit.
    for (const auto* detail : {tall ? title.detail : title.compact, title.compact}) {
        glyphs_.resize(count);
        const auto detailBox = after(name);
        const double end = addLabel(detail, detailBox, atlas, pane_colors::quiet());
        if (end == detailBox.left()) continue;
        if ((!tall && !title.cursor) || !title.readout[0]) return;
        const auto reading = after(end);
        const double right = addLabel(title.readout, reading, atlas, color);
        if (right == reading.left()) continue;
        if (title.held) addLabel("held scale", after(right), atlas, pane_colors::quiet());
        return;
    }
}

// Graduated labels on their exact rows; one that would leave the pane, touch the last value's
// badge or touch the label below it is left out, never moved.
void PaneFurniture::addAxisLabels(const ChartTextAtlas& atlas) {
    const auto& strip = scene_.strip;
    if (!scene_.drawing || PaneStripLayout{strip.height(), scene_.style}.valueRows() <= 0) return;
    const double row = scene_.style.labelRowPx, left = scene_.gutter.left() + 4, width = scene_.gutter.width() - 8;
    char value[24];
    double below = strip.bottom() + row;
    for (int i = 0; i < scene_.ticks.count; ++i) {
        const double top = scene_.map.y(scene_.ticks.values[size_t(i)]) - row / 2;
        const bool covered = badge_.isValid() && top < badge_.bottom() && top + row > badge_.top();
        if (covered || top < strip.top() || top + row > strip.bottom() || top + row > below) continue;
        scene_.ticks.format(scene_.ticks.values[size_t(i)], value);
        addLabel(value, {left, top, width, row}, atlas, pane_colors::quiet());
        below = top;
    }
    if (!badge_.isValid()) return;
    if (scene_.oscillator()) std::snprintf(value, sizeof(value), "%.1f", *scene_.last);
    else formatChartNumber(*scene_.last, value);
    const QRectF box = badge_.adjusted(1, 0, -1, 0);
    if (addLabel(value, box, atlas, Qt::white, true) == box.left() && !scene_.oscillator()) {
        formatChartNumber(*scene_.last, value, {NumberForm::Compact});
        addLabel(value, box, atlas, Qt::white, true);
    }
}

void PaneFurniture::submit(ChartTextRenderer& text) { text.submitGlyphs(glyphs_, ChartTextRenderer::Priority::High); }

void PaneFurniture::volumeLabels(const QRectF& strip, const QRectF& gutter, const PaneValueMap& map,
                                 ChartTextRenderer& text, const ChartTextAtlas& atlas) {
    glyphs_.clear();
    if (!map.valid() || !atlas.isBuilt() || atlas.fontPx() <= 0 || gutter.width() <= 0) return;
    scene_ = {strip, gutter, {}, map, {}, {}, {}, {}, true};
    const double row = scene_.style.labelRowPx;
    scene_.ticks = PaneTicks::forVolume(map, row, scene_.style.paddingPx);
    if (!reserved_) reserved_ = text.reserve(pane_colors::quiet(), kGlyphs);
    addAxisLabels(atlas);
    // At the minimum height the only graduated ticks may be the two
    // unlabelled endpoints. Give the centre of the band one compact reading.
    if (glyphs_.empty() && strip.height() >= row + 2 * scene_.style.paddingPx) {
        char value[24];
        const double y = (map.top + map.bottom) * .5;
        formatChartNumber(map.value(y), value);
        addLabel(value, {gutter.left() + 4, y - row / 2, gutter.width() - 8, row}, atlas, pane_colors::quiet());
    }
    submit(text);
}
} // namespace chart
