#include "chart/layers/LadderLayer.hpp"
#include "chart/layers/LadderGrid.hpp"
#include "chart/core/ChartFrame.hpp"
#include "render/ChartTextRenderer.hpp"
#include "SentinelLogging.hpp"
#include <QElapsedTimer>
#include <QSGClipNode>
#include <QSGGeometryNode>
#include <QSGOpacityNode>
#include <QSGVertexColorMaterial>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace chart {
namespace {
constexpr int kVerticesPerBar = 6;
constexpr int kMaxVertices = LadderSnapshot::kMaxRows * 2 * kVerticesPerBar;
struct Rgba { uchar r, g, b, a; };
// Liquidity colours only (principle 1): every bar takes its side's colour, the Electric
// palette's top stops (bid cyan, ask amber). Plain bars at half alpha; wall bars (the
// radar) stronger; a hot wall (a recent flicker) brighter still: its side's colour lifted
// toward white at full alpha. Straight values here (the owner tunes them live), stored
// premultiplied (QSGVertexColorMaterial).
constexpr Rgba premultiply(Rgba c) {
    return {uchar((c.r * c.a + 127) / 255), uchar((c.g * c.a + 127) / 255), uchar((c.b * c.a + 127) / 255), c.a};
}
constexpr Rgba kBidSrgb{0, 255, 255, 128};
constexpr Rgba kAskSrgb{255, 200, 0, 128};
constexpr Rgba kBidWallSrgb{0, 255, 255, 220};
constexpr Rgba kAskWallSrgb{255, 200, 0, 220};
constexpr Rgba kBidHotSrgb{170, 255, 255, 255};
constexpr Rgba kAskHotSrgb{255, 228, 128, 255};
constexpr Rgba kBid = premultiply(kBidSrgb);
constexpr Rgba kAsk = premultiply(kAskSrgb);
constexpr Rgba kBidWall = premultiply(kBidWallSrgb);
constexpr Rgba kAskWall = premultiply(kAskWallSrgb);
constexpr Rgba kBidHot = premultiply(kBidHotSrgb);
constexpr Rgba kAskHot = premultiply(kAskHotSrgb);

struct SideColours { uint8_t large, hot; Rgba plain, wall, hotWall; };
constexpr SideColours kBidColours{LadderRow::kBidLarge, LadderRow::kBidHot, kBid, kBidWall, kBidHot};
constexpr SideColours kAskColours{LadderRow::kAskLarge, LadderRow::kAskHot, kAsk, kAskWall, kAskHot};

Rgba barColour(const LadderSnapshot& s, uint8_t flags, const SideColours& side) {
    if (!s.radar || !(flags & side.large)) return side.plain;
    return (flags & side.hot) ? side.hotWall : side.wall;
}

// A vertex-colour triangle node of a fixed capacity, drawing nothing yet.
QSGGeometryNode* colouredNode(int capacity) {
    auto* node = new QSGGeometryNode();
    auto* geometry = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), capacity);
    geometry->setDrawingMode(QSGGeometry::DrawTriangles);
    geometry->setVertexDataPattern(QSGGeometry::DynamicPattern);
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    geometry->setVertexCount(0);
#else
    std::memset(geometry->vertexData(), 0, size_t(capacity) * sizeof(QSGGeometry::ColoredPoint2D));
#endif
    node->setGeometry(geometry);
    node->setFlag(QSGNode::OwnsGeometry);
    node->setMaterial(new QSGVertexColorMaterial());
    node->setFlag(QSGNode::OwnsMaterial);
    return node;
}

// Draws `used` vertices: degenerate (zeroed) after them on Qt before 6.10.
void commitVertices(QSGGeometryNode* node, int used, int& previous) {
    auto* geometry = node->geometry();
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    geometry->setVertexCount(used);
#else
    auto* v = geometry->vertexDataAsColoredPoint2D();
    if (used < previous) std::memset(v + used, 0, size_t(previous - used) * sizeof(*v));
#endif
    previous = used;
    geometry->markVertexDataDirty();
    node->markDirty(QSGNode::DirtyGeometry);
}

// A row holding both sides splits on the device pixel edge nearest its middle when each
// half gets at least one device pixel; false when it cannot.
bool splitRow(float yTop, float yBottom, float dpr, float& mid) {
    mid = std::round(0.5f * (yTop + yBottom) * dpr) / dpr;
    return mid - yTop >= 1.0f / dpr - 1e-4f && yBottom - mid >= 1.0f / dpr - 1e-4f;
}

void writeBar(QSGGeometry::ColoredPoint2D* v, float x0, float x1, float y0, float y1, Rgba c) {
    const float xs[kVerticesPerBar] = {x0, x1, x0, x0, x1, x1};
    const float ys[kVerticesPerBar] = {y0, y0, y1, y1, y0, y1};
    for (int i = 0; i < kVerticesPerBar; ++i) v[i].set(xs[i], ys[i], c.r, c.g, c.b, c.a);
}
// Bars end at the zone's right edge (the pane's) and grow left: zone width x size / peak.
struct ZoneBars { float right, length, peak, dpr; };

