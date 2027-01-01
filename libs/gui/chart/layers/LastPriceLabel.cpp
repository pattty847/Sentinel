#include "chart/layers/LastPriceLabel.hpp"
#include "chart/core/CandleReadout.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/core/PriceLine.hpp"
#include "chart/core/PriceAxisLabel.hpp"
#include "chart/layers/CrosshairBadge.hpp"
#include "chart/layers/CrosshairLayer.hpp"
#include "render/CandlePixelGeometry.hpp"
#include "render/ChartTextLayout.hpp"
#include "render/PaneRenderSource.hpp"
#include "themes/ThemePalette.hpp"
#include <QSGGeometryNode>
#include <algorithm>
#include <cmath>
#include <mutex>

namespace chart {
namespace {
constexpr double kPadX = 3, kPadY = 2;      // logical px around the text
constexpr float kCountdownScale = 0.88f;    // of the axis label size
constexpr double kCent = 0.01;              // the coarsest step without a tick
}

LastPriceLabel::LastPriceLabel(PaneRenderSource& panes) : panes_(panes) {
    priceText_.reserve(crosshair::kTextCap);
    glyphs_.reserve(crosshair::kTextCap + 12);
}

void LastPriceLabel::onRootRebuilt() {
    root_ = nullptr;
    back_ = nullptr;
    text_.onRootRebuilt();
    drawn_ = {};
}

QSGNode* LastPriceLabel::createContainer() {
    if (next_.pill.isEmpty()) return nullptr;
    root_ = new QSGNode;
    back_ = CrosshairBadge::colouredMesh(6);
    root_->appendChildNode(back_);
    root_->appendChildNode(text_.createRoot());
    return root_;
}

void LastPriceLabel::sync(const ChartFrame& frame) {
    if (!enabled() && next_.pill.isEmpty()) return;
    next_ = enabled() ? place(frame) : Label{};
    if (!next_.priceHeight && !priceText_.isEmpty()) priceText_.resize(0);
    price_ = frame.linePrice;
}

// Without a supplied tick the camera's is one pixel of the span, never a price's precision. The
// price then reads to the candle readout's, whatever the zoom: its text is written again only
// when the price changes.
void LastPriceLabel::formatPrice(double price, const chart_raster::RasterCamera& cam) {
    const double tick = cam.tickSupplied ? cam.tick : 0;
    if (!priceText_.isEmpty() && price_ == price && tick_ == tick && formattedUnit_ == format_) return;
    tick_ = tick;
    formattedUnit_ = format_;
    char text[crosshair::kTextCap];
    const double step = tick > 0 ? tick : candle_readout::priceStep(kCent, price, format_.unit);
    const int size = crosshair::formatPrice(price, step, format_.unit, text);
    priceText_.resize(size);
    for (int i = 0; i < size; ++i) priceText_[i] = QLatin1Char(text[i]);
    ++formats_;
}

LastPriceLabel::Label LastPriceLabel::place(const ChartFrame& frame) {
    const auto& cam = frame.context.raster;
    const auto& atlas = panes_.atlas;
    const auto row = price_line::layout(cam, frame.linePrice, double(cam.heightDev), {}, candle_pixels::axisSnap(cam).y);
    if (row.count == 0 || !atlas.isBuilt()) return {}; // no price, or outside the plot: as the line
    Label out;
    double column = 0;
    {
        std::lock_guard lock(panes_.timeText->mutex);
        out.scale = panes_.timeText->scale;
        column = panes_.timeText->priceColumnPx;
    }
    const double advance = atlas.glyph(u'0').advance, inkHeight = atlas.glyphBottomPx() - atlas.glyphTopPx();
    if (!(out.scale > 0) || !(advance > 0) || !(column > 8)) return {};
    const auto snap = [&](double v) { return std::round(v * cam.dpr) / cam.dpr; };
    const double inner = column - 2;
    double width = inner;
    if (showPrice_) {
        formatPrice(frame.linePrice, cam);
        out.priceRevision = formats_;
        width = std::max(inner, priceText_.size() * advance * out.scale + 2 * kPadX);
        out.priceHeight = std::ceil(std::abs(inkHeight) * out.scale + 2 * kPadY);
    }
    double extra = 0;
    if (!countdown_.isEmpty()) {
        out.countdown = countdown_;
        out.countdownScale = std::min(kCountdownScale * out.scale,
                                      float((inner - 2 * kPadX) / (advance * countdown_.size())));
        extra = std::ceil(std::abs(inkHeight) * out.countdownScale + (showPrice_ ? kPadY : 2 * kPadY));
    }
    const auto& bounds = frame.context.itemBounds;
    const double bottom = bounds.height() - (format_.unit.scaled() ? CrosshairLayer::kUnitTagReservePx : 0);
    const auto rows = axis_label::place(row.centreYDev / cam.dpr, bottom, out.priceHeight, extra);
    if (!rows.height) return {};
    out.countdownAbove = rows.countdownAbove;
    const double right = bounds.width() + frame.context.rightGutterPx + column - 1;
    out.pill = QRectF(QPointF(snap(right - width), snap(rows.top)), QPointF(snap(right), snap(rows.top + rows.height)));
    return out;
}

QRectF LastPriceLabel::countdownRow() const {
    if (next_.countdown.isEmpty()) return {};
    auto row = next_.pill;
    if (next_.countdownAbove) row.setBottom(row.bottom() - next_.priceHeight);
    else row.setTop(row.top() + next_.priceHeight);
    return row;
}

void LastPriceLabel::updateNodes(const ChartFrame&, LayerNodeContext& context) {
    if (!root_ || (next_.pill.isEmpty() && drawn_.pill.isEmpty()) || next_ == drawn_) return;
    drawn_ = next_;
    ++writes_;
    glyphs_.clear();
    if (!drawn_.pill.isEmpty()) {
        const double half = drawn_.priceHeight / 2;
        if (half > 0)
            line(context.atlas, priceText_, drawn_.scale,
                 drawn_.countdownAbove ? drawn_.pill.bottom() - half : drawn_.pill.top() + half);
        const double offset = half > 0 ? (drawn_.countdownAbove ? kPadY : -kPadY) / 2 : 0;
        if (!drawn_.countdown.isEmpty())
            line(context.atlas, drawn_.countdown, drawn_.countdownScale,
                 countdownRow().center().y() + offset);
    }
    text_.beginFrame(root_, context.window, context.atlas);
    if (!glyphs_.empty()) text_.submitGlyphs(glyphs_, ChartTextRenderer::Priority::High);
    text_.endFrame();
    const QColor c = theme::text(); // the price line's colour, so the pointer's grey badge reads apart
    const auto& p = drawn_.pill;
    const float x0 = float(p.left()), x1 = float(p.right()), y0 = float(p.top()), y1 = float(p.bottom());
    const float xs[] = {x0, x1, x0, x0, x1, x1}, ys[] = {y0, y0, y1, y1, y0, y1};
    auto* v = back_->geometry()->vertexDataAsColoredPoint2D();
    for (int i = 0; i < 6; ++i) v[i].set(xs[i], ys[i], uchar(c.red()), uchar(c.green()), uchar(c.blue()), 255);
    back_->geometry()->markVertexDataDirty();
    back_->markDirty(QSGNode::DirtyGeometry);
}

// Align the last digit's advance, so a running second cannot move the decimal.
void LastPriceLabel::line(const ChartTextAtlas& atlas, const QString& text, float scale, double centreY) {
    ChartTextRun run;
    run.text = text;
    run.color = theme::bg0();
    run.scale = scale;
    run.hAlign = ChartTextRun::HorizontalAlign::Left;
    run.vAlign = ChartTextRun::VerticalAlign::Center;
    run.useStableMetrics = true;
    run.pixelSnap = true;
    const double left = drawn_.pill.right() - kPadX - text.size() * atlas.glyph(u'0').advance * scale;
    run.anchor = {left + atlas.glyph(text.front()).bounds.left() * scale, centreY};
    ChartTextLayout::appendRun(atlas, run, glyphs_);
}
} // namespace chart
