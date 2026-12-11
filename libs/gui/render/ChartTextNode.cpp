#include "ChartTextNode.hpp"

#include <algorithm>

#include <QMatrix4x4>
#include <QPointer>
#include <QQuickWindow>
#include <cstring>

// Render-thread only. A window's scene graph shares one upload of each atlas,
// including independently built, identical chart atlases. Nodes retain it, so the
// last node/root releases it; the registry holds only weak references. Invalidation
// clears every material before deleting the texture, even if nodes outlive the RHI.
class ChartTextTexture {
public:
    ChartTextTexture(const QImage& source, QQuickWindow* owner) : window(owner) {
        rebuild(source);
        invalidated = QObject::connect(owner, &QQuickWindow::sceneGraphInvalidated, owner, [this] {
            for (auto* node : nodes) node->setTexture(nullptr);
            texture.reset();
            window = nullptr;
        }, Qt::DirectConnection);
    }
    ~ChartTextTexture() { QObject::disconnect(invalidated); }

    bool matches(const QImage& source) {
        const auto key = source.cacheKey();
        for (const auto& [knownKey, equal] : imageMatches) if (knownKey == key) return equal;
        bool equal = false;
        if (image.size() == source.size()) {
            ++pixelComparisons;
            // Fresh atlases are RGB888; PNG cache loads can be RGB32. Compare
            // RGBA pixels once per independent image, including rejected images.
            equal = image.format() == source.format() ? image == source :
                image.convertToFormat(QImage::Format_RGBA8888) == source.convertToFormat(QImage::Format_RGBA8888);
        }
        imageMatches.emplace_back(key, equal);
        return equal;
    }

    void rebuild(const QImage& source) {
        std::unique_ptr<QSGTexture> next(window->createTextureFromImage(source));
        if (next && next->isAtlasTexture()) {
            if (auto* own = next->removedFromAtlas(); own && own != next.get()) next.reset(own);
        }
        if (next) {
            next->setFiltering(QSGTexture::Linear);
            next->setMipmapFiltering(QSGTexture::None);
            next->setHorizontalWrapMode(QSGTexture::ClampToEdge);
            next->setVerticalWrapMode(QSGTexture::ClampToEdge);
        }
        for (auto* node : nodes) node->setTexture(next.get());
        texture = std::move(next);
        image = source;
        imageMatches.clear();
        imageMatches.emplace_back(image.cacheKey(), true);
        pixelComparisons = 0;
    }

    static std::shared_ptr<ChartTextTexture> acquire(const QImage& image, QQuickWindow* window) {
        static thread_local std::vector<std::weak_ptr<ChartTextTexture>> textures;
        std::erase_if(textures, [](const auto& entry) { return entry.expired(); });
        for (const auto& entry : textures) {
            auto shared = entry.lock();
            if (shared->window == window && shared->texture && shared->matches(image)) return shared;
        }
        auto shared = std::make_shared<ChartTextTexture>(image, window);
        textures.push_back(shared);
        return shared;
    }

    QImage image;
    QPointer<QQuickWindow> window;
    std::unique_ptr<QSGTexture> texture;
    std::vector<ChartTextNode*> nodes;
    QMetaObject::Connection invalidated;
    std::vector<std::pair<qint64, bool>> imageMatches;
    quint64 pixelComparisons = 0;
};

quint64 ChartTextNode::atlasPixelComparisons() const {
    return m_atlasTexture ? m_atlasTexture->pixelComparisons : 0;
}

namespace {
class ChartTextShader final : public QSGMaterialShader {
public:
    ChartTextShader() {
        setShaderFileName(VertexStage, QStringLiteral(":/shaders/heatmap_msdf.vert.qsb"));
        setShaderFileName(FragmentStage, QStringLiteral(":/shaders/heatmap_msdf.frag.qsb"));
    }

    bool updateUniformData(RenderState& state, QSGMaterial* newMaterial, QSGMaterial* oldMaterial) override {
        Q_UNUSED(oldMaterial);
        auto* material = static_cast<ChartTextMaterial*>(newMaterial);
        QByteArray* data = state.uniformData();
        const int uniformSize = sizeof(float) * (16 + 4 + 4);
        if (data->size() != uniformSize) {
            data->resize(uniformSize);
        }

        bool changed = false;
        if (state.isMatrixDirty()) {
            const QMatrix4x4 matrix = state.combinedMatrix();
            std::memcpy(data->data(), matrix.constData(), 64);
            changed = true;
        }

        QVector4D color = material->color();
        color.setW(color.w() * state.opacity());
        std::memcpy(data->data() + 64, &color, sizeof(QVector4D));

        const QVector4D params(material->pxRange(), material->sdfBias(), material->distanceSign(), material->sprFloor());
        std::memcpy(data->data() + 80, &params, sizeof(QVector4D));
        changed = true;
        return changed;
    }