// One row's bars; returns how many. Both sides: the ask in the upper half, the bid in the
// lower; one side, or a row too thin to split: the shorter bar over the longer.
int writeRow(QSGGeometry::ColoredPoint2D* v, const LadderSnapshot& s, const LadderRow& row, const ZoneBars& z,
             float yTop, float yBottom) {
    int count = 0;
    const auto bar = [&](bool bid, float y0, float y1) {
        const float size = bid ? row.bid : row.ask;
        if (!(size > 0)) return;
        // At least one device pixel long: a small level beside a large one is not an empty row.
        const float length = std::max(z.length * size / z.peak, 1.0f / z.dpr);
        writeBar(v + (count++) * kVerticesPerBar, z.right - length, z.right, y0, y1,
                 barColour(s, row.flags, bid ? kBidColours : kAskColours));
    };
    float split = 0;
    if (row.bid > 0 && row.ask > 0 && splitRow(yTop, yBottom, z.dpr, split)) {
        bar(false, yTop, split);
        bar(true, split, yBottom);
        return count;
    }
    const bool bidFirst = row.bid >= row.ask;
    bar(bidFirst, yTop, yBottom);
    bar(!bidFirst, yTop, yBottom);
    return count;
}
} // namespace

LadderMailbox::LadderMailbox()
    : back_(std::make_unique<LadderSnapshot>()), pending_(std::make_unique<LadderSnapshot>()) {}
LadderMailbox::~LadderMailbox() = default;

void LadderMailbox::post() {
    std::lock_guard<std::mutex> lock(mutex_);
    back_.swap(pending_);
    fresh_ = true;
}

bool LadderMailbox::take(std::unique_ptr<LadderSnapshot>& current, uint64_t minGeneration) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!fresh_) return false;
    fresh_ = false;
    if (pending_->generation < minGeneration) return false;
    current.swap(pending_);
    return true;
}

LadderLayer::LadderLayer() : current_(std::make_unique<LadderSnapshot>()) {}
LadderLayer::~LadderLayer() = default;

void LadderLayer::onRootRebuilt() {
    gate_ = nullptr;
    clip_ = nullptr;
    bars_ = nullptr;
    badges_ = nullptr;
    built_ = false;
    badgesBuilt_ = false;
    reserved_ = false; // the text renderer drops its nodes with the root
}

QSGNode* LadderLayer::createContainer() {
    gate_ = new QSGOpacityNode();
    gate_->setOpacity(0.0);
    clip_ = new QSGClipNode();
    auto* clipGeometry = new QSGGeometry(QSGGeometry::defaultAttributes_Point2D(), 4);
    clipGeometry->setDrawingMode(QSGGeometry::DrawTriangleStrip);
    clip_->setGeometry(clipGeometry);
    clip_->setFlag(QSGNode::OwnsGeometry);
    clip_->setIsRectangular(true);
    bars_ = colouredNode(kMaxVertices);
    clip_->appendChildNode(bars_);
    gate_->appendChildNode(clip_);
    badges_ = colouredNode(kMaxBadgeVertices); // left of the zone: not under its clip
    gate_->appendChildNode(badges_);
    vertices_ = 0;
    badgeVertices_ = 0;
    ++creations_;
    return gate_;
}

bool LadderLayer::drawable(const ChartFrame& frame) const {
    const auto& cam = frame.context.raster;
    const auto& s = *current_;
    if (frame.context.overlays.ladderPx <= 0 || !cam.valid || !(cam.tick > 0) || !s.valid) return false;
    if (s.rowCount <= 0 || std::abs(s.binPrice() - cam.tick) > 1e-9 * cam.tick) return false;
    return cam.drawnMaxPrice > double(s.binLo) * s.binPrice() &&
           cam.drawnMinPrice < double(s.binLo + s.rowCount) * s.binPrice();
}

void LadderLayer::sync(const ChartFrame& frame) {
    const auto& cam = frame.context.raster;
    if (mailbox_.take(current_, generation_)) generation_ = current_->generation;
    drawing_ = drawable(frame);
    if (frame.context.overlays.ladderPx <= 0 || !cam.valid || !(cam.tick > 0)) return;
    // Built for another frame (tick, rows or drag): ask the feed once per snapshot.
    const auto window = marketWindow(cam.drawnMinPrice, cam.drawnMaxPrice, cam.tick);
    if (window.hi < 0) return; // no row can be in view
    const auto& s = *current_;
    if (drawing_ && window.lo >= s.binLo && window.hi < s.binLo + s.rowCount) return;
    const bool sameFrame = s.evalTick == cam.tick && s.evalLo == window.lo && s.evalHi == window.hi;
    if (!sameFrame && requestedFor_ != s.serial) {
        requestedFor_ = s.serial;
        wantsRepublish_.store(true);
    }
}

