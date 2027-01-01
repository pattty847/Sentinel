#include "chart/layers/FlowFooterLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/layers/PaneColors.hpp"
#include "chart/shell/ChartLookSettings.hpp"
#include "render/ChartTextRenderer.hpp"
#include <QSGOpacityNode>
#include <QSGGeometryNode>
#include <QSGVertexColorMaterial>
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace chart {
namespace {
using Vertex = QSGGeometry::ColoredPoint2D;
bool validGeometry(const ChartFrame& frame) {
    const auto& cam = frame.context.raster;
    const auto& box = frame.context.surfaceBounds;
    return cam.valid && cam.dpr > 0 && cam.tfMs > 0 && cam.colPxF > 0 &&
        std::isfinite(cam.dpr + cam.tfMs + cam.colPxF + cam.leftF + box.left() + box.top() + box.width() + box.height());
}
void vertex(Vertex*& out, QPointF p, QColor c) {
    const int a = c.alpha();
    (out++)->set(float(p.x()), float(p.y()), uchar(c.red() * a / 255),
                uchar(c.green() * a / 255), uchar(c.blue() * a / 255), uchar(a));
}
void rectangle(Vertex*& out, const QRectF& r, QColor color) {
    for (const auto p : {r.topLeft(), r.bottomLeft(), r.topRight(), r.topRight(), r.bottomLeft(), r.bottomRight()})
        vertex(out, p, color);
}
// DELTA uses the direction pair, one style for every bar: the pill at 25% and the
// value in full colour. Down text is the small-text down token (#FF8C82): #F6465D on
// its own 25% pill is below 4.5:1.
constexpr double kPillAlpha = .25;
constexpr double kQuietAlpha = .28, kFaintAlpha = .3, kFullAlpha = .9;
constexpr int kQuadVertices = 6, kReadoutGlyphs = 256;
constexpr double kGutterPad = 4, kCellsInset = 7;
constexpr char kTitle[] = "Order flow";
QColor deltaText(double delta) {
    return !footerPill(delta) ? ChartLookSettings::footprintText() : delta > 0 ? theme::positive() : QColor(0xFF, 0x8C, 0x82);
}
QColor cellColor(const FooterSpan& span, int row, double value, double peak) {
    if ((span.cell.state == FooterCellState::Quiet && row != 1) || (row != 2 && !footerPill(value))) {
        auto color = theme::text3();
        color.setAlphaF(kQuietAlpha);
        return color;
    }
    auto color = row == 2 ? theme::accent() : value > 0 ? theme::positive() : theme::negative();
    const double magnitude = peak > 0 ? std::abs(value) / peak : 0;
    color.setAlphaF(float(span.text ? kPillAlpha : kFaintAlpha + (kFullAlpha - kFaintAlpha) * magnitude));
    return color;
}
void pill(Vertex*& out, const QRectF& r, QColor color) {
    const double radius = std::min(r.height() * .5, r.width() * .5);
    const auto edge = [&](int i) {
        static constexpr double unit[] = {1, .8660254037844386, .5, 0, -.5, -.8660254037844386,
                                          -1, -.8660254037844386, -.5, 0, .5, .8660254037844386};
        const double c = unit[i % 12], s = unit[(i + 9) % 12];
        return QPointF(r.center().x() + (c >= 0 ? 1 : -1) * (r.width() * .5 - radius) + radius * c,
                       r.center().y() + radius * s);
    };
    for (int i = 0; i < 12; ++i) {
        vertex(out, r.center(), color); vertex(out, edge(i), color); vertex(out, edge(i + 1), color);
    }
}
}
FlowFooterLayer::FlowFooterLayer(std::shared_ptr<CvdState> state) : state_(std::move(state)) {
    glyphs_.reserve(kGlyphs);
    readoutGlyphs_.reserve(kReadoutGlyphs);
    spans_.reserve(CvdSeries::kCapacity);
}
void FlowFooterLayer::onRootRebuilt() {
    gate_ = nullptr; node_ = nullptr; reserved_ = readoutReserved_ = false; vertices_ = capacity_ = 0; built_ = false;
}
QSGNode* FlowFooterLayer::createContainer() {
    if (!captured_.flowFooter) return nullptr;
    gate_ = new QSGOpacityNode;
    node_ = new QSGGeometryNode;
    capacity_ = kColumns * 36 + 6;
    auto* geometry = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), capacity_);
    geometry->setDrawingMode(QSGGeometry::DrawTriangles);
    geometry->setVertexDataPattern(QSGGeometry::DynamicPattern);
    std::memset(geometry->vertexData(), 0, size_t(capacity_) * sizeof(Vertex));
    node_->setGeometry(geometry); node_->setFlag(QSGNode::OwnsGeometry);
    node_->setMaterial(new QSGVertexColorMaterial); node_->setFlag(QSGNode::OwnsMaterial);
    gate_->appendChildNode(node_);
    return gate_;
}
void FlowFooterLayer::sync(const ChartFrame& frame) {
    state_->sync();
    captured_ = state_->presentation();
    const auto& snapshot = state_->current();
    const auto& surface = frame.context.surfaceBounds;
    const double head = cells() ? FlowFooterLayout::readoutHeight : 0;
    layout_ = FlowFooterLayout::place(surface.top() + head, surface.bottom());
    bounds_ = {surface.left(), surface.top(), surface.width(), FlowFooterLayout::height + head};
    drawing_ = captured_.flowFooter && captured_.matches(frame.context.time.activeTimeframeMs) &&
        snapshot.reset == captured_.reset && snapshot.timeframeMs == captured_.dataTimeframeMs &&
        validGeometry(frame) && layout_.fits && surface.width() > 0;
}
double FlowFooterLayer::measure(const char* value, const ChartTextAtlas& atlas) const {
    double width = 0;
    for (const char* c = value; *c; ++c) width += atlas.glyph(QChar(*c)).advance;
    return width * FlowFooterLayout::textPx / atlas.fontPx();
}
// Values end at their column's right edge, so the three rows share one column grid;
// row labels start at the gutter's left edge.
void FlowFooterLayer::text(const char* value, const QRectF& box, const ChartTextAtlas& atlas, const QColor& color,
                           bool right, std::vector<ChartGlyphInstance>* into) {
    auto& glyphs = into ? *into : glyphs_;
    const double scale = FlowFooterLayout::textPx / atlas.fontPx();
    double pen = right ? box.right() - measure(value, atlas) : box.left();
    for (const char* c = value; *c && glyphs.size() < kGlyphs; ++c) {
        const auto& g = atlas.glyph(QChar(*c));
        ChartGlyphInstance glyph;
        glyph.rect = {pen + g.bounds.left() * scale, box.top() - atlas.glyphTopPx() * scale + g.bounds.top() * scale,
                      g.bounds.width() * scale, g.bounds.height() * scale};
        glyph.uv = g.uv; glyph.color = color;
        glyphs.push_back(glyph); pen += g.advance * scale;
    }
}
void FlowFooterLayer::measureAtlas(const ChartTextAtlas& atlas) {
    const auto key = atlas.image().cacheKey();
    if (measuredAtlas_ == key && measuredFontPx_ == atlas.fontPx()) return;
    measuredAtlas_ = key; measuredFontPx_ = atlas.fontPx();
    labelWidth_ = footerLabelWidth([&](char c) {
        return atlas.glyph(QChar(c)).advance * FlowFooterLayout::textPx / atlas.fontPx();
    });
    deltaLabelWidth_ = measure("DELTA", atlas); cumLabelWidth_ = measure("CUM", atlas);
    spaceWidth_ = measure(" ", atlas);
}
void FlowFooterLayer::column(int index, double x, double width, const ChartTextAtlas& atlas, Vertex*& out) {
    const auto& snapshot = state_->current();
    const auto& totals = snapshot.totals[size_t(index)];
    const double values[] = {totals.delta, snapshot.series.points[size_t(index)].value, totals.volume};
    if (footerPill(totals.delta)) {
        auto color = totals.delta > 0 ? theme::positive() : theme::negative();
        color.setAlphaF(kPillAlpha);
        pill(out, {x - width * .5 - 2, layout_.rowTop(0) - 1, width + 4, FlowFooterLayout::textPx + 2}, color);
    }
    for (int row = 0; row < 3; ++row) {
        char value[24]; footerNumber(values[row], value, row < 2);
        text(value, {x - width * .5, layout_.rowTop(row), width, FlowFooterLayout::textPx}, atlas,
             row == 0 ? deltaText(totals.delta) : ChartLookSettings::footprintText(), true);
    }
    ++columns_;
}
bool FlowFooterLayer::usesSecondTotals() const {
    return drawing_ && key_.timeframe > 0 && key_.timeframe < 1000 && captured_.dataTimeframeMs == 1000;
}

