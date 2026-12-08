#include "chart/core/ChartFrame.hpp"
#include "../support/TestPaths.hpp"
#include "render/CandlestickBatched.hpp"
#include "render/ChartTextRenderer.hpp"
#include <QFile>
#include <QGuiApplication>
#include <QSGGeometryNode>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <gtest/gtest.h>
#include <limits>
#include <memory>
#include <new>

namespace {
thread_local bool countAllocations = false;
thread_local size_t allocations = 0;
}
void* operator new(std::size_t size) {
    if (countAllocations) ++allocations;
    if (void* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }

struct RenderPerformanceTestAccess {
    static std::array<double, 2> priceRange(const CandlestickBatched& item) {
        return {item.m_priceMin, item.m_priceMax};
    }
    template<class Renderer>
    static std::array<quint64, 2> stats(const Renderer& renderer) {
        return {renderer.m_geometryRebuilds, renderer.m_geometryAllocations};
    }
};

namespace {
class Candles : public CandlestickBatched {
public:
    QSGNode* paint(QSGNode* node) { return updatePaintNode(node, nullptr); }
};

void seed(Candles& item) {
    item.setSize(QSizeF(128, 240));
    item.addCandle(1, 100, 108, 96, 105, 30);
    item.addCandle(2, 106, 110, 98, 101, 20);
    item.addCandle(3, 102, 107, 99, 102, 10);
    item.setSecSignalOverrides({QVariantMap{{"index", 1}, {"signalType", 2}}});
}

void expectGeometry(const std::string& name, QSGNode* root) {
    // Raw little-endian vertex/index bytes captured from main 33081c31.
    // These fixtures are independent of the renderer's allocation and caching.
    QFile file(testpaths::qsource("tests/render/fixtures/render_geometry_33081c31.txt"));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto lines = file.readAll().split('\n');
    int i = 0;
    for (auto* child = root->firstChild(); child; child = child->nextSibling(), ++i) {
        auto* g = static_cast<QSGGeometryNode*>(child)->geometry();
        const QByteArray vertices(static_cast<const char*>(g->vertexData()), g->vertexCount() * g->sizeOfVertex());
        const QByteArray indices(static_cast<const char*>(g->indexData()), g->indexCount() * g->sizeOfIndex());
        const auto key = QByteArray::fromStdString(name) + "/" + QByteArray::number(i);
        const auto found = std::find_if(lines.begin(), lines.end(), [&](const auto& line) {
            return line.startsWith(key + " ");
        });
        ASSERT_NE(found, lines.end()) << key.constData();
        const auto fields = found->split(' ');
        ASSERT_EQ(fields.size(), 3);
        EXPECT_EQ(vertices, QByteArray::fromHex(fields[1])) << key.constData();
        EXPECT_EQ(indices, QByteArray::fromHex(fields[2])) << key.constData();
        EXPECT_EQ(g->drawingMode(), QSGGeometry::DrawTriangles);
    }
    EXPECT_EQ(i, 3);
}

TEST(RenderPerformance, CandlePriceRangesSkipNonFiniteCandles) {
    for (double invalid : {std::numeric_limits<double>::quiet_NaN(),
                           std::numeric_limits<double>::infinity()}) {
        for (bool invalidFirst : {true, false}) {
            Candles item;
            item.setSize(QSizeF(128, 240));
            const auto addInvalid = [&] { item.addCandle(1, invalid, 1000, -1000, 100, 10); };
            if (invalidFirst) addInvalid();
            item.addCandle(2, 100, 108, 96, 105, 30);
            item.addCandle(3, 106, 110, 98, 101, 20);
            if (!invalidFirst) addInvalid();
            EXPECT_DOUBLE_EQ(item.visiblePriceMin(), 95.3);
            EXPECT_DOUBLE_EQ(item.visiblePriceMax(), 110.7);
            const auto range = RenderPerformanceTestAccess::priceRange(item);
            EXPECT_DOUBLE_EQ(range[0], 95.3);
            EXPECT_DOUBLE_EQ(range[1], 110.7);
        }
    }
}

TEST(RenderPerformance, AllInvalidCandlesUseEmptyPriceRange) {
    Candles item;
    item.setSize(QSizeF(128, 240));
    item.addCandle(1, 100, std::numeric_limits<double>::quiet_NaN(), 90, 100, 10);
    EXPECT_DOUBLE_EQ(item.visiblePriceMin(), 0);
    EXPECT_DOUBLE_EQ(item.visiblePriceMax(), 1);
    EXPECT_EQ(RenderPerformanceTestAccess::priceRange(item), (std::array<double, 2>{0, 1}));
}

TEST(RenderPerformance, CandleVertexBytesMatchBase) {
    Candles item;
    seed(item);
    std::unique_ptr<QSGNode> root;
    for (int style : {0, 1, 2}) {
        item.setCandleStyle(style);
        root.reset(item.paint(root.release()));
        expectGeometry("candles" + std::to_string(style), root.get());
    }
    item.setViewOffset(-8.25f);
    item.setZoomScale(1.3f);
    item.setHeight(281);
    root.reset(item.paint(root.release()));
    expectGeometry("candlesMapped", root.get());
}

TEST(RenderPerformance, TranslucentCandleColoursArePremultiplied) {
    // QSGVertexColorMaterial blends One, OneMinusSrcAlpha: a translucent vertex must
    // carry round(rgb * alpha / 255), or its full RGB adds to what is underneath.
    Candles item;
    seed(item);
    EXPECT_EQ(item.volumeBarAlpha(), 255);
    item.setVolumeBarAlpha(85);
    std::unique_ptr<QSGNode> root(item.paint(nullptr));
    const auto first = [&](int child) {
        auto* node = root->firstChild();
        for (int i = 0; i < child; ++i) node = node->nextSibling();
        return static_cast<QSGGeometryNode*>(node)->geometry()->vertexDataAsColoredPoint2D()[0];
    };
    const auto rgba = [](const QSGGeometry::ColoredPoint2D& v) {
        return std::array<int, 4>{v.r, v.g, v.b, v.a};
    };
    // Candle 0 is bullish: (47, 221, 122) volume at 85, body at 220; wick (255, 255, 255, 200).
    EXPECT_EQ(rgba(first(0)), (std::array<int, 4>{16, 74, 41, 85}));
    EXPECT_EQ(rgba(first(1)), (std::array<int, 4>{200, 200, 200, 200}));
    EXPECT_EQ(rgba(first(2)), (std::array<int, 4>{41, 191, 105, 220}));
}

TEST(RenderPerformance, CandlesUnchangedFramesDoNotAllocateOrRebuild) {
    Candles item;
    seed(item);
    std::unique_ptr<QSGNode> root(item.paint(nullptr));
    const auto initial = RenderPerformanceTestAccess::stats(item);
    const auto* vol = static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexData();
    allocations = 0;
    countAllocations = true;
    for (int i = 0; i < 100; ++i) item.paint(root.get());
    countAllocations = false;
    EXPECT_EQ(allocations, 0u);
    EXPECT_EQ(RenderPerformanceTestAccess::stats(item), initial);

    const auto change = [&](auto edit) {
        const auto before = RenderPerformanceTestAccess::stats(item);
        edit();
        allocations = 0;
        countAllocations = true;
        item.paint(root.get());
        item.paint(root.get());
        countAllocations = false;
        EXPECT_EQ(allocations, 0u);
        EXPECT_EQ(RenderPerformanceTestAccess::stats(item)[0], before[0] + 1);
        EXPECT_EQ(RenderPerformanceTestAccess::stats(item)[1], before[1]);
    };
    change([&] { item.setViewOffset(-9); });
    change([&] { item.setZoomScale(1.2f); });
    change([&] { item.setHeight(300); });
    change([&] { item.setWidth(140); });
    change([&] { item.setBullishColor(Qt::blue); });
    change([&] { item.setVolumeBarAlpha(91); });
    change([&] { item.clearCandles(); });
    change([&] { seed(item); });
    EXPECT_EQ(static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexData(), vol);

    const auto before = RenderPerformanceTestAccess::stats(item);
    item.setCandleStyle(1); // Grow the body buffer for hollow candles only.
    item.paint(root.get());
    EXPECT_EQ(RenderPerformanceTestAccess::stats(item)[0], before[0] + 1);
    EXPECT_EQ(RenderPerformanceTestAccess::stats(item)[1], before[1] + 1);
    change([&] { item.setCandleStyle(2); });
    change([&] { item.setCandleStyle(0); });
    change([&] { item.setCandleStyle(1); });
}

TEST(RenderPerformance, CandlesKeepSignalOrderAndRebuildAfterRootLoss) {
    Candles item;
    seed(item);
    std::string signalOrder;
    QObject::connect(&item, &CandlestickBatched::visibleRangeChanged, [&] { signalOrder += 'v'; });
    QObject::connect(&item, &CandlestickBatched::viewOffsetChanged, [&] { signalOrder += 'o'; });
    QObject::connect(&item, &CandlestickBatched::renderTimeChanged, [&] { signalOrder += 'r'; });
    std::unique_ptr<QSGNode> root(item.paint(nullptr));
    item.paint(root.get());
    item.setViewOffset(-4);
    item.paint(root.get());
    EXPECT_EQ(signalOrder, "rrvor");
    root.reset();
    const auto before = RenderPerformanceTestAccess::stats(item);
    root.reset(item.paint(nullptr));
    EXPECT_EQ(RenderPerformanceTestAccess::stats(item)[0], before[0] + 1);
    EXPECT_EQ(root->childCount(), 3);
}

void expectFiniteVertices(QSGNode* root) {
    for (auto* child = root->firstChild(); child; child = child->nextSibling()) {
        auto* geometry = static_cast<QSGGeometryNode*>(child)->geometry();
        const auto* vertices = geometry->vertexDataAsColoredPoint2D();
        for (int i = 0; i < geometry->vertexCount(); ++i) {
            EXPECT_TRUE(std::isfinite(vertices[i].x));
            EXPECT_TRUE(std::isfinite(vertices[i].y));
        }
    }
}

TEST(RenderPerformance, InvalidRecordsNeverReachVertexBuffers) {
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    const auto inf = std::numeric_limits<double>::infinity();
    Candles item;
    seed(item);
    item.addCandle(4, nan, 110, 90, 100, 10);
    item.addCandle(5, 100, 110, 90, 101, inf);
    std::unique_ptr<QSGNode> candles(item.paint(nullptr));
    expectFiniteVertices(candles.get());
    for (int style : {1, 2}) {
        item.setCandleStyle(style);
        item.paint(candles.get());
        expectFiniteVertices(candles.get());
    }

}

} // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