    void updateSampledImage(RenderState& state, int binding, QSGTexture** texture,
                            QSGMaterial* newMaterial, QSGMaterial* oldMaterial) override {
        Q_UNUSED(oldMaterial);
        auto* material = static_cast<ChartTextMaterial*>(newMaterial);
        if (binding == 1) {
            *texture = material->texture();
        }
        if (*texture) {
            (*texture)->commitTextureOperations(state.rhi(), state.resourceUpdateBatch());
        }
    }
};
} // namespace

ChartTextMaterial::ChartTextMaterial() {
    setFlag(QSGMaterial::Blending, true);
}

QSGMaterialType* ChartTextMaterial::type() const {
    static QSGMaterialType type;
    return &type;
}

QSGMaterialShader* ChartTextMaterial::createShader(QSGRendererInterface::RenderMode) const {
    return new ChartTextShader();
}

int ChartTextMaterial::compare(const QSGMaterial* other) const {
    const auto* rhs = static_cast<const ChartTextMaterial*>(other);
    if (m_texture != rhs->m_texture) {
        return m_texture < rhs->m_texture ? -1 : 1;
    }
    if (m_color != rhs->m_color) {
        if (m_color.x() != rhs->m_color.x()) return m_color.x() < rhs->m_color.x() ? -1 : 1;
        if (m_color.y() != rhs->m_color.y()) return m_color.y() < rhs->m_color.y() ? -1 : 1;
        if (m_color.z() != rhs->m_color.z()) return m_color.z() < rhs->m_color.z() ? -1 : 1;
        return m_color.w() < rhs->m_color.w() ? -1 : 1;
    }
    if (m_pxRange != rhs->m_pxRange) {
        return m_pxRange < rhs->m_pxRange ? -1 : 1;
    }
    if (m_sdfBias != rhs->m_sdfBias) return m_sdfBias < rhs->m_sdfBias ? -1 : 1;
    if (m_distanceSign != rhs->m_distanceSign) return m_distanceSign < rhs->m_distanceSign ? -1 : 1;
    if (m_sprFloor != rhs->m_sprFloor) return m_sprFloor < rhs->m_sprFloor ? -1 : 1;
    return 0;
}

void ChartTextMaterial::setColor(const QColor& color) {
    m_color = QVector4D(color.redF(), color.greenF(), color.blueF(), color.alphaF());
}

ChartTextNode::ChartTextNode()
    : m_geometry(QSGGeometry::defaultAttributes_TexturedPoint2D(), 0) {
    m_geometry.setDrawingMode(QSGGeometry::DrawTriangles);
    m_geometry.setVertexDataPattern(QSGGeometry::DynamicPattern);
    setGeometry(&m_geometry);
    setMaterial(&m_material);
}

ChartTextNode::~ChartTextNode() {
    releaseAtlas();
}

void ChartTextNode::releaseAtlas() {
    setTexture(nullptr);
    if (m_atlasTexture) std::erase(m_atlasTexture->nodes, this);
    m_atlasTexture.reset();
    m_imageKey = 0;
}

void ChartTextNode::setTexture(QSGTexture* texture) {
    if (m_texture == texture) return;
    const bool wasBlocked = isSubtreeBlocked();
    m_texture = texture;
    if (wasBlocked != isSubtreeBlocked()) markDirty(QSGNode::DirtySubtreeBlocked);
    m_texSubRect = texture ? texture->normalizedTextureSubRect() : QRectF(0.0, 0.0, 1.0, 1.0);
    updateMaterial();
}

void ChartTextNode::setAtlas(const QImage& image, QQuickWindow* window) {
    if (!window || image.isNull()) {
        releaseAtlas();
        return;
    }
    if (m_atlasTexture && m_texture && m_atlasTexture->window == window) {
        if (m_imageKey == image.cacheKey()) return;
        // An identical rebuild refreshes the upload for all existing users too.
        // A changed image gets its own upload until the old atlas's users rebind.
        if (m_atlasTexture->matches(image)) {
            if (m_atlasTexture->image.cacheKey() != image.cacheKey()) m_atlasTexture->rebuild(image);
            m_imageKey = image.cacheKey();
            return;
        }
    }
    auto shared = ChartTextTexture::acquire(image, window);
    releaseAtlas();
    m_atlasTexture = std::move(shared);
    m_atlasTexture->nodes.push_back(this);
    m_imageKey = image.cacheKey();
    setTexture(m_atlasTexture->texture.get());
}