void LadderLayer::updateNodes(const ChartFrame& frame, LayerNodeContext& context) {
    if (!gate_) return;
    const double opacity = drawing_ ? 1.0 : 0.0;
    if (gate_->opacity() != opacity) gate_->setOpacity(opacity);
    if (!drawing_) return;
    const auto& f = frame.context;
    const Key key{current_->serial, f.raster.topF, f.raster.rowPxF, f.raster.tick, f.raster.dpr,
                  f.itemBounds.x() + f.itemBounds.width(), f.overlays.ladderPx, f.surfaceBounds.top(),
                  f.surfaceBounds.height(), context.atlasReady ? &context.atlas : nullptr};
    if (built_ && key == key_) return;
    key_ = key;
    built_ = true;
    rebuild(frame);
}

void LadderLayer::rebuild(const ChartFrame& frame) {
    const auto& f = frame.context;
    const auto& cam = f.raster;
    const auto& s = *current_;
    const QRectF zone = ladderZone(key_.right, key_.width, f.surfaceBounds);
    if (clip_->clipRect() != zone) {
        clip_->setClipRect(zone);
        QSGGeometry::updateRectGeometry(clip_->geometry(), zone);
        clip_->markDirty(QSGNode::DirtyGeometry);
    }
    const double bin = s.binPrice();
    const auto window = ladderWindow(cam.drawnMinPrice, cam.drawnMaxPrice, bin);
    const int first = int(std::max<int64_t>(0, window.lo - s.binLo));
    const int last = int(std::min<int64_t>(s.rowCount - 1, window.hi - s.binLo));
    float peak = 0;
    for (int i = first; i <= last; ++i) peak = std::max({peak, s.rows[size_t(i)].bid, s.rows[size_t(i)].ask});
    const ZoneBars zoneBars{float(zone.right()), float(zone.width()), peak, float(cam.dpr)};
    auto* v = bars_->geometry()->vertexDataAsColoredPoint2D();
    int count = 0;
    for (int i = first; peak > 0 && i <= last; ++i) {
        const auto& row = s.rows[size_t(i)];
        const double k = double(s.binLo + i);
        const float yTop = float(f.surfaceBounds.top() + cam.yDev((k + 1) * bin) / cam.dpr);
        const float yBottom = float(f.surfaceBounds.top() + cam.yDev(k * bin) / cam.dpr);
        count += writeRow(v + count * kVerticesPerBar, s, row, zoneBars, yTop, yBottom);
    }
    commitVertices(bars_, count * kVerticesPerBar, vertices_);
    ++dirtyMarks_;
    badgesBuilt_ = false;
    ++rebuilds_;
}

void LadderLayer::rebuildBadges(const ChartFrame& frame) {
    QElapsedTimer timer;
    timer.start();
    badgeLayout_.layout(*current_, frame.context, key_.atlas);
    commitVertices(badges_, badgeLayout_.writeGeometry(badges_->geometry()->vertexDataAsColoredPoint2D()),
                   badgeVertices_);
    ++dirtyMarks_;
    if (!current_->radar || !key_.atlas) return; // no layout ran
    const auto& st = badgeLayout_.stats();
    sLog_Probe("ladder.badges", "serial=" << current_->serial << " rows=" << st.rowBadges << " dropped=" << st.dropped
               << " pills=" << st.edgePills << " glyphs=" << st.glyphs << " vertices=" << badgeVertices_
               << " ns=" << timer.nsecsElapsed());
}

bool LadderLayer::reserveText(ChartTextRenderer& text) const {
    for (const QRgb colour : {kBidText, kAskText, kBidHotText, kAskHotText})
        if (!text.reserve(QColor::fromRgba(colour), kMaxBadgeGlyphs)) return false;
    return text.reserve(QColor::fromRgba(kDistanceText), kEdgePills * kBadgeChars);
}

void LadderLayer::submitLabels(const ChartFrame& frame, LayerNodeContext& context) {
    if (!gate_ || !drawing_) return;
    if (!badgesBuilt_) {
        badgesBuilt_ = true;
        rebuildBadges(frame);
    }
    if (!current_->radar || !context.atlasReady) return;
    if (!reserved_) reserved_ = reserveText(context.text);
    if (!badgeLayout_.glyphs().empty())
        context.text.submitGlyphs(badgeLayout_.glyphs(), ChartTextRenderer::Priority::Low);
}

void LadderLayer::afterRendering() {
    if (wantsRepublish_.exchange(false) && republish_) republish_();
}
} // namespace chart
