#include "TradeBubbleNode.hpp"
#include <QSGMaterial>
#include <QSGMaterialShader>
#include <cstring>
#include <algorithm>

namespace trade_bubble_mesh {
namespace {
class Shader final : public QSGMaterialShader {
public:
    Shader() {
        setShaderFileName(VertexStage, QStringLiteral(":/shaders/trade_bubble.vert.qsb"));
        setShaderFileName(FragmentStage, QStringLiteral(":/shaders/trade_bubble.frag.qsb"));
    }
    bool updateUniformData(RenderState& state, QSGMaterial*, QSGMaterial*) override {
        auto* data = state.uniformData();
        if (state.isMatrixDirty()) std::memcpy(data->data(), state.combinedMatrix().constData(), 64);
        const float opacity = state.opacity();
        std::memcpy(data->data() + 64, &opacity, 4);
        return true;
    }
};
class Material final : public QSGMaterial {
public:
    Material() { setFlag(Blending); }
    QSGMaterialType* type() const override { static QSGMaterialType t; return &t; }
    QSGMaterialShader* createShader(QSGRendererInterface::RenderMode) const override { return new Shader; }
    int compare(const QSGMaterial*) const override { return 0; }
};
}
const QSGGeometry::AttributeSet& attributes() {
    static const QSGGeometry::Attribute a[] = {
        QSGGeometry::Attribute::create(0, 2, QSGGeometry::FloatType, true),
        QSGGeometry::Attribute::create(1, 2, QSGGeometry::FloatType),
        QSGGeometry::Attribute::create(2, 4, QSGGeometry::FloatType),
        QSGGeometry::Attribute::create(3, 1, QSGGeometry::FloatType),
        QSGGeometry::Attribute::create(4, 4, QSGGeometry::FloatType),
        QSGGeometry::Attribute::create(5, 1, QSGGeometry::FloatType)};
    static const QSGGeometry::AttributeSet set{6, sizeof(Vertex), a};
    return set;
}
QSGMaterial* createMaterial() { return new Material; }
} // namespace trade_bubble_mesh
namespace {
constexpr int EmptyVertices = 6;
using trade_bubble_mesh::Vertex;
using trade_bubble_mesh::attributes;
}
TradeBubbleNode::TradeBubbleNode()
    : geometry_(attributes(), int(trade_bubbles::Layout::MaxBubbles * 6)),
      clipGeometry_(QSGGeometry::defaultAttributes_Point2D(), 4) {
    geometry_.setDrawingMode(QSGGeometry::DrawTriangles);
    geometry_.setVertexDataPattern(QSGGeometry::DynamicPattern);
    // Qt 6.10 can change the draw count without changing capacity. Qt 6.9
    // (the Windows baseline) keeps unused triangles degenerate instead.
    // The draw count never reaches 0: the batch renderer leaves a geometry node
    // that had no vertices out of every batch, and filling it later is never drawn
    // (TradeBubbleGpu tests). An empty mesh draws one degenerate quad.
    std::memset(geometry_.vertexData(), 0, trade_bubbles::Layout::MaxBubbles * 6 * sizeof(Vertex));
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    geometry_.setVertexCount(EmptyVertices);
#endif
    clipGeometry_.setDrawingMode(QSGGeometry::DrawTriangleStrip);
    clip_.setGeometry(&clipGeometry_);
    clip_.setIsRectangular(true);
    clip_.setFlag(OwnedByParent, false);
    transform_.setFlag(OwnedByParent, false);
    mesh_.setFlag(OwnedByParent, false);
    appendChildNode(&clip_);
    clip_.appendChildNode(&transform_);
    transform_.appendChildNode(&mesh_);
    mesh_.setGeometry(&geometry_);
    mesh_.setMaterial(trade_bubble_mesh::createMaterial());
    mesh_.setFlag(OwnsMaterial);
}
TradeBubbleNode::~TradeBubbleNode() {
    transform_.removeChildNode(&mesh_);
    clip_.removeChildNode(&transform_);
    removeChildNode(&clip_);
}
void TradeBubbleNode::sync(const trade_bubbles::Tape& tape, const TimeAxisMapping& m,
                          bool enabled, const chart::bubbles::Options& options, const trade_bubbles::StyleModel& style,
                          float opacityScale) {
    const auto look = trade_bubbles::clamped(style);
    auto clip = m.drawRect;
    if (bottomInset_ > 0) clip.setHeight(std::max(0.0, clip.height() - bottomInset_));
    if (clip_.clipRect() != clip) {
        clip_.setClipRect(clip);
        QSGGeometry::updateRectGeometry(&clipGeometry_, clip);
        clip_.markDirty(DirtyGeometry);
    }
    lastScanRows_ = rangeComparisons_ = 0;
    const bool slot = options.mode == chart::bubbles::Mode::Slot && m.appendMs > 0;
    const double start = slot ? std::floor(m.viewStartMs / m.appendMs) * m.appendMs : m.viewStartMs;
    const double end = slot ? std::ceil(m.viewEndMs / m.appendMs) * m.appendMs : m.viewEndMs;
    const auto window = enabled && m.valid ? tape.visible(start, end) : trade_bubbles::Window{};
    rangeComparisons_ = window.comparisons;
    const auto key = window.key();
    const auto scaleX = [](const TimeAxisMapping& map) { return map.drawRect.width() / (map.appendMs * map.srcRect.width()); };
    const auto scaleY = [](const TimeAxisMapping& map) { return map.drawRect.height() / (map.tickSize * map.srcRect.height()); };
    // Endpoint identities + count identify an unchanged range: the tape only
    // inserts rows and evicts its oldest row, never edits existing executions.
    // This also ignores updates outside the viewport and duplicate replay rows.
    if (tape_ == &tape && rebuildCount_ && key == windowKey_ && enabled_ == enabled && options_ == options && mapping_.appendMs == m.appendMs &&
        style_ == look && opacityScale_ == opacityScale && mapping_.valid == m.valid && mapping_.drawRect == m.drawRect &&
        scaleX(mapping_) == scaleX(m) && scaleY(mapping_) == scaleY(m) &&
        mapping_.priceToScreenY(m.viewMinPrice) == m.priceToScreenY(m.viewMinPrice) &&
        mapping_.viewMinPrice == m.viewMinPrice && mapping_.viewMaxPrice == m.viewMaxPrice) {
        QMatrix4x4 translation;
        if (!window.rows.empty()) {
            const double anchor = double(window.rows.front().timeMs);
            translation.translate(float(m.timeToScreenX(anchor)-mapping_.timeToScreenX(anchor)), 0.0f);
        }
        if (translation != transform_.matrix()) transform_.setMatrix(translation);
        return;
    }
    tape_ = &tape;
    windowKey_ = key; enabled_ = enabled; options_ = options;
    mapping_ = m; style_ = look; opacityScale_ = opacityScale;
    transform_.setMatrix(QMatrix4x4{});
    const auto bubbles = enabled ? layout_.build(window.rows, m, options, window.previousPrice, look) : std::span<const trade_bubbles::Bubble>{};
    lastScanRows_ = enabled ? layout_.scannedRows() : 0;
    ++rebuildCount_;
    auto* v = static_cast<Vertex*>(geometry_.vertexData());
    size_t count = 0;
    constexpr float corners[6][2] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};
    for (const auto& b : bubbles) {
        if (!(b.radius > 0)) continue;
        const auto& element = b.side == AggressorSide::Buy ? look.buy : look.sell;
        const auto c = element.color;
        const float alpha = float(element.opacity) * b.opacity * opacityScale;
        const auto ring = look.ring.color;
        const float ringAlpha = float(look.ring.opacity) * b.opacity * opacityScale;
        const double length = double(b.maxY) - b.minY;
        const float radius = float(chart::bubbles::capsuleHalfWidth(b.radius, length));
        if (!(radius > 0)) continue;
        const float halfLength = float(length / (2 * radius));
        if (!std::isfinite(halfLength)) continue;
        const float centreY = float((double(b.minY) + b.maxY) / 2);
        for (const auto& uv : corners) {
            const float x = b.x + uv[0] * radius;
            const float y = float(centreY + uv[1] * (length / 2 + radius));
            v[count++] = {x, y, uv[0], uv[1] * (halfLength + 1),
                          c.r/255.f*alpha, c.g/255.f*alpha, c.b/255.f*alpha, alpha, halfLength,
                          ring.r/255.f*ringAlpha, ring.g/255.f*ringAlpha, ring.b/255.f*ringAlpha, ringAlpha,
                          look.ring.visible ? float(look.ring.width / radius) : 0.f};
        }
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    if (!count) std::fill_n(v, EmptyVertices, Vertex{});
    geometry_.setVertexCount(std::max(int(count), EmptyVertices));
#else
    if (int(count) < usedVertexCount_)
        std::fill(v + count, v + usedVertexCount_, Vertex{});
#endif
    const bool drawn = count || usedVertexCount_;
    usedVertexCount_ = int(count);
    // A dirty mark after synchronization asks the window for another frame:
    // nothing drawn before or now leaves the scene graph untouched.
    if (!drawn) return;
    ++dirtyMarks_;
    geometry_.markVertexDataDirty();
    mesh_.markDirty(DirtyGeometry);
}

void TradeBubbleNode::clear() {
    enabled_ = false;
    tape_ = nullptr;
    if (!usedVertexCount_) return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    std::fill_n(static_cast<Vertex*>(geometry_.vertexData()), EmptyVertices, Vertex{});
    geometry_.setVertexCount(EmptyVertices);
#else
    std::fill_n(static_cast<Vertex*>(geometry_.vertexData()), usedVertexCount_, Vertex{});
#endif
    usedVertexCount_ = 0;
    ++dirtyMarks_;
    geometry_.markVertexDataDirty();
    mesh_.markDirty(DirtyGeometry);
}