void ChartTextNode::setColor(const QColor& color) {
    const QVector4D vec(color.redF(), color.greenF(), color.blueF(), color.alphaF());
    if (m_material.color() == vec) {
        return;
    }
    m_material.setColor(color);
    updateMaterial();
}

void ChartTextNode::setPxRange(float pxRange) {
    if (m_material.pxRange() == pxRange) {
        return;
    }
    m_material.setPxRange(pxRange);
    updateMaterial();
}

void ChartTextNode::setSdfBias(float sdfBias) {
    if (m_material.sdfBias() == sdfBias) {
        return;
    }
    m_material.setSdfBias(sdfBias);
    updateMaterial();
}

void ChartTextNode::setDistanceSign(float distanceSign) {
    if (m_material.distanceSign() == distanceSign) {
        return;
    }
    m_material.setDistanceSign(distanceSign);
    updateMaterial();
}

void ChartTextNode::setSprFloor(float sprFloor) {
    if (m_material.sprFloor() == sprFloor) {
        return;
    }
    m_material.setSprFloor(sprFloor);
    updateMaterial();
}

void ChartTextNode::updateGeometry(const std::vector<ChartGlyphInstance>& glyphs) {
    const int glyphCount = static_cast<int>(glyphs.size());
    if (glyphCount > m_capacityGlyphs) {
        // Grow 1.5x (from 256), not to the exact count: a rising glyph count
        // reallocates the geometry O(log n) times instead of every new maximum.
        m_capacityGlyphs = std::max({glyphCount, m_capacityGlyphs + m_capacityGlyphs / 2, 256});
        m_geometry.allocate(m_capacityGlyphs * 6);
        m_lastGlyphs = m_capacityGlyphs;
    }

    auto* vertices = m_geometry.vertexDataAsTexturedPoint2D();
    int dst = 0;
    for (int i = 0; i < glyphCount; ++i) {
        const ChartGlyphInstance& glyph = glyphs[i];
        const float x0 = static_cast<float>(glyph.rect.left());
        const float y0 = static_cast<float>(glyph.rect.top());
        const float x1 = static_cast<float>(glyph.rect.right());
        const float y1 = static_cast<float>(glyph.rect.bottom());
        const float u0 = static_cast<float>(m_texSubRect.left() + glyph.uv.left() * m_texSubRect.width());
        const float v0 = static_cast<float>(m_texSubRect.top() + glyph.uv.top() * m_texSubRect.height());
        const float u1 = static_cast<float>(m_texSubRect.left() + glyph.uv.right() * m_texSubRect.width());
        const float v1 = static_cast<float>(m_texSubRect.top() + glyph.uv.bottom() * m_texSubRect.height());

        vertices[dst + 0].set(x0, y0, u0, v0);
        vertices[dst + 1].set(x0, y1, u0, v1);
        vertices[dst + 2].set(x1, y0, u1, v0);
        vertices[dst + 3].set(x1, y0, u1, v0);
        vertices[dst + 4].set(x0, y1, u0, v1);
        vertices[dst + 5].set(x1, y1, u1, v1);
        dst += 6;
    }
    // Degenerate (zero) quads after the used ones: only what the last frame used
    // beyond this frame's count needs clearing (the rest is still zero).
    const int clearTo = std::max(m_lastGlyphs, glyphCount) * 6;
    if (dst < clearTo) {
        std::memset(vertices + dst, 0, sizeof(QSGGeometry::TexturedPoint2D) * (clearTo - dst));
    }
    m_lastGlyphs = glyphCount;

    markDirty(QSGNode::DirtyGeometry);
}

void ChartTextNode::reserve(int glyphs) {
    if (glyphs <= m_capacityGlyphs) {
        return;
    }
    m_capacityGlyphs = glyphs;
    m_geometry.allocate(m_capacityGlyphs * 6);
    m_lastGlyphs = m_capacityGlyphs; // the whole new allocation is cleared by the next update
    markDirty(QSGNode::DirtyGeometry);
}

bool ChartTextNode::vertexIsZero(int glyphIndex) const {
    if (glyphIndex < 0 || (glyphIndex + 1) * 6 > m_geometry.vertexCount()) {
        return false;
    }
    const auto* v = m_geometry.vertexDataAsTexturedPoint2D() + glyphIndex * 6;
    for (int i = 0; i < 6; ++i) {
        if (v[i].x != 0 || v[i].y != 0 || v[i].tx != 0 || v[i].ty != 0) {
            return false;
        }
    }
    return true;
}

void ChartTextNode::updateMaterial() {
    m_material.setTexture(m_texture);
    markDirty(QSGNode::DirtyMaterial);
}