// The cells header carries the unit. Adaptive has no header, so it belongs beside DELTA.
// Both display the CUM reset rule even with the CVD pane hidden.
double FlowFooterLayer::gutterWidth(const ChartTextAtlas& atlas) {
    const auto& snapshot = state_->current();
    footerUnit(drawing_ ? snapshot.unit.data() : "", unit_);
    const double delta = cells() ? measure("Delta", atlas) : deltaLabelWidth_ + (unit_[0] ? spaceWidth_ + measure(unit_, atlas) : 0);
    const double cum = (cells() ? measure("Cum", atlas) : cumLabelWidth_) + spaceWidth_ + measure(footerResetLabel(captured_.reset), atlas);
    const double vol = usesSecondTotals() ? measure(cells() ? "Vol 1s" : "VOL 1s", atlas) : 0;
    return std::max({delta, cum, vol}) + kGutterPad + (cells() ? kCellsInset : kGutterPad);
}
void FlowFooterLayer::drawGutter(double width, const ChartTextAtlas& atlas) {
    if (bounds_.width() < width) return;
    const char* names[] = {cells() ? "Delta" : "DELTA", cells() ? "Cum" : "CUM",
                           cells() ? (usesSecondTotals() ? "Vol 1s" : "Vol") : (usesSecondTotals() ? "VOL 1s" : "VOL")};
    const auto color = cells() ? pane_colors::quiet() : drawing_ ? ChartLookSettings::footprintText() : theme::text3();
    const double x = bounds_.left() + (cells() ? kCellsInset : kGutterPad);
    for (int row = 0; row < 3; ++row)
        text(names[row], {x, layout_.rowTop(row), width, FlowFooterLayout::textPx}, atlas, color, false);
    if (!cells() && unit_[0])
        text(unit_, {x + deltaLabelWidth_ + spaceWidth_, layout_.rowTop(0), width, FlowFooterLayout::textPx}, atlas, color, false);
    const double cum = cells() ? measure("Cum", atlas) : cumLabelWidth_;
    text(footerResetLabel(captured_.reset), {x + cum + spaceWidth_, layout_.rowTop(1), width, FlowFooterLayout::textPx},
         atlas, color, false);
}
void FlowFooterLayer::drawColumns(const ChartFrame& frame, const ChartTextAtlas& atlas, Vertex*& out) {
    const auto& snapshot = state_->current();
    const auto& cam = frame.context.raster;
    measureAtlas(atlas);
    const double width = labelWidth_;
    const double labels = gutterWidth(atlas);
    const double left = bounds_.left() + labels;
    const double barWidth = cam.colPxF / cam.dpr * snapshot.timeframeMs / cam.tfMs;
    stride_ = FlowFooterLayout::stride(barWidth, width + 4);
    for (int i = 0; i < snapshot.series.count && columns_ < kColumns; ++i) {
        const auto time = snapshot.series.points[size_t(i)].timeMs;
        if (!snapshot.totals[size_t(i)].valid || !FlowFooterLayout::selected(time, snapshot.timeframeMs, stride_)) continue;
        const double x = bounds_.left() + cam.xDev(double(time) + snapshot.timeframeMs * .5) / cam.dpr;
        if (x - width * .5 - 2 < left || x + width * .5 + 2 > bounds_.right()) continue;
        column(i, x, width, atlas, out);
    }
    drawGutter(labels, atlas);
}
FooterData FlowFooterLayer::data() const {
    const auto& snapshot = state_->current();
    return {snapshot.series.points.data(), snapshot.totals.data(), snapshot.series.count, snapshot.timeframeMs, snapshot.reset};
}
void FlowFooterLayer::placeCells(const ChartFrame& frame, const ChartTextAtlas& atlas) {
    const auto& cam = frame.context.raster;
    measureAtlas(atlas);
    // The names end on a device pixel, so the first sampled pixel is a whole one.
    const double gutter = std::ceil(gutterWidth(atlas) * cam.dpr) / cam.dpr;
    view_ = {{cam.colPxF, double(cam.tfMs), cam.leftF, cam.dpr, cam.drawnStartMs, bounds_.left(), bounds_.right()},
             layout_.top, bounds_.left() + gutter};
    density_ = footerDensity(view_.axis, state_->current().timeframeMs, labelWidth_);
    visitFooterCells(data(), view_, labelWidth_, [this](const FooterSpan& span) { spans_.push_back(span); });
}
// A cell with a label is text, DELTA tinted by its sign. A known cell without one (too narrow, or
// cut by an edge) is colour in every row: the sign's hue, stronger with size. A proven quiet cell is
// "0" or grey; a cell without data stays bare.
void FlowFooterLayer::drawCells(const ChartTextAtlas& atlas, Vertex*& out) {
    const auto& snapshot = state_->current();
    const double dpr = view_.axis.dpr;
    const auto snap = [dpr](double v) { return std::round(v * dpr) / dpr; };
    double peak[kFooterRows] = {};
    for (int i = 0; i < snapshot.series.count; ++i) {
        const auto& totals = snapshot.totals[size_t(i)];
        const double values[] = {totals.delta, snapshot.series.points[size_t(i)].value, totals.volume};
        for (int row = 0; row < kFooterRows; ++row) peak[row] = std::max(peak[row], std::abs(values[row]));
    }
    // A hairline between cells wide enough to spare it. It belongs to the cell on its left.
    const double gap = view_.axis.cellDevicePx(snapshot.timeframeMs) >= 4 ? 1 / dpr : 0;
    for (const auto& span : spans_) {
        if (!span.cell.known()) continue;
        ++columns_;
        const double right = span.x1 < view_.axis.right ? std::max(span.x0, span.x1 - gap) : span.x1; // cut, not ended
        for (int row = 0; row < kFooterRows; ++row) {
            const double value = span.cell.value(row);
            if (!span.text || row == 0) {
                const auto color = cellColor(span, row, value, peak[row]);
                const double top = snap(layout_.top + row * FlowFooterLayout::rowHeight);
                const double bottom = snap(layout_.top + (row + 1) * FlowFooterLayout::rowHeight) - 1 / dpr;
                rectangle(out, {QPointF(span.x0, top), QPointF(right, bottom)}, color);
            }
            if (!span.text) continue;
            char label[24]; footerNumber(value, label, row < 2);
            text(label, {span.centre - labelWidth_ * .5, layout_.rowTop(row), labelWidth_, FlowFooterLayout::textPx}, atlas,
                 row == 0 ? deltaText(value) : ChartLookSettings::footprintText(), true);
        }
    }
    drawGutter(view_.gutterRight - bounds_.left(), atlas);
}
// The bucket under the shared cursor. One device pixel or more per bucket: the bucket that holds the
// cursor's time, by the same arithmetic as the CVD and RSI readouts. Below that: the bucket that
// coloured the guide's device column.
void FlowFooterLayer::readCursor(const ChartTextAtlas& atlas) {
    const bool over = cursor_.shown && cursor_.timeframeMs > 0;
    if (over && drawing_) {
        if (density_ == FooterDensity::Sampled) hovered_ = footerPixelCell(data(), view_.axis, cursor_.xDev);
        else hovered_ = footerCell(data(), view_.axis, int64_t(std::floor(cursor_.timeMs / double(state_->current().timeframeMs))));
    }
    // Time to come is no gap: the pane's own title. A missing bucket up to now keeps its "no data".
    if (cursor_.ahead && hovered_ && hovered_->state == FooterCellState::NoData) hovered_.reset();
    const double room = bounds_.width() - 2 * kCellsInset;
    for (const bool brief : {false, true}) {
        composeReadout(brief);
        if (measure(readout_.data(), atlas) <= room) break;
        // Never a value without its interval and its sample note.
        if (brief) std::snprintf(readout_.data(), readout_.size(), "widen the chart");
    }
    if (measure(readout_.data(), atlas) > room) { readout_[0] = '\0'; return; }
    const QRectF box{bounds_.left() + kCellsInset, bounds_.top() + FlowFooterLayout::padding, room, FlowFooterLayout::textPx};
    if (std::string_view(readout_.data()).starts_with(kTitle)) {
        text(kTitle, box, atlas, theme::text(), false, &readoutGlyphs_);
        text(readout_.data() + sizeof(kTitle) - 1, box.adjusted(measure(kTitle, atlas), 0, 0, 0), atlas,
             pane_colors::quiet(), false, &readoutGlyphs_);
    } else text(readout_.data(), box, atlas, hovered_ ? theme::text() : pane_colors::quiet(), false, &readoutGlyphs_);
}
void FlowFooterLayer::idleTitle(bool brief) {
    const auto* unit = drawing_ && !brief ? state_->current().unit.data() : unit_;
    const auto* timeframe = usesSecondTotals() ? (brief ? "  1s" : "  1s totals") : "";
    const char* note = "";
    if (!drawing_) note = "  no data";
    else if (density_ == FooterDensity::Sampled) note = brief ? "  sampled" : "  sampled, one bucket per pixel";
    std::snprintf(readout_.data(), readout_.size(), "%s%s%s%s%s", kTitle, unit[0] ? "  " : "", unit, timeframe, note);
}
void FlowFooterLayer::composeReadout(bool brief) {
    const auto write = [this](size_t at, const char* format, auto... values) {
        const int n = std::snprintf(readout_.data() + at, readout_.size() - at, format, values...);
        return std::min(readout_.size() - 1, at + size_t(std::max(0, n)));
    };
    if (!hovered_) return idleTitle(brief);
    const auto& cell = *hovered_;
    const auto tf = state_->current().timeframeMs;
    const auto clock = [&](int64_t ms, char (&out)[crosshair::kTextCap]) {
        crosshair::formatTime(double(ms), tf, cursor_.offsetSeconds, out, true);
    };
    char from[crosshair::kTextCap], to[crosshair::kTextCap], value[kFooterRows][40];
    clock(cell.startMs, from); clock(cell.endMs, to);
    size_t at = write(0, "%s to %s  ", from, to);
    footerCellText(cell, 0, value[0]);
    if (cell.known()) {
        footerCellText(cell, 1, value[1]); footerCellText(cell, 2, value[2]);
        at = write(at, "DELTA %s  CUM %s%s  VOL %s", value[0], value[1], cell.cumulativePartial() ? " partial" : "", value[2]);
        at = write(at, " %s", brief ? unit_ : state_->current().unit.data());
    } else at = write(at, "%s", value[0]);
    if (!brief && tf > cursor_.timeframeMs && tf % cursor_.timeframeMs == 0)
        at = write(at, "  one total for %lld candles", static_cast<long long>(tf / cursor_.timeframeMs));
    if (!cell.sampled()) return;
    char note[40];
    footerSampleText(cell, note);
    clock(cell.shownFromMs, from); clock(cell.shownToMs, to);
    write(at, "  %s, %s to %s", note, from, to);
}
void FlowFooterLayer::updateNodes(const ChartFrame& frame, LayerNodeContext& context) {
    if (!gate_) return;
    const bool show = captured_.flowFooter && layout_.fits && bounds_.width() > 0;
    gate_->setOpacity(show ? 1 : 0);
    if (!show) {
        glyphs_.clear(); readoutGlyphs_.clear(); spans_.clear(); hovered_.reset(); columns_ = 0; built_ = false;
        return;
    }
    const auto& cam = frame.context.raster;
    const bool atlasReady = context.atlasReady && context.atlas.fontPx() > 0;
    const Key next{state_->revision(), context.atlas.image().cacheKey(), bounds_,
                   cam.leftF, cam.colPxF, cam.tfMs, cam.dpr, cam.drawnStartMs, cam.drawnEndMs, drawing_, atlasReady, captured_.reset, captured_.footerMode};
    if (!built_ || !(key_ == next)) {
        key_ = next; built_ = true;
        rebuild(frame, context.atlas, atlasReady);
    }
}
void FlowFooterLayer::submitReadout(const crosshair::TimeReadout& cursor, const ChartTextAtlas& atlas, ChartTextRenderer& text) {
    cursor_ = cursor;
    readoutGlyphs_.clear(); hovered_.reset(); readout_[0] = '\0';
    if (!built_ || !cells() || !atlas.isBuilt() || atlas.fontPx() <= 0) return;
    if (!readoutReserved_)
        readoutReserved_ = text.reserve(theme::text(), kReadoutGlyphs) && text.reserve(pane_colors::quiet(), kReadoutGlyphs);
    readCursor(atlas);
    text.submitGlyphs(readoutGlyphs_, ChartTextRenderer::Priority::High);
}
void FlowFooterLayer::rebuild(const ChartFrame& frame, const ChartTextAtlas& atlas, bool atlasReady) {
    ++builds_; glyphs_.clear(); spans_.clear(); columns_ = 0;
    auto* geometry = node_->geometry();
    if (atlasReady && drawing_ && cells()) {
        placeCells(frame, atlas);
        // One quad per row of a span, and the background. The spans are counted before a vertex is written.
        const int needed = kQuadVertices * (1 + kFooterRows * int(spans_.size()));
        if (needed > capacity_) {
            geometry->allocate(capacity_ = std::max(needed, 2 * capacity_));
            vertices_ = capacity_; // new storage is not zeroed: the tail below is
        }
    }
    auto* begin = geometry->vertexDataAsColoredPoint2D();
    auto* out = begin;
    rectangle(out, bounds_, ChartLookSettings::chartBackground());
    if (atlasReady) {
        if (drawing_ && cells()) drawCells(atlas, out);
        else if (drawing_) drawColumns(frame, atlas, out);
        else {
            measureAtlas(atlas);
            drawGutter(gutterWidth(atlas), atlas);
        }
    }
    const int used = int(out - begin);
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    geometry->setVertexCount(used);
#else
    if (used < vertices_) std::memset(out, 0, size_t(vertices_ - used) * sizeof(Vertex));
#endif
    vertices_ = used; geometry->markVertexDataDirty(); node_->markDirty(QSGNode::DirtyGeometry);
}
void FlowFooterLayer::submitLabels(const ChartFrame&, LayerNodeContext& context) {
    if (!captured_.flowFooter || glyphs_.empty() || !context.atlasReady) return;
    if (!reserved_)
        reserved_ = context.text.reserve(ChartLookSettings::footprintText(), kGlyphs) &&
            context.text.reserve(deltaText(1), kColumns * 6) && context.text.reserve(deltaText(-1), kColumns * 6) &&
            context.text.reserve(theme::text3(), 32) && context.text.reserve(pane_colors::quiet(), 32);
    context.text.submitGlyphs(glyphs_, ChartTextRenderer::Priority::High);
}
} // namespace chart
