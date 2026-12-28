#include "chart/layers/CrosshairBadge.hpp"
#include "chart/core/Crosshair.hpp"
#include "render/ChartTextLayout.hpp"
#include "themes/ThemePalette.hpp"
#include <QSGGeometryNode>
#include <QSGVertexColorMaterial>
#include <cmath>
#include <cstring>

namespace chart {
namespace {
constexpr int kPillVertices = 6;
}

CrosshairBadge::CrosshairBadge() {
    text_.reserve(crosshair::kTextCap);
    glyphs_.reserve(crosshair::kTextCap);
}

void CrosshairBadge::onRootRebuilt() {
    root_ = nullptr;
    back_ = nullptr;
    textRenderer_.onRootRebuilt();
    shown_ = false;
    pill_ = {};
}

QSGGeometryNode* CrosshairBadge::colouredMesh(int vertices) {
    auto* node = new QSGGeometryNode;
    auto* geometry = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), vertices);
    geometry->setDrawingMode(QSGGeometry::DrawTriangles);
    geometry->setVertexDataPattern(QSGGeometry::DynamicPattern);
    // Never zero vertices (the batch renderer would leave the node out of every batch):
    // hidden is degenerate (zeroed) quads.
    std::memset(geometry->vertexData(), 0, size_t(vertices) * sizeof(QSGGeometry::ColoredPoint2D));
    node->setGeometry(geometry);
    node->setFlag(QSGNode::OwnsGeometry);
    node->setMaterial(new QSGVertexColorMaterial);
    node->setFlag(QSGNode::OwnsMaterial);
    return node;
}

QSGNode* CrosshairBadge::createRoot() {
    root_ = new QSGNode;
    back_ = colouredMesh(kPillVertices);
    root_->appendChildNode(back_);
    root_->appendChildNode(textRenderer_.createRoot());
    return root_;
}

ChartTextRun CrosshairBadge::run() const {
    ChartTextRun run;
    run.text = text_; // shares text_'s buffer; released when the run goes
    run.color = accent_ ? QColor::fromRgb(accent_) : theme::text();
    run.scale = scale_;
    run.hAlign = ChartTextRun::HorizontalAlign::Left;
    run.vAlign = ChartTextRun::VerticalAlign::Center;
    run.useStableMetrics = true;
    run.pixelSnap = true;
    return run;
}

QSizeF CrosshairBadge::measure(const ChartTextAtlas& atlas, std::string_view text, float scale) {
    text_.resize(0);
    for (const char c : text) text_.append(QLatin1Char(c));
    scale_ = scale > 0 ? scale : 1.0f;
    QRectF rect;
    if (!ChartTextLayout::measureRunRect(atlas, run(), rect)) return {};
    return {std::ceil(rect.width() + 2 * kPadX), std::ceil(rect.height() + 2 * kPadY)};
}

void CrosshairBadge::show(QQuickWindow* window, const ChartTextAtlas& atlas, QRectF pill, double dpr) {
    if (!root_) return;
    const auto snap = [dpr](double v) { return std::round(v * dpr) / dpr; };
    pill = QRectF(QPointF(snap(pill.left()), snap(pill.top())), QPointF(snap(pill.right()), snap(pill.bottom())));
    // Centre the text's measured box in the pill: measure at a zero anchor, then shift.
    auto text = run();
    QRectF at;
    if (!ChartTextLayout::measureRunRect(atlas, text, at)) return hide(window, atlas);
    text.anchor = pill.center() - at.center();
    glyphs_.clear();
    ChartTextLayout::appendRun(atlas, text, glyphs_);
    textRenderer_.beginFrame(root_, window, atlas);
    textRenderer_.submitGlyphs(glyphs_, ChartTextRenderer::Priority::High);
    textRenderer_.endFrame();
    const QColor c = theme::press();
    const auto r = uchar(c.red()), g = uchar(c.green()), b = uchar(c.blue()); // opaque: premultiplied as is
    const float x0 = float(pill.left()), x1 = float(pill.right()), y0 = float(pill.top()), y1 = float(pill.bottom());
    const float xs[kPillVertices] = {x0, x1, x0, x0, x1, x1}, ys[kPillVertices] = {y0, y0, y1, y1, y0, y1};
    auto* v = back_->geometry()->vertexDataAsColoredPoint2D();
    for (int i = 0; i < kPillVertices; ++i) v[i].set(xs[i], ys[i], r, g, b, 255);
    back_->geometry()->markVertexDataDirty();
    back_->markDirty(QSGNode::DirtyGeometry);
    pill_ = pill;
    shown_ = true;
}

void CrosshairBadge::hide(QQuickWindow* window, const ChartTextAtlas& atlas) {
    if (!root_ || !shown_) return;
    textRenderer_.beginFrame(root_, window, atlas);
    textRenderer_.endFrame();
    std::memset(back_->geometry()->vertexData(), 0, kPillVertices * sizeof(QSGGeometry::ColoredPoint2D));
    back_->geometry()->markVertexDataDirty();
    back_->markDirty(QSGNode::DirtyGeometry);
    pill_ = {};
    shown_ = false;
}
} // namespace chart
