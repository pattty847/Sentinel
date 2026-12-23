#include "render/ChartTextRenderer.hpp"
#include "render/AxisTextService.hpp"
#include "render/heatmap/HeatmapLabelLayout.hpp"
#include "chart/layers/FootprintCellsLayer.hpp"
#include "chart/layers/ProfileLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include "ProfileRenderFixture.hpp"
#include "config/AgentHostMode.hpp"
#include "../support/TestPaths.hpp"
#include <QGuiApplication>
#include <QPointer>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <array>
#include <cstdlib>
#include <memory>
#include <iostream>
#include <new>
#include <set>

namespace {
thread_local bool counting = false;
thread_local size_t allocations = 0;
}
void* operator new(std::size_t size) {
    if (counting) ++allocations;
    if (void* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }

namespace {
ChartTextAtlas::BuildParams params() {
    ChartTextAtlas::BuildParams p;
    p.fontFamily = "Roboto Mono";
    p.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    p.fontPx = 64;
    p.pxRange = 4;
    p.charset = QStringLiteral(" 0123456789.+-,:/<>$%kMBABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                               "\u0394\u00B1\u00B7\u2212\u03A3");
    return p;
}
QSGTexture* texture(ChartTextNode* node) {
    return static_cast<ChartTextMaterial*>(node->material())->texture();
}
void collect(QSGNode* root, std::vector<ChartTextNode*>& out) {
    if (auto* text = dynamic_cast<ChartTextNode*>(root)) out.push_back(text);
    for (auto* child = root->firstChild(); child; child = child->nextSibling()) collect(child, out);
}
std::vector<ChartTextNode*> nodes(QSGNode* root) {
    std::vector<ChartTextNode*> out;
    collect(root, out);
    return out;
}
std::set<QSGTexture*> textures(QSGNode* root) {
    std::set<QSGTexture*> out;
    for (auto* node : nodes(root)) if (texture(node)) out.insert(texture(node));
    return out;
}
struct ChartTextTextureTest : testing::Test {
    QQuickWindow window; // software textures: real QSGTexture ownership, no GPU draw
    ChartTextAtlas atlas;
    ChartTextRenderer price, time;
    std::unique_ptr<QSGNode> root = std::make_unique<QSGNode>();
    // Default heatmap chart with both label inks visible, plus the separate time axis.
    const std::vector<ChartGlyphInstance> glyphs{
        {{1, 2, 10, 12}, {0.1, 0.2, 0.1, 0.2}, AxisTextService::textColor(), {}},
        {{12, 2, 10, 12}, {0.2, 0.2, 0.1, 0.2}, QColor::fromRgba(heatmap::gpu::HeatmapLabelLayout::kLightText), {}},
        {{23, 2, 10, 12}, {0.3, 0.2, 0.1, 0.2}, QColor::fromRgba(heatmap::gpu::HeatmapLabelLayout::kDarkText), {}}};
    void SetUp() override { ASSERT_TRUE(atlas.build(params())); }
    void draw(ChartTextRenderer& renderer, const std::vector<ChartGlyphInstance>& data) {
        renderer.beginFrame(root.get(), &window, atlas);
        renderer.submitGlyphs(data, ChartTextRenderer::Priority::High);
        renderer.endFrame();
    }
    void drawBoth() { draw(price, glyphs); draw(time, {glyphs.front()}); }
};

TEST_F(ChartTextTextureTest, ColoursLayersAndIndependentChartsShareOneUploadWithoutFrameAllocations) {
    EXPECT_TRUE(textures(root.get()).empty()); // lazy: no text nodes yet
    drawBoth();
    ASSERT_EQ(nodes(root.get()).size(), 4u);
    ASSERT_EQ(textures(root.get()).size(), 1u);
    auto* shared = *textures(root.get()).begin();
    EXPECT_EQ(shared->filtering(), QSGTexture::Linear);
    EXPECT_EQ(shared->mipmapFiltering(), QSGTexture::None);
    EXPECT_EQ(shared->horizontalWrapMode(), QSGTexture::ClampToEdge);
    EXPECT_EQ(shared->verticalWrapMode(), QSGTexture::ClampToEdge);
    const auto bytes = qint64(4) * atlas.image().width() * atlas.image().height();
    std::cout << "Default chart text fixture: 4 -> 1 textures; atlas=" << atlas.image().width()
              << 'x' << atlas.image().height() << "; RGBA bytes=" << bytes * 4 << " -> "
              << bytes << "; saved=" << bytes * 3 << '\n';

    // Explicit formats: coverage must not depend on which test first warms the PNG cache.
    for (const auto format : {QImage::Format_RGB888, QImage::Format_RGB32}) {
        const QImage independent = atlas.image().convertToFormat(format).copy();
        ASSERT_EQ(independent.format(), format);
        ASSERT_NE(independent.cacheKey(), atlas.image().cacheKey());
        auto* direct = new ChartTextNode;
        root->appendChildNode(direct);
        direct->setAtlas(independent, &window);
        ASSERT_EQ(texture(direct), shared) << "independent chart images share across formats";
    }

    allocations = 0;
    counting = true;
    for (int i = 0; i < 20; ++i) draw(price, glyphs);
    counting = false;
    EXPECT_EQ(allocations, 0u);
    EXPECT_EQ(textures(root.get()).size(), 1u);
    EXPECT_EQ(*textures(root.get()).begin(), shared);
}

TEST_F(ChartTextTextureTest, FootprintFillChangesUseTheInksReservedByTheFirstFrame) {
    using Fill = chart::FootprintFill;
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    layer.presentation().dustNotional = 0;
    chart::ChartFrame frame;
    auto& f = frame.context;
    f.overlays.footprint = true;
    f.time.activeTimeframeMs = 1000;
    f.surfaceBounds = {0, 0, 200, 180};
    f.raster = chart_raster::computeRaster({1000, 3000, 95, 105, {}, 1000, 1, 200, 180, 1}, {});
    auto& data = layer.mailbox().back();
    data.valid = true; data.tick = 1; data.timeframeMs = 1000;
    data.barCount = 1; data.cellCount = 2;
    data.bars[0] = {.startMs = 1000, .baseScale = 100, .cellCount = 2, .maxSideVol = 440, .lowRow = 100, .highRow = 102};
    data.cells[0] = {100, 1, 240, 440};
    data.cells[1] = {101, 1, 170, 270};
    layer.mailbox().post();
    auto* container = layer.createContainer();
    root->appendChildNode(container);
    chart::LayerNodeContext context{&window, container, price, atlas, true};
    const auto drawFill = [&](Fill fill) {
        layer.presentation().fill = fill;
        layer.sync(frame); layer.updateNodes(frame, context);
        price.beginFrame(root.get(), &window, atlas);
        layer.submitLabels(frame, context);
        price.endFrame();
    };
    drawFill(Fill::Intensity);
    ASSERT_EQ(price.textureCount(), 4) << "Light and dark ink for both normal and heavy volume";
    const auto glyphCount = price.submittedGlyphs();
    ASSERT_GT(glyphCount, 0);
    for (const auto fill : {Fill::Length, Fill::Both, Fill::Intensity}) {
        allocations = 0;
        counting = true;
        drawFill(fill);
        counting = false;
        EXPECT_EQ(allocations, 0u);
        EXPECT_EQ(price.submittedGlyphs(), glyphCount);
    }
}

TEST_F(ChartTextTextureTest, EqualImageIsComparedOnlyOnceAcrossNewNodes) {
    const QImage source = atlas.image().convertToFormat(QImage::Format_RGB888);
    const QImage independent = source.convertToFormat(QImage::Format_RGB32);
    ASSERT_NE(source.cacheKey(), independent.cacheKey());
    ASSERT_EQ(source.format(), QImage::Format_RGB888);
    ASSERT_EQ(independent.format(), QImage::Format_RGB32);
    ChartTextNode first;
    first.setAtlas(source, &window);
    ASSERT_NE(texture(&first), nullptr);
    EXPECT_EQ(first.atlasPixelComparisons(), 0u);
    std::array<ChartTextNode, 120> peers; // six nodes per session, twenty sessions
    for (auto& peer : peers) {
        peer.setAtlas(independent, &window);
        ASSERT_EQ(texture(&peer), texture(&first));
    }
    EXPECT_EQ(first.atlasPixelComparisons(), 1u);
    for (auto& peer : peers) peer.setAtlas(independent, &window);
    EXPECT_EQ(first.atlasPixelComparisons(), 1u) << "warm binds do no further pixel comparisons";
}

TEST_F(ChartTextTextureTest, RejectedImageIsComparedOnlyOnceAcrossNewNodes) {
    const QImage source = atlas.image().convertToFormat(QImage::Format_RGB888);
    QImage different = source.copy();
    const auto pixel = source.pixel(0, 0);
    different.setPixelColor(0, 0, QColor(qRed(pixel) ^ 1, qGreen(pixel), qBlue(pixel)));
    ChartTextNode first;
    first.setAtlas(source, &window);
    ASSERT_NE(texture(&first), nullptr);
    std::array<ChartTextNode, 120> peers;
    for (auto& peer : peers) {
        peer.setAtlas(different, &window);
        ASSERT_NE(texture(&peer), texture(&first));
        ASSERT_EQ(texture(&peer), texture(&peers.front()));
    }
    EXPECT_EQ(first.atlasPixelComparisons(), 1u) << "cache rejected images as well as matches";
    EXPECT_EQ(peers.front().atlasPixelComparisons(), 0u) << "the uploaded image is already known";
}

TEST_F(ChartTextTextureTest, TexturelessNodesAreBlockedWithoutLosingGeometry) {
    ChartTextNode node;
    QSGNode* sceneNode = &node; // use the scene graph's virtual blocking query
    node.reserve(64);
    node.updateGeometry(glyphs);
    EXPECT_TRUE(sceneNode->isSubtreeBlocked());
    node.setAtlas(atlas.image(), &window);
    ASSERT_FALSE(sceneNode->isSubtreeBlocked());
    const auto* vertices = node.geometry()->vertexData();
    const auto vertexCount = node.geometry()->vertexCount();
    ASSERT_GT(vertexCount, 0);
    node.setAtlas({}, nullptr);
    EXPECT_EQ(texture(&node), nullptr);
    EXPECT_TRUE(sceneNode->isSubtreeBlocked());
    node.updateGeometry(glyphs); // even retained or newly written quads cannot draw without a sampler
    EXPECT_TRUE(sceneNode->isSubtreeBlocked());
    node.setAtlas(atlas.image(), &window);
    EXPECT_FALSE(sceneNode->isSubtreeBlocked());
    EXPECT_EQ(node.geometry()->vertexData(), vertices);
    EXPECT_EQ(node.geometry()->vertexCount(), vertexCount);
    ASSERT_TRUE(QMetaObject::invokeMethod(&window, "sceneGraphInvalidated", Qt::DirectConnection));
    EXPECT_TRUE(sceneNode->isSubtreeBlocked());
    EXPECT_EQ(texture(&node), nullptr);
}

TEST(ChartTextTexture, SharedTextureMaterialsKeepAllShaderParametersDistinct) {
    ChartTextMaterial a, b;
    EXPECT_EQ(a.compare(&b), 0);
    const std::array setters{&ChartTextMaterial::setPxRange, &ChartTextMaterial::setSdfBias,
                             &ChartTextMaterial::setDistanceSign, &ChartTextMaterial::setSprFloor};
    const std::array defaults{4.0f, 0.0f, -1.0f, 2.0f};
    for (size_t i = 0; i < setters.size(); ++i) {
        SCOPED_TRACE(i);
        (b.*setters[i])(defaults[i] + 0.25f);
        EXPECT_NE(a.compare(&b), 0) << "shared textures must not batch different MSDF params";
        EXPECT_EQ(a.compare(&b), -b.compare(&a));
        (b.*setters[i])(defaults[i]);
        EXPECT_EQ(a.compare(&b), 0);
    }
}

TEST_F(ChartTextTextureTest, RebuiltAtlasRebindsIdleColoursAndReleasesPreviousUpload) {
    drawBoth();
    ASSERT_EQ(textures(root.get()).size(), 1u);
    auto p = params();
    for (int rebuild = 0; rebuild < 3; ++rebuild) {
        SCOPED_TRACE(rebuild);
        QPointer<QSGTexture> old = *textures(root.get()).begin();
        const auto oldSize = old->textureSize();
        if (rebuild == 1) { // changed pixels, same dimensions
            const QChar first = p.charset.at(1);
            p.charset[1] = p.charset.at(2);
            p.charset[2] = first;
        }
        if (rebuild == 2) p.fontPx = 72; // size/DPR-style rebuild
        ASSERT_TRUE(atlas.build(p)); // first iteration: even identical pixels are a new atlas
        draw(price, {glyphs.front()}); // two retained but unused colour buckets
        if (rebuild > 0) ASSERT_FALSE(old.isNull()) << "the sibling layer still owns the old atlas";
        draw(time, {});
        EXPECT_TRUE(old.isNull()) << "no old texture retained by idle colours/layers";
        ASSERT_EQ(textures(root.get()).size(), 1u);
        EXPECT_EQ((*textures(root.get()).begin())->textureSize(), atlas.image().size());
        if (rebuild < 2) EXPECT_EQ(atlas.image().size(), oldSize);
        for (auto* node : nodes(root.get())) {
            ASSERT_NE(texture(node), nullptr);
            EXPECT_EQ(texture(node)->textureSize(), atlas.image().size());
        }
    }
}

TEST_F(ChartTextTextureTest, RootTeardownAndRecreationReleaseAndRecreateOneUpload) {
    for (int generation = 0; generation < 4; ++generation) {
        drawBoth();
        ASSERT_EQ(textures(root.get()).size(), 1u);
        QPointer<QSGTexture> old = *textures(root.get()).begin();
        root.reset(); // arbitrary sibling destruction order; material never owns the shared texture
        EXPECT_TRUE(old.isNull());
        price.onRootRebuilt();
        time.onRootRebuilt();
        root = std::make_unique<QSGNode>();
    }
}

TEST_F(ChartTextTextureTest, SceneGraphInvalidationClearsLiveMaterialsAndSeparatesWindows) {
    drawBoth();
    ASSERT_EQ(textures(root.get()).size(), 1u);
    QQuickWindow otherWindow;
    ChartTextNode other;
    other.setAtlas(atlas.image(), &otherWindow);
    ASSERT_NE(texture(&other), nullptr);
    ASSERT_NE(texture(&other), *textures(root.get()).begin());
    QPointer<QSGTexture> survivor = texture(&other);
    QPointer<QSGTexture> old = *textures(root.get()).begin();
    ASSERT_TRUE(QMetaObject::invokeMethod(&window, "sceneGraphInvalidated", Qt::DirectConnection));
    EXPECT_TRUE(old.isNull());
    for (auto* node : nodes(root.get())) EXPECT_EQ(texture(node), nullptr);
    EXPECT_FALSE(survivor.isNull());
    drawBoth();
    ASSERT_EQ(textures(root.get()).size(), 1u);
    EXPECT_NE(*textures(root.get()).begin(), survivor.data());
    other.setAtlas(atlas.image(), &window); // moving a node to this context releases its old upload
    EXPECT_TRUE(survivor.isNull());
    EXPECT_EQ(texture(&other), *textures(root.get()).begin());
}

TEST_F(ChartTextTextureTest, WithdrawingAtlasClearsEveryRetainedBucket) {
    drawBoth();
    ASSERT_EQ(textures(root.get()).size(), 1u);
    QPointer<QSGTexture> old = *textures(root.get()).begin();
    atlas = ChartTextAtlas{};
    draw(price, {});
    draw(time, {});
    EXPECT_TRUE(old.isNull());
    for (auto* node : nodes(root.get())) {
        EXPECT_EQ(texture(node), nullptr);
        EXPECT_TRUE(node->vertexIsZero(0));
        EXPECT_TRUE(node->isSubtreeBlocked());
    }
}

TEST_F(ChartTextTextureTest, ProfileTagsAndTpoUseTheChartUploadAcrossRebuildAndInvalidation) {
    chart::ProfileLayer profiles;
    profiles.presentation().enabled = true;
    profiles.presentation().naked = profile_render::Naked::All;
    profiles.mailbox().post(profile_scene::nakedSnapshot());
    chart::ChartFrame frame;
    frame.context.raster = profile_scene::camera(1920, 600);
    frame.context.itemBounds = frame.context.surfaceBounds = {0, 0, 1920, 600};
    frame.context.surfaceDpr = 1;
    profiles.sync(frame);
    auto* container = profiles.createContainer();
    root->appendChildNode(container);
    const auto drawProfiles = [&] {
        chart::LayerNodeContext context{&window, container, price, atlas, true};
        profiles.updateNodes(frame, context);
    };
    drawBoth();
    drawProfiles();
    const auto profileNodes = nodes(container);
    ASSERT_GT(profileNodes.size(), 4u) << "TPO letters, annotations, tags and naked levels";
    for (auto* node : profileNodes) ASSERT_NE(texture(node), nullptr);
    ASSERT_EQ(textures(root.get()).size(), 1u);
    auto p = params();
    p.fontPx = 72;
    QPointer<QSGTexture> old = *textures(root.get()).begin();
    ASSERT_TRUE(atlas.build(p));
    drawBoth();
    drawProfiles(); // unchanged camera/data still needs the new atlas
    EXPECT_TRUE(old.isNull());
    ASSERT_EQ(textures(root.get()).size(), 1u);
    for (auto* node : profileNodes) EXPECT_EQ(texture(node)->textureSize(), atlas.image().size());
    old = *textures(root.get()).begin();
    ASSERT_TRUE(QMetaObject::invokeMethod(&window, "sceneGraphInvalidated", Qt::DirectConnection));
    EXPECT_TRUE(old.isNull());
    drawBoth();
    drawProfiles();
    for (auto* node : profileNodes) ASSERT_NE(texture(node), nullptr);
    EXPECT_EQ(textures(root.get()).size(), 1u);
    old = *textures(root.get()).begin();
    profiles.presentation().enabled = false;
    profiles.sync(frame);
    p.fontPx = 80;
    ASSERT_TRUE(atlas.build(p));
    drawBoth();
    drawProfiles();
    EXPECT_TRUE(old.isNull()) << "hidden TPO nodes must not retain the retired atlas";
    EXPECT_EQ(textures(root.get()).size(), 1u);
    atlas = ChartTextAtlas{};
    drawProfiles(); // hidden sessions still have retained glyphs, but must not draw them
    for (auto* node : profileNodes) {
        EXPECT_EQ(texture(node), nullptr);
        EXPECT_TRUE(node->isSubtreeBlocked());
    }
}
} // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    QQuickWindow::setSceneGraphBackend(QStringLiteral("software"));
    QTemporaryDir cache;
    QString error;
    if (!cache.isValid() || !AgentHostMode::activate(cache.path(), {}, &error)) return 2;
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
