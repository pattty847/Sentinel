// Slice S7b: liquidity label layout on the GPU chart (HeatmapLabelLayout) and the
// label text format. Pure CPU (the MSDF atlas is built from the bundled font);
// plan section 6 item 5: no capacity growth over 120 frames, no glyph outside
// drawRect, device-pixel snapping at 1x/1.5x/2x, the label gate and the budget.
// W-0001: the chart text rule (all or none per frame, compact before hide, hysteresis,
// baseline with the cell) and one number format across chart layers.
// W-0176: the MSDF atlas layout keeps existing glyph texels when glyphs are appended,
// and the chart text charset carries the chart symbols.
#include "render/ChartTextAtlas.hpp"
#include "render/ChartTextNode.hpp"
#include "render/ChartTextRenderer.hpp"
#include "render/heatmap/HeatmapLabelLayout.hpp"
#include "chart/core/FlowFooter.hpp"
#include "chart/core/FootprintLod.hpp"
#include "chart/layers/CvdLayerLayout.hpp"
#include "chart/layers/LadderBadges.hpp"
#include "chart/layers/ChartLayers.hpp"
#include "render/MsdfAtlas.hpp"
#include "config/AgentHostMode.hpp"
#include "marketdata/model/TradeData.h"
#include "HeatmapNodeFixtures.hpp"
#include "../servermodel/FakeChunkTransport.hpp"
#include "chart/core/ChartFrame.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <tuple>

namespace {
using namespace heatmap;
using namespace heatmap::gpu;
constexpr int64_t minute = 60'000;

const ChartTextAtlas &atlas() {
    static ChartTextAtlas a = [] {
        ChartTextAtlas out;
        ChartTextAtlas::BuildParams p; // as UnifiedGridRenderer::buildMsdfAtlas
        p.fontFamily = "Roboto Mono";
        p.fontPx = 64;
        p.pxRange = 4.0f;
        p.charset = QStringLiteral(" 0123456789.+-,:/$%kMBABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz");
        p.resourceFont = QStringLiteral(":/fonts/RobotoMono/RobotoMono-Regular.ttf");
        out.build(p);
        return out;
    }();
    return a;
}

class AtlasCacheTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(home.isValid());
        oldHome = qgetenv("HOME");
        oldCfHome = qgetenv("CFFIXED_USER_HOME");
        oldTestMode = QStandardPaths::isTestModeEnabled();
        qputenv("HOME", home.path().toUtf8());
        // macOS standard directories come from CoreFoundation, independently of HOME.
        qputenv("CFFIXED_USER_HOME", home.path().toUtf8());
        QStandardPaths::setTestModeEnabled(true);
        AgentHostMode::resetForTests();
        standardData = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        // Refuse to run the write checks if Qt did not honor the temporary home.
        ASSERT_TRUE(standardData.startsWith(home.path() + '/')) << qPrintable(standardData);
        ASSERT_TRUE(filesUnder(standardData).isEmpty());
    }

    void TearDown() override {
        AgentHostMode::resetForTests();
        QStandardPaths::setTestModeEnabled(oldTestMode);
        qputenv("HOME", oldHome);
        if (oldCfHome.isNull()) qunsetenv("CFFIXED_USER_HOME");
        else qputenv("CFFIXED_USER_HOME", oldCfHome);
    }

    static QStringList filesUnder(const QString& dir) {
        QStringList files;
        QDirIterator it(dir, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) files << it.next();
        files.sort();
        return files;
    }

    void checkColdCache(bool hosted) {
        const QString session = home.path() + "/session";
        QString error;
        if (hosted) ASSERT_TRUE(AgentHostMode::activate(session, {}, &error)) << qPrintable(error);
        const QString data = hosted ? AgentHostMode::dataDir() : standardData;
        ASSERT_TRUE(filesUnder(data).isEmpty());

        ChartTextAtlas::BuildParams params;
        params.fontFamily = "Roboto Mono";
        params.fontPath = home.path() + "/missing.ttf";
        params.resourceFont = ":/fonts/RobotoMono/RobotoMono-Regular.ttf";
        params.charset = "0123";
        params.fontPx = 32;
        ASSERT_TRUE(QFile::exists(params.resourceFont));
        const QString realFont = home.path() + "/real.ttf";
        ASSERT_TRUE(QFile::copy(params.resourceFont, realFont));

        QStringList messages;
        capturedMessages = &messages;
        const auto previous = qInstallMessageHandler(captureMessage);
        const auto restoreHandler = qScopeGuard([&] {
            qInstallMessageHandler(previous);
            capturedMessages = nullptr;
        });
        ChartTextAtlas embedded;
        ASSERT_TRUE(embedded.build(params));
        const auto fonts = filesUnder(data + "/fonts/msdf");
        ASSERT_EQ(fonts.size(), 1);
        EXPECT_TRUE(fonts.front().endsWith("_RobotoMono-Regular.ttf"));
        QFile extracted(fonts.front());
        QFile resource(params.resourceFont);
        ASSERT_TRUE(extracted.open(QIODevice::ReadOnly));
        ASSERT_TRUE(resource.open(QIODevice::ReadOnly));
        EXPECT_EQ(extracted.readAll(), resource.readAll());

        ChartTextAtlas direct;
        params.fontPath = realFont;
        ASSERT_TRUE(direct.build(params));
        const QString cache = data + "/glyph-cache/msdf";
        const auto cacheFiles = filesUnder(cache);
        ASSERT_EQ(cacheFiles.size(), 4);
        EXPECT_EQ(QDir(cache).entryList({"*.json"}, QDir::Files).size(), 2);
        EXPECT_EQ(QDir(cache).entryList({"*.png"}, QDir::Files).size(), 2);
        for (const auto& path : cacheFiles) EXPECT_GT(QFileInfo(path).size(), 0) << qPrintable(path);
        EXPECT_EQ(messages.filter("MSDF atlas built:").size(), 2);
        EXPECT_TRUE(messages.filter("MSDF atlas loaded from cache:").isEmpty());

        messages.clear();
        ChartTextAtlas directCached;
        ASSERT_TRUE(directCached.build(params));
        params.fontPath = home.path() + "/missing.ttf";
        ChartTextAtlas embeddedCached;
        ASSERT_TRUE(embeddedCached.build(params));
        EXPECT_EQ(messages.filter("MSDF atlas loaded from cache:").size(), 2);
        EXPECT_TRUE(messages.filter("MSDF atlas built:").isEmpty());
        EXPECT_EQ(filesUnder(cache), cacheFiles);
        if (hosted) {
            EXPECT_EQ(data, QFileInfo(session).canonicalFilePath() + "/data");
            EXPECT_TRUE(filesUnder(standardData).isEmpty()) << qPrintable(filesUnder(standardData).join('\n'));
        } else {
            EXPECT_EQ(filesUnder(standardData).size(), 5);
            EXPECT_FALSE(QFileInfo::exists(session));
        }
    }

private:
    static void captureMessage(QtMsgType, const QMessageLogContext&, const QString& message) {
        capturedMessages->append(message);
    }
    inline static QStringList* capturedMessages = nullptr;
    QTemporaryDir home;
    QByteArray oldHome;
    QByteArray oldCfHome;
    bool oldTestMode = false;
    QString standardData;
};

TEST_F(AtlasCacheTest, HostedColdCacheAndEmbeddedFontStayInTheSession) {
    checkColdCache(true);
}

TEST_F(AtlasCacheTest, InactiveColdCacheAndEmbeddedFontUseAppLocalData) {
    checkColdCache(false);
}

std::string text(double value, bool usd, int form = 0) {
    LabelCell cell;
    cell.value = value;
    formatLabelCell(cell, 1.0);
    return usd ? cell.usd[form] : cell.asset[form];
}

// A window of `columns` x `rows` cells at tf 1m / tick $1 starting at bucket 1000,
// bin 100000 (bottom); every cell valid with code `code` unless `word` overrides.
std::shared_ptr<LabelCells> window(uint32_t columns, uint32_t rows, uint16_t code = 20000,
                                   std::function<uint32_t(uint32_t x, uint32_t y)> word = {}) {
    auto out = std::make_shared<LabelCells>();
    out->key.serial = 1;
    out->key.tfMs = minute;
    out->key.tickUnits = 100;
    out->key.firstBucket = 1000;
    out->key.firstBin = 100'000;
    out->key.columns = columns;
    out->key.rows = rows;
    out->grid = {minute, 0, 1000, columns, 100, 1.0, 100, 100'000, rows};
    out->cells.resize(size_t(columns) * rows);
    for (uint32_t y = 0; y < rows; ++y)
        for (uint32_t x = 0; x < columns; ++x) {
            auto &cell = out->cells[size_t(y) * columns + x];
            cell.word = word ? word(x, y) : tiles::cellWord(tiles::kCellValid, code);
            cell.value = 0.5 + 0.37 * double(x + 3 * y);
            formatLabelCell(cell, 100'000);
        }
    return out;
}

// The viewport-only mapping of the gpu chart (UnifiedGridRenderer::computeGpuFrameMapping).
TimeAxisMapping mapping(QRectF rect, double t0, double t1, double p0, double p1, double tf = minute, double tick = 1) {
    TimeAxisMapping m;
    m.viewStartMs = t0;
    m.viewEndMs = t1;
    m.viewMinPrice = p0;
    m.viewMaxPrice = p1;
    m.dataStartMs = std::floor(t0 / tf) * tf;
    m.dataEndMs = std::ceil(t1 / tf) * tf;
    m.dataMinPrice = p0;
    m.dataMaxPrice = p1;
    m.appendMs = tf;
    m.tickSize = tick;
    m.drawRect = rect;
    m.srcRect = QRectF((t0 - m.dataStartMs) / tf, 0.0, (t1 - t0) / tf, (p1 - p0) / tick);
    m.valid = true;
    return m;
}

// Cells (1000..1000+cols) x (100000..100000+rows) exactly filling rect.
TimeAxisMapping fit(QRectF rect, uint32_t cols, uint32_t rows) {
    return mapping(rect, 1000.0 * minute, (1000.0 + cols) * minute, 100'000, 100'000.0 + rows);
}

LabelStyle style(float floor = 6000) {
    LabelStyle s;
    s.window = {floor, 24000};
    return s;
}

// Label boxes (debugAnchor) of a frame: anchor -> glyph count.
std::map<std::pair<double, double>, int> labels(const std::vector<ChartGlyphInstance> &glyphs) {
    std::map<std::pair<double, double>, int> out;
    for (const auto &g : glyphs) ++out[{g.debugAnchor.x(), g.debugAnchor.y()}];
    return out;
}

TEST(HeatmapLabelFormat, AtMostThreeSignificantDigitsTrailingZerosDropped) {
    // Owner 2026-10-02: $11k not $11.0k, $1.2M not $1.20M; asset text is the number only.
    // The chart number format (formatChartNumber): at most three decimals, never zero.
    EXPECT_EQ(text(1'240'000, true), "$1.24M");
    EXPECT_EQ(text(1'200'000, true), "$1.2M");
    EXPECT_EQ(text(847'000, true), "$847k");
    EXPECT_EQ(text(11'000, true), "$11k");
    EXPECT_EQ(text(1'000'000, true), "$1M");
    EXPECT_EQ(text(999.6, true), "$1k");
    EXPECT_EQ(text(9.996, true), "$10");
    EXPECT_EQ(text(99.96, true), "$100");
    EXPECT_EQ(text(1'236, true), "$1.24k");
    EXPECT_EQ(text(12.5, false), "12.5");
    EXPECT_EQ(text(0.358, false), "0.358");
    EXPECT_EQ(text(0.000123, false), "<0.001");
    EXPECT_EQ(text(0.0642, false), "0.064");
    EXPECT_EQ(text(1'240'000, true, 1), "$1.2M") << "the compact form";
    EXPECT_EQ(text(12.5, false, 1), "13");
    EXPECT_EQ(text(2.5e12, true), "$2.5T");
    EXPECT_EQ(text(0, true), "");
    EXPECT_EQ(text(std::nan(""), true), "");
}

class LabelLayout : public testing::Test {
protected:
    void SetUp() override {
        if (!atlas().isBuilt()) GTEST_SKIP() << "MSDF atlas unavailable";
        glyphs.reserve(HeatmapLabelLayout::kMaxGlyphs);
    }
    HeatmapLabelLayout layout;
    std::vector<ChartGlyphInstance> glyphs;
};

std::atomic<unsigned> labelLayoutCalls{0};
void countLabelLayout(QtMsgType, const QMessageLogContext &, const QString &message) {
    if (message.startsWith(QLatin1String("[heatmap.labels.layout]"))) ++labelLayoutCalls;
}

TEST(HeatmapLayer, VisibleCellGateSkipsLayoutAndRestoresLabels) {
    // Probe filters and call sites cache their first decision. Isolate this test
    // so another test's first probe cannot defeat its scoped environment setting.
    if (!QCoreApplication::arguments().contains("--label-gate-child")) {
        QProcess child;
        auto childEnvironment = QProcessEnvironment::systemEnvironment();
        childEnvironment.remove("GTEST_TOTAL_SHARDS");
        childEnvironment.remove("GTEST_SHARD_INDEX");
        childEnvironment.remove("GTEST_SHARD_STATUS_FILE");
        child.setProcessEnvironment(childEnvironment);
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.start(QCoreApplication::applicationFilePath(),
                    {"--gtest_filter=HeatmapLayer.VisibleCellGateSkipsLayoutAndRestoresLabels",
                     "--gtest_color=no", "--label-gate-child"});
        ASSERT_TRUE(child.waitForStarted(10'000)) << qPrintable(child.errorString());
        ASSERT_TRUE(child.waitForFinished(180'000)) << qPrintable(child.errorString());
        const auto output = child.readAllStandardOutput();
        ASSERT_EQ(child.exitStatus(), QProcess::NormalExit) << output.constData();
        EXPECT_EQ(child.exitCode(), 0) << output.constData();
        EXPECT_EQ(output.count("[==========] 1 test from 1 test suite ran."), 1) << output.constData();
        EXPECT_EQ(output.count("[  PASSED  ] 1 test."), 1) << output.constData();
        return;
    }
    const auto previousProbes = qgetenv("SENTINEL_PROBES");
    const auto restoreProbes = qScopeGuard([&] {
        if (previousProbes.isNull()) qunsetenv("SENTINEL_PROBES");
        else qputenv("SENTINEL_PROBES", previousProbes);
    });
    qputenv("SENTINEL_PROBES", "heatmap.labels.layout");
    ASSERT_TRUE(atlas().isBuilt());
    const auto previousHandler = qInstallMessageHandler(countLabelLayout);
    const auto restoreHandler = qScopeGuard([&] { qInstallMessageHandler(previousHandler); });
    labelLayoutCalls = 0;
    FakeChunkTransport *transport = nullptr;
    HeatmapDataService service([&](QObject *) { return transport = new FakeChunkTransport; });
    chart::HeatmapLayer layer;
    layer.initialize();
    auto &gpu = *layer.gpu;
    gpu.setService(&service);
    gpu.setActive(true);
    gpu.setSymbol("BTC-USD");
    gpu.setSurface(2560, 320, 1); // density admits 1000 intervals; isolate the cell gate
    HeatmapChartSettings settings;
    settings.manualTick = 100;
    settings.sensitivityMin = 0.001;
    settings.sensitivityMax = 1;
    gpu.setSettings(settings, true);
    const int64_t start = (nodefx::kEpoch / kHourMs) * kHourMs, end = start + kHourMs;
    const ViewWindow narrow{double(start + 10 * minute), double(start + 20 * minute), 100'000, 100'016};
    gpu.setView(narrow, true);
    service.onData([&] {
        const nodefx::Shape shape{99'980, 100'040, 99'980, 100'040, 100'000, false};
        for (const auto &source : {nodefx::kCoarse, nodefx::kFine}) {
            auto columns = std::make_shared<const SparseColumns>(nodefx::minuteColumns(source, start, end, 1, shape));
            service.store().put({"BTC-USD", source, minute, start}, columns, {true, end, 1}, 1);
        }
        transport->goOnline();
        transport->push(nodefx::availability(start, end));
    });
    QQuickWindow window; // CPU scene-graph inputs only: never shown or rendered by QRhi.
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text;
    chart::LayerNodeContext context{&window, root.get(), text, atlas(), true};
    chart::ChartFrame frame;
    frame.drawHeatmap = true;
    frame.context.surfaceBounds = {0, 0, 2560, 320};
    frame.context.surfaceDpr = 1;
    auto draw = [&](const ViewWindow &view) {
        auto &cam = frame.context.raster;
        cam.valid = true;
        cam.drawnStartMs = view.timeLoMs; cam.drawnEndMs = view.timeHiMs;
        cam.drawnMinPrice = view.priceLo; cam.drawnMaxPrice = view.priceHi;
        frame.context.mapping = mapping(frame.context.surfaceBounds, view.timeLoMs, view.timeHiMs,
                                        view.priceLo, view.priceHi);
        layer.updateNodes(frame, context);
        layer.submitLabels(frame, context);
    };
    auto waitForLabels = [&] {
        QElapsedTimer timeout;
        timeout.start();
        while (timeout.elapsed() < 10'000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            gpu.chooseTickForView(narrow);
            const auto snapshot = gpu.snapshot();
            if (!snapshot) continue;
            // Supply the node's drawn-picture identity without a GPU backend.
            auto stats = gpu.tileStatsPtr();
            stats->drawnTfMs = minute;
            stats->drawnTickUnits = gpu.tickUnits();
            {
                std::scoped_lock lock(stats->mutex);
                stats->drawnSegments.clear();
                for (const auto &span : snapshot->spans)
                    stats->drawnSegments.push_back({span.id.startMs(), span.id.endMs(), 1,
                        HeatmapTileStats::Segment::Span, 0, 1, 0, spanContentId(span)});
            }
            draw(narrow);
            // A valid older result may be drawn while a newer span snapshot
            // is in flight. Start the cache identity check only once the
            // *current* request supplied the glyphs we just submitted.
            if (gpu.tickUnits() == 100 && !layer.labelGlyphs().empty() &&
                layer.labelSerial() == gpu.postedLabelRequest().serial) return true;
        }
        return false;
    };
    ASSERT_TRUE(waitForLabels());
    ASSERT_EQ(gpu.tickUnits(), 100);
    ASSERT_GT(layer.labelLayout().stats().labels, 0u);
    ASSERT_GT(labelLayoutCalls.load(), 0u) << "the existing layout probe must observe fit work";
    ASSERT_TRUE(gpu.state()["labels"].toObject()["drawing"].toBool());
    const auto cached = gpu.labelsForFrame();
    ASSERT_TRUE(cached);

    // Confirm the rightmost minute over populated history. A pull while text
    // is disabled must be reflected on the very first frame back.
    const int64_t liveEnd = start + 20 * minute;
    gpu.setMarketClockForTest([=] { return liveEnd - 1; });
    gpu.noteMarketTime(liveEnd - 1);
    gpu.tileStatsPtr()->liveEndMs = liveEnd;
    frame.context.raster.rowPxF = 20;
    frame.context.raster.tick = 1;
    LiveOrderBook book("BTC-USD");
    book.initialize(99'980, 100'040, 1);
    book.applyUpdates(std::vector<BookLevelUpdate>{{true, 100'000, 0.5}, {false, 100'015, 0.25}}, {}, nullptr);
    ASSERT_TRUE(layer.publishBook(book));
    const auto liveLabels = [&] {
        const auto left = frame.context.mapping.timeToScreenX(liveEnd - minute);
        size_t count = 0;
        for (const auto &[anchor, n] : labels(layer.labelGlyphs()))
            if (anchor.first >= left) ++count;
        return count;
    };
    ASSERT_GT(liveLabels(), 2u);
    draw(narrow);
    ASSERT_EQ(liveLabels(), 2u);
    const auto rebuilds = layer.labelLayout().stats().rebuilds;
    ASSERT_EQ(gpu.labelsForFrame(), cached);
    settings.showLabels = false;
    gpu.setSettings(settings);
    book.applyUpdates(std::vector<BookLevelUpdate>{{true, 100'000, 0}}, {}, nullptr);
    ASSERT_TRUE(layer.publishBook(book));
    draw(narrow);
    EXPECT_TRUE(layer.labelGlyphs().empty());
    EXPECT_EQ(layer.labelSerial(), 0u);
    settings.showLabels = true;
    gpu.setSettings(settings);
    draw(narrow);
    ASSERT_EQ(gpu.labelsForFrame(), cached);
    EXPECT_EQ(liveLabels(), 1u);
    EXPECT_EQ(layer.labelSerial(), cached->key.serial);
    EXPECT_EQ(layer.labelLayout().stats().rebuilds, rebuilds);
    gpu.tileStatsPtr()->liveEndMs = 0;
    draw(narrow);
    EXPECT_GT(liveLabels(), 2u) << "the recorded column returns when the book gate closes";

    const auto posted = gpu.labelCounters().posted;
    const auto calls = labelLayoutCalls.load();
    // The committed view stays narrow, as during a glide. The drawn view overlaps
    // 1001 columns x 16 rows, although its unrounded area is exactly 16000 cells.
    const ViewWindow wide{narrow.timeLoMs + 0.25 * minute, narrow.timeLoMs + 1000.25 * minute,
                          narrow.priceLo, narrow.priceHi};
    unsigned labelChecks = 0;
    layer.queueLabelCheck = [&] { ++labelChecks; };
    for (int i = 0; i < 3; ++i) {
        draw(wide);
        EXPECT_FALSE(gpu.labelsForFrame());
        EXPECT_FALSE(gpu.state()["labels"].toObject()["drawing"].toBool());
        EXPECT_EQ(gpu.labelSignature(), 0u);
        EXPECT_TRUE(layer.labelGlyphs().empty());
        EXPECT_EQ(labelLayoutCalls.load(), calls) << "no column matching or fit pass above the gate";
        layer.afterRendering();
    }
    EXPECT_EQ(labelChecks, 0u) << "a closed cell gate is not a pending transition";
    EXPECT_EQ(gpu.labelCounters().posted, posted);
    draw(narrow);
    EXPECT_EQ(gpu.labelsForFrame(), cached);
    EXPECT_FALSE(layer.labelGlyphs().empty()) << "cached labels return on the first narrow frame";
    EXPECT_TRUE(gpu.state()["labels"].toObject()["drawing"].toBool());
    EXPECT_EQ(labelLayoutCalls.load(), calls + 1);
    // The boundary itself is still admitted; only strictly greater counts close it.
    draw({narrow.timeLoMs, narrow.timeLoMs + 1000 * minute, narrow.priceLo, narrow.priceHi});
    const auto request = gpu.postedLabelRequest();
    EXPECT_EQ(uint64_t(request.columns) * request.rows, HeatmapGpuLayer::kMaxLabelCells);
    EXPECT_TRUE(gpu.labelsForFrame());
    // A shed result while wide still recovers via the existing request/retry path.
    draw(wide);
    service.onData([&] { gpu.controller()->cellQuery()->cancel(); });
    ASSERT_TRUE(waitForLabels());
    EXPECT_GT(gpu.postedLabelRequest().serial, request.serial);
    EXPECT_TRUE(gpu.state()["labels"].toObject()["drawing"].toBool());

    // At fixed zoom, fractional time/price pans alternate between 15996 cells
    // and an oversized window. Once closed, even the aligned steps stay closed.
    for (const auto [panTime, panPrice] : {std::pair{true, false}, {false, true}, {true, true}}) {
        SCOPED_TRACE(::testing::Message() << "panTime=" << panTime << " panPrice=" << panPrice);
        draw(narrow);
        ASSERT_TRUE(gpu.labelsForFrame());
        ASSERT_FALSE(layer.labelGlyphs().empty());
        const ViewWindow edge{narrow.timeLoMs, narrow.timeLoMs + 124 * minute, narrow.priceLo, narrow.priceLo + 129};
        draw(edge); // 124 x 129 = 15996: admitted while already open
        ASSERT_TRUE(gpu.labelsForFrame());
        const auto edgePosted = gpu.labelCounters().posted;
        const auto edgeCalls = labelLayoutCalls.load();
        for (int step = 1; step <= 12; ++step) {
            const double dx = panTime ? step * 0.25 * minute : 0;
            const double dy = panPrice ? step * 0.25 : 0;
            draw({edge.timeLoMs + dx, edge.timeHiMs + dx, edge.priceLo + dy, edge.priceHi + dy});
            EXPECT_FALSE(gpu.labelsForFrame()) << "sub-cell step " << step;
            EXPECT_FALSE(gpu.state()["labels"].toObject()["drawing"].toBool());
            EXPECT_TRUE(layer.labelGlyphs().empty());
            EXPECT_EQ(gpu.labelCounters().posted, edgePosted) << "no request while held closed below 16000";
            EXPECT_EQ(labelLayoutCalls.load(), edgeCalls);
        }
        // One fewer row is still too close: 124 x 128 plus its pan margin > 16000.
        draw({edge.timeLoMs, edge.timeHiMs, edge.priceLo, edge.priceLo + 128});
        EXPECT_FALSE(gpu.labelsForFrame());
        EXPECT_EQ(gpu.labelCounters().posted, edgePosted);
        EXPECT_EQ(labelLayoutCalls.load(), edgeCalls);
        // Two fewer rows reopen at the inclusive boundary: (124+1)*(127+1)=16000.
        const ViewWindow reopened{edge.timeLoMs, edge.timeHiMs, edge.priceLo, edge.priceLo + 127};
        draw(reopened);
        EXPECT_TRUE(gpu.labelsForFrame()) << "reopens on the first safe frame";
        EXPECT_EQ(gpu.labelCounters().posted, edgePosted) << "the existing request still covers the narrower view";
        EXPECT_EQ(labelLayoutCalls.load(), edgeCalls + 1);
        for (int step = 1; step <= 8; ++step) {
            const double dx = step * 0.25 * minute, dy = step * 0.25;
            draw({reopened.timeLoMs + dx, reopened.timeHiMs + dx, reopened.priceLo + dy, reopened.priceHi + dy});
            EXPECT_TRUE(gpu.labelsForFrame()) << "safe zoom stays open at every pan phase";
        }
        draw(narrow);
        EXPECT_TRUE(gpu.labelsForFrame());
        EXPECT_FALSE(layer.labelGlyphs().empty()) << "glyphs return on the first narrow frame";
    }
}

class LiveColumnLayout : public LabelLayout {
protected:
    std::shared_ptr<const LabelCells> history = window(4, 3);
    LabelStyle appearance = style();

    std::shared_ptr<const LabelCells> bookAt(int x, uint16_t code) const {
        auto book = window(1, history->grid.rows, code);
        book->grid.firstBucket = book->key.firstBucket = history->grid.firstBucket + x;
        for (size_t row = 0; row < book->cells.size(); ++row) {
            auto &cell = book->cells[row];
            cell.value = (row + 1) * double(code) / 100;
            formatLabelCell(cell, 100'000);
        }
        return book;
    }

    // Compare with a fresh layout of the entire overlaid grid so the reference
    // cannot retain stale history or glyph metrics across publications.
    void compare(const std::shared_ptr<const LabelCells> &book, const ChartTextAtlas &font = atlas()) {
        auto whole = std::make_shared<LabelCells>(*history);
        if (book) {
            const auto x = size_t(book->grid.firstBucket - history->grid.firstBucket);
            for (size_t row = 0; row < book->cells.size(); ++row)
                whole->cells[row * history->grid.columns + x] = book->cells[row];
        }
        const auto camera = fit({0, 0, 480, 90}, 4, 3);
        HeatmapLabelLayout full;
        std::vector<ChartGlyphInstance> expected;
        full.layout(whole, font, camera, 2, appearance, expected);
        auto overlay = appearance;
        overlay.book = book;
        layout.layout(history, font, camera, 2, overlay, glyphs);
        EXPECT_EQ(layout.fit(), full.fit());
        EXPECT_EQ(layout.stats().labels, full.stats().labels);
        ASSERT_EQ(glyphs.size(), expected.size());
        for (size_t i = 0; i < glyphs.size(); ++i) {
            EXPECT_EQ(glyphs[i].rect, expected[i].rect);
            EXPECT_EQ(glyphs[i].uv, expected[i].uv);
            EXPECT_EQ(glyphs[i].color, expected[i].color);
            EXPECT_EQ(glyphs[i].debugAnchor, expected[i].debugAnchor);
        }
    }
};

TEST_F(LiveColumnLayout, ReplacesOnlyItsRunsAndRestoresHistoryOnRollover) {
    appearance.palette = makePalette(legacyDefaultGradients(), {});
    compare(bookAt(1, 18000));
    ASSERT_EQ(layout.stats().labels, 12u);
    const auto capacity = layout.capacityBytes();
    compare(bookAt(1, 0));
    EXPECT_EQ(layout.stats().labels, 9u);
    compare(bookAt(1, 6000)); // populated but at the colour threshold
    EXPECT_EQ(layout.stats().labels, 9u);
    compare(bookAt(1, 29000));
    EXPECT_EQ(layout.stats().rebuilds, 1u);
    compare(bookAt(2, 0));
    EXPECT_EQ(layout.stats().labels, 9u);
    compare(nullptr);
    EXPECT_EQ(layout.stats().labels, 12u);
    EXPECT_EQ(layout.capacityBytes(), capacity);
}

TEST_F(LiveColumnLayout, ReappliesTheSameBookWhenHistoryIsReplaced) {
    const auto book = bookAt(1, 12345);
    compare(book);
    ASSERT_EQ(layout.stats().labels, 12u);
    auto replacement = std::make_shared<LabelCells>(*history);
    ++replacement->key.serial;
    replacement->cells[0] = {}; // one visible withdrawal and one hidden under the book
    replacement->cells[1] = {};
    history = replacement;
    compare(book);
    EXPECT_EQ(layout.stats().labels, 11u);
    EXPECT_EQ(layout.stats().rebuilds, 2u);
    compare(nullptr);
    EXPECT_EQ(layout.stats().labels, 10u);
    compare(book);
    EXPECT_EQ(layout.stats().labels, 11u);
}

TEST_F(LiveColumnLayout, ReloadsGlyphsWhenTheAtlasIsRebuiltInPlace) {
    ChartTextAtlas font = atlas();
    const auto key = font.image().cacheKey();
    const auto book = bookAt(1, 12345);
    compare(book, font);
    ChartTextAtlas::BuildParams params;
    params.fontFamily = "Roboto Mono";
    params.fontPx = 48;
    params.charset = QStringLiteral(" 9876543210.$kMB");
    params.resourceFont = QStringLiteral(":/fonts/RobotoMono/RobotoMono-Regular.ttf");
    ASSERT_TRUE(font.build(params));
    ASSERT_NE(font.image().cacheKey(), key);
    compare(book, font);
    ASSERT_EQ(layout.stats().labels, 12u);
    ASSERT_FALSE(glyphs.empty());
    appearance.maxGlyphs = glyphs.size() - 1;
    compare(bookAt(1, 23456), font);
    EXPECT_EQ(layout.stats().form, int(chart::NumberForm::Compact));
    EXPECT_EQ(layout.stats().labels, 12u);
    EXPECT_EQ(layout.stats().rebuilds, 2u);
}

TEST_F(LabelLayout, CurrencySymbolToggleChangesOnlyUsdCellGlyphs) {
    auto cells = window(1, 1);
    const auto camera = fit({0, 0, 180, 36}, 1, 1);
    auto appearance = style();
    EXPECT_FALSE(appearance.currencySymbol);
    layout.layout(cells, atlas(), camera, 1, appearance, glyphs);
    ASSERT_EQ(layout.stats().labels, 1u);
    const auto plainCount = glyphs.size();
    ASSERT_GT(plainCount, 0u);
    const auto plainFirst = glyphs.front().uv;
    appearance.currencySymbol = true;
    layout.layout(cells, atlas(), camera, 1, appearance, glyphs);
    EXPECT_EQ(glyphs.size(), plainCount + 1);
    EXPECT_NE(glyphs.front().uv, plainFirst);
    appearance.usd = false;
    layout.layout(cells, atlas(), camera, 1, appearance, glyphs);
    const auto assetCount = glyphs.size();
    appearance.currencySymbol = false;
    layout.layout(cells, atlas(), camera, 1, appearance, glyphs);
    EXPECT_EQ(glyphs.size(), assetCount);
}

TEST_F(LabelLayout, CandleClipsCellEvenWhenInkIsClear) {
    auto cells = window(2, 1);
    const auto camera = fit({0, 0, 240, 30}, 2, 1);
    auto appearance = style();
    std::array<QRectF, 1> stroke{{{0, -1, 1, 1}}};
    appearance.candles = stroke;
    for (double dpr : {1., 1.5, 2.}) {
        for (double bottom : {0., 0.1, 0.}) {
            stroke[0].setBottom(bottom);
            layout.layout(cells, atlas(), camera, dpr, appearance, glyphs);
            EXPECT_EQ(layout.stats().labels, bottom > 0 ? 1u : 2u);
            if (bottom > 0)
                for (const auto& glyph : glyphs) EXPECT_GT(glyph.rect.center().x(), 120);
        }
    }
}

// Every cell of a grid against every stroke: strokes that end on, just before and just past
// cell edges, cross several cells or lie outside the pane reject exactly the cells they touch.
TEST_F(LabelLayout, CandleStrokesRejectExactlyTheCellsTheyIntersect) {
    constexpr uint32_t columns = 8, rows = 10;
    constexpr double width = 80, height = 30;
    const auto cells = window(columns, rows);
    const auto camera = fit({0, 0, columns * width, rows * height}, columns, rows);
    std::vector<QRectF> strokes{{-50, -50, 20, 1000}, {700, 0, 5, 300}, {600, 299, 400, 50}};
    const auto capacity = layout.capacityBytes();
    for (double nudge : {0., -1e-9, 1e-9, -0.5, 0.5}) {
        strokes.resize(3);
        strokes.emplace_back(QPointF(80 + nudge, 60 + nudge), QPointF(160 + nudge, 150 + nudge)); // a body
        strokes.emplace_back(QPointF(280, 90 + nudge), QPointF(280.5, 240 + nudge));              // a wick
        strokes.emplace_back(QPointF(400 + nudge, 210 + nudge), QPointF(480 + nudge, 210.5 + nudge)); // a quiet bar
        auto appearance = style();
        appearance.candles = strokes;
        layout.layout(cells, atlas(), camera, 2, appearance, glyphs);
        std::set<std::pair<int, int>> drawn, expected;
        for (const auto &glyph : glyphs)
            drawn.emplace(int(glyph.rect.center().x() / width), int(glyph.rect.center().y() / height));
        for (uint32_t x = 0; x < columns; ++x)
            for (uint32_t y = 0; y < rows; ++y) {
                const QRectF cell(x * width, y * height, width, height);
                if (std::none_of(strokes.begin(), strokes.end(), [&](const QRectF &s) { return s.intersects(cell); }))
                    expected.emplace(int(x), int(y));
            }
        EXPECT_EQ(drawn, expected) << "nudge " << nudge;
        EXPECT_EQ(layout.stats().wanted, expected.size());
        EXPECT_EQ(layout.capacityBytes(), capacity);
    }
}

TEST_F(LabelLayout, FootprintCardsSuppressWholeIntersectingLabelsWithoutCapacityGrowth) {
    auto cells = window(2, 1);
    const auto camera = fit({0, 0, 240, 30}, 2, 1);
    auto appearance = style();
    layout.layout(cells, atlas(), camera, 1, appearance, glyphs);
    ASSERT_EQ(layout.stats().labels, 2u);
    const auto capacity = layout.capacityBytes();
    const auto glyphCapacity = glyphs.capacity();
    // Touch just one glyph edge: the entire first label must disappear.
    const auto edge = glyphs.front().rect;
    std::array<QRectF, 1> cards{{{edge.left(), edge.top(), 1, edge.height()}}};
    appearance.occlusion = cards;
    for (int i = 0; i < 120; ++i) {
        layout.layout(cells, atlas(), camera, 1, appearance, glyphs);
        EXPECT_EQ(layout.stats().labels, 1u);
        for (const auto& glyph : glyphs) EXPECT_GT(glyph.rect.center().x(), 120);
        EXPECT_EQ(layout.capacityBytes(), capacity); EXPECT_EQ(glyphs.capacity(), glyphCapacity);
    }
    const auto rebuilds = layout.stats().rebuilds;
    // Same heatmap snapshot, atlas and mapping; only the footprint occupancy pans.
    cards[0].translate(120, 0);
    layout.layout(cells, atlas(), camera, 1, appearance, glyphs);
    EXPECT_EQ(layout.stats().labels, 1u);
    for (const auto& glyph : glyphs) EXPECT_LT(glyph.rect.center().x(), 120);
    EXPECT_EQ(layout.stats().rebuilds, rebuilds) << "cached heatmap runs still relayout against new cards";
    appearance.occlusion = {};
    layout.layout(cells, atlas(), camera, 1, appearance, glyphs);
    EXPECT_EQ(layout.stats().labels, 2u);
}

// The label gate (owner decision 2): only valid cells the palette colours
// (code - codeFloor > 0, exactly the shader's test) get a label; veil, loading,
// no data and cells at or below the low handle get none.
TEST_F(LabelLayout, OnlyColouredCellsGetLabels) {
    const float floor = 6000;
    auto cells = window(8, 5, 0, [&](uint32_t x, uint32_t y) -> uint32_t {
        switch ((x + y * 8) % 6) {
        case 0: return tiles::cellWord(tiles::kCellValid, 9000);      // coloured
        case 1: return tiles::cellWord(tiles::kCellValid, 6001, true); // coloured (ask), just above
        case 2: return tiles::cellWord(tiles::kCellValid, 6000);      // at the low handle: no colour
        case 3: return tiles::cellWord(tiles::kCellVeil);
        case 4: return tiles::cellWord(tiles::kCellLoading);
        default: return tiles::cellWord(tiles::kCellNoData);
        }
    });
    const QRectF rect(0, 0, 8 * 80, 5 * 40);
    layout.layout(cells, atlas(), fit(rect, 8, 5), 1.0, style(floor), glyphs);
    size_t expected = 0;
    for (uint32_t i = 0; i < 40; ++i) expected += i % 6 < 2;
    EXPECT_EQ(layout.stats().labels, expected);
    EXPECT_EQ(labels(glyphs).size(), expected);
    // Each label sits inside the cell it belongs to.
    for (const auto &[anchor, n] : labels(glyphs)) {
        const int x = int(anchor.first / 80), y = int(anchor.second / 40);
        EXPECT_LT((x + y * 8) % 6, 2) << "label in cell " << x << "," << y;
    }
    // Raising the low handle hides labels with the colour.
    layout.layout(cells, atlas(), fit(rect, 8, 5), 1.0, style(9000), glyphs);
    EXPECT_EQ(layout.stats().labels, 0u);
}

// Tick brightness: a label describes cells of its own tick ($1 here), so the wanted
// test uses that tick's colour window (DrawStyle::windowAt), exactly as the node colours
// those cells; the reference window (style.window) would label cells drawn dark.
TEST_F(LabelLayout, WantedCellsUseTheWindowOfTheLabelsTick) {
    auto cells = window(8, 4, 0, [](uint32_t x, uint32_t) -> uint32_t {
        static constexpr std::array<uint16_t, 4> codes{5800, 6400, 7000, 9000};
        return tiles::cellWord(tiles::kCellValid, codes[x % 4]);
    });
    ASSERT_DOUBLE_EQ(cells->grid.tick, 1.0);
    const QRectF rect(0, 0, 8 * 80, 4 * 40);
    struct Case {
        TickBrightness tick;
        size_t labels;
        const char *what;
    };
    // Floors: 6000 at the reference tick; T = 2 Tref shifts it up 573.3 codes (6573.3),
    // T = Tref / 2 down (5426.7).
    for (const Case c : {Case{{1.0, 0.7, 819}, 24, "T = Tref: 6400, 7000 and 9000"},
                         Case{{0.5, 0.7, 819}, 16, "T = 2 Tref: 6400 is dark at this tick"},
                         Case{{2.0, 0.7, 819}, 32, "T = Tref / 2: 5800 is coloured at this tick"},
                         Case{{0.5, 0.0, 819}, 24, "k = 0: the reference window"},
                         Case{{0.0, 0.7, 819}, 24, "reference tick unknown: the reference window"}}) {
        SCOPED_TRACE(c.what);
        auto s = style(6000);
        s.tick = c.tick;
        HeatmapLabelLayout fresh;
        fresh.layout(cells, atlas(), fit(rect, 8, 4), 1.0, s, glyphs);
        EXPECT_EQ(fresh.stats().wanted, c.labels);
        EXPECT_EQ(fresh.stats().labels, c.labels);
        const float floor = windowAtTick({6000, 24000}, cells->grid.tick, c.tick).floor; // as DrawStyle::windowAt
        for (const auto &[anchor, n] : labels(glyphs)) {
            const auto x = uint32_t(anchor.first / 80);
            EXPECT_GT(float(std::array<uint16_t, 4>{5800, 6400, 7000, 9000}[x % 4]) - floor, 0.0f)
                << "a label only on a cell the node colours, column " << x;
        }
    }
}

// The chart text rule: text grows with the cells from 13 to 18 px in whole logical
// pixels and needs 2 px on each side; never smaller than 13 px.
TEST_F(LabelLayout, SizeGrowsFrom13To18InWholePixels) {
    auto cells = window(6, 4);
    auto symbolStyle = style();
    symbolStyle.currencySymbol = true; // preserve the worst-case width when the optional $ is enabled
    struct Case {
        double cellW, cellH, size;
    };
    for (const Case c : {Case{120, 16, 0},     // shorter than 13 px + 2 x 2 px: none
                         Case{120, 17.5, 0},   // turning text on needs one spare pixel of height
                         Case{120, 18, 13},    // 13 px with its padding and the spare pixel
                         Case{120, 20.5, 15},  // whole pixels: 15.5 rounds down
                         Case{200, 80, 18}}) { // large cells: capped at 18
        SCOPED_TRACE(std::to_string(c.cellW) + "x" + std::to_string(c.cellH));
        HeatmapLabelLayout fresh;
        const QRectF rect(0, 0, 6 * c.cellW, 4 * c.cellH);
        fresh.layout(cells, atlas(), fit(rect, 6, 4), 1.0, symbolStyle, glyphs);
        EXPECT_EQ(fresh.stats().wanted, c.cellH < 17 ? 0u : 24u) << "rows below the hard minimum want no label";
        EXPECT_EQ(fresh.stats().labels, c.size > 0 ? 24u : 0u);
        EXPECT_EQ(fresh.stats().sizePx, c.size);
        // Text height: the glyph quads never exceed the em box plus the atlas padding.
        for (const auto &g : glyphs) EXPECT_LE(g.rect.height(), fresh.stats().sizePx * 1.6);
    }
}

// The width the text rule gives `text` at `px`: monospace, its glyph count times the advance.
double inkWidth(const char *text, double px) {
    return double(std::strlen(text)) * atlas().glyph(QChar('0')).advance * px / atlas().fontPx();
}

// All or none: in a frame where the short labels fit but the widest does not even in
// its compact form, no cell shows text (before W-0001 the cells that fit drew theirs
// and the others waited for room). With room for the widest, every cell shows text.
TEST_F(LabelLayout, AFrameDrawsEveryWantedLabelOrNone) {
    auto cells = window(6, 4); // $50k .. $568k
    auto s = style();
    s.currencySymbol = true;
    const double widest = inkWidth("$568k", 13) + 4, shortest = inkWidth("$50k", 13) + 4;
    ASSERT_LT(shortest + 1, widest - 1);
    for (const double cellW : {shortest + 1, widest - 1}) {
        HeatmapLabelLayout fresh;
        fresh.layout(cells, atlas(), fit(QRectF(0, 0, 6 * cellW, 4 * 40), 6, 4), 1.0, s, glyphs);
        // Edge cells whose label overflows the drawRect even at its smallest are not wanted.
        EXPECT_GT(fresh.stats().wanted, 12u) << cellW;
        EXPECT_EQ(fresh.stats().labels, 0u) << cellW;
        EXPECT_EQ(fresh.stats().hidden, fresh.stats().wanted) << cellW;
        EXPECT_TRUE(glyphs.empty()) << cellW;
    }
    HeatmapLabelLayout fresh;
    const double roomy = widest + chart::ChartTextRule::kHysteresisPx;
    fresh.layout(cells, atlas(), fit(QRectF(0, 0, 6 * roomy, 4 * 40), 6, 4), 1.0, s, glyphs);
    EXPECT_EQ(fresh.stats().labels, 24u);
    EXPECT_EQ(labels(glyphs).size(), 24u);
}

// Before hiding, every label of the frame steps to the compact form at once.
TEST_F(LabelLayout, CompactFormForEveryLabelBeforeHiding) {
    const double values[] = {12.4, 3.33, 0.7, 1.11}; // x $100k: $1.24M $333k $70k $111k
    auto cells = window(4, 1, 20000);
    for (size_t i = 0; i < 4; ++i) {
        cells->cells[i].value = values[i];
        formatLabelCell(cells->cells[i], 100'000);
    }
    const double full = inkWidth("1.24M", 13) + 4;
    double compact = 0;
    for (const char *t : {"1.2M", "333k", "70k", "111k"}) compact = std::max(compact, inkWidth(t, 13) + 4);
    ASSERT_LT(compact + chart::ChartTextRule::kHysteresisPx, full);
    const double cellW = compact + chart::ChartTextRule::kHysteresisPx;
    layout.layout(cells, atlas(), fit(QRectF(0, 0, 4 * cellW, 40), 4, 1), 1.0, style(), glyphs);
    EXPECT_EQ(layout.stats().labels, 4u) << "every label, not only those whose full form fits";
    EXPECT_EQ(layout.stats().form, 1);
    std::map<double, int> perCell;
    for (const auto &g : glyphs) ++perCell[std::floor(g.debugAnchor.x() / cellW)];
    EXPECT_EQ(perCell[0], 4) << "1.2M";
    EXPECT_EQ(perCell[1], 4) << "333k: integer digits stay";
    EXPECT_EQ(perCell[2], 3) << "70k";
    // Room for the full form (with the hysteresis margin): back to it.
    const double roomy = full + chart::ChartTextRule::kHysteresisPx;
    layout.layout(cells, atlas(), fit(QRectF(0, 0, 4 * roomy, 40), 4, 1), 1.0, style(), glyphs);
    EXPECT_EQ(layout.stats().form, 0);
    EXPECT_EQ(layout.stats().labels, 4u);
}

// One wheel notch crossed the fit threshold. Returning to exactly the same 36 or
// 44 px column used to keep every label hidden, or keep the shorter spelling.
TEST_F(LabelLayout, OneStepBackRestoresTheSameVisibleFormAndSize) {
    auto cells = window(4, 1, 20000);
    for (auto &cell : cells->cells) {
        cell.value = 12.4;
        formatLabelCell(cell, 100'000); // 1.24M or 1.2M
    }
    for (const double dpr : {1.0, 1.5, 2.0}) {
        const auto frame = [&](int width) {
            layout.layout(cells, atlas(), fit(QRectF(0, 0, 4 * width, 20), 4, 1), dpr, style(), glyphs);
        };
        for (int target : {36, 44}) {
            SCOPED_TRACE(target);
            layout.reset();
            frame(60);
            frame(target);
            const auto initial = layout.stats();
            ASSERT_EQ(initial.labels, 4u);
            ASSERT_EQ(initial.form, target == 36 ? 1 : 0);
            const auto before = labels(glyphs);
            auto transition = style();
            transition.zoomTransition = true;
            for (int width = target - 1; width > 29; --width)
                layout.layout(cells, atlas(), fit(QRectF(0, 0, 4 * width, 20), 4, 1), dpr, transition, glyphs);
            frame(29);
            EXPECT_EQ(layout.stats().labels, 0u);
            for (int width = 30; width < target; ++width)
                layout.layout(cells, atlas(), fit(QRectF(0, 0, 4 * width, 20), 4, 1), dpr, transition, glyphs);
            frame(target);
            EXPECT_EQ(layout.stats().labels, initial.labels);
            EXPECT_EQ(layout.stats().form, initial.form);
            EXPECT_EQ(layout.stats().sizePx, initial.sizePx);
            EXPECT_EQ(labels(glyphs), before);
        }
    }
}

TEST_F(LabelLayout, MiddleLuminanceChoosesTheHigherContrastInk) {
    auto cells = window(2, 1);
    auto s = style();
    PaletteGradients gray;
    gray.bid = gray.ask = {{0, 128, 128, 128}, {1, 128, 128, 128}};
    s.palette = makePalette(gray, {});
    layout.layout(cells, atlas(), fit(QRectF(0, 0, 360, 40), 2, 1), 1, s, glyphs);
    ASSERT_FALSE(glyphs.empty());
    EXPECT_EQ(glyphs.front().color.rgba(), HeatmapLabelLayout::kDarkText);
    s.opacity = .25f;
    layout.layout(cells, atlas(), fit(QRectF(0, 0, 360, 40), 2, 1), 1, s, glyphs);
    ASSERT_FALSE(glyphs.empty());
    EXPECT_EQ(glyphs.front().color.rgba(), HeatmapLabelLayout::kLightText);
}

// Hysteresis across frames: zooming back and forth inside the band never flips the text.
TEST_F(LabelLayout, NoFlipWhileZoomingInsideTheHysteresisBand) {
    auto cells = window(6, 4);
    auto s = style();
    s.currencySymbol = true;
    const double exact = inkWidth("$568k", 13) + 4;
    const auto frame = [&](double cellW) {
        layout.layout(cells, atlas(), fit(QRectF(0, 0, 6 * cellW, 4 * 40), 6, 4), 1.0, s, glyphs);
        return layout.stats().labels;
    };
    for (int i = 0; i < 20; ++i) EXPECT_EQ(frame(exact + 0.1 * (i % 20)), 0u) << "off: no spare width yet";
    EXPECT_EQ(frame(exact + chart::ChartTextRule::kHysteresisPx + 0.01), 24u);
    for (int i = 0; i < 20; ++i) EXPECT_EQ(frame(exact + 0.1 * (i % 20)), 24u) << "on: it still fits";
    EXPECT_EQ(frame(exact - 0.5), 0u);
    layout.reset();
    EXPECT_EQ(frame(exact + 1), 0u) << "reset forgets the decision";
    // A new timeframe, tick or symbol forgets it too (a new LabelCells of the same view).
    EXPECT_EQ(frame(exact + chart::ChartTextRule::kHysteresisPx + 0.01), 24u);
    EXPECT_EQ(frame(exact + 1), 24u);
    for (const auto change : {+[](LabelCells &c) { c.key.tickUnits = 50; }, +[](LabelCells &c) { c.key.asset = "ETH"; },
                              +[](LabelCells &c) { c.key.tfMs = 5 * minute; }}) {
        auto other = window(6, 4);
        change(*other);
        other->grid.tfMs = other->key.tfMs;
        // The same cells at the same pixels: the queried window at its own timeframe.
        const double tf = double(other->grid.tfMs);
        const auto camera = mapping(QRectF(0, 0, 6 * (exact + 1), 4 * 40), 1000.0 * tf, 1006.0 * tf, 100'000,
                                    100'004, tf);
        layout.layout(other, atlas(), camera, 1.0, s, glyphs);
        EXPECT_EQ(layout.stats().wanted, 24u) << "geometrically the same frame";
        EXPECT_EQ(layout.stats().labels, 0u) << "a new scope decides afresh";
        cells = window(6, 4);
        EXPECT_EQ(frame(exact + chart::ChartTextRule::kHysteresisPx + 0.01), 24u);
        EXPECT_EQ(frame(exact + 1), 24u);
    }
}

// HM-8: the label's baseline moves with its cell's snapped edge while panning, never on
// its own rounding: the offset from the cell's device-pixel top is constant.
TEST_F(LabelLayout, BaselineMovesWithTheSnappedCell) {
    auto cells = window(1, 6);
    for (const double dpr : {1.0, 2.0}) {
        std::set<double> offsets;
        for (int i = 0; i < 40; ++i) {
            const double pan = 0.037 * i; // price units; the row is 30 px tall
            const QRectF rect(0, 0, 160, 120);
            const auto m = mapping(rect, 1000.0 * minute, 1001.0 * minute, 100'001 + pan, 100'005 + pan);
            layout.layout(cells, atlas(), m, dpr, style(), glyphs);
            ASSERT_GT(layout.stats().labels, 0u);
            for (const auto &g : glyphs) {
                // The cell holding this label: rows 100001..100005 (top edge at the higher price).
                const double y = g.debugAnchor.y();
                double best = 1e9;
                for (int b = 100'002; b <= 100'006; ++b) {
                    const double top = std::round(m.priceToScreenY(double(b)) * dpr) / dpr;
                    if (top <= y && y - top < best) best = y - top;
                }
                offsets.insert(std::round(best * dpr * 1000) / 1000);
            }
        }
        EXPECT_EQ(offsets.size(), 1u) << "dpr " << dpr;
    }
}

// Principle 8: the same value prints the same text in every chart layer.
// wanted() places the smallest box exactly as drawing does: the snapped glyph quads with the
// atlas padding, not the ink. A card that touches only the padding of the narrowest box at
// the smallest size rules the label out; one just clear of it does not.
TEST_F(LabelLayout, WantedUsesTheGlyphQuadNotTheInk) {
    auto cells = window(1, 1);
    auto s = style();
    s.rule = chart::ChartTextRule::clamped(13, 13, 2); // the drawn size is the smallest size
    const auto camera = fit(QRectF(0, 0, 160, 40), 1, 1);
    layout.layout(cells, atlas(), camera, 1.0, s, glyphs);
    ASSERT_EQ(layout.stats().labels, 1u);
    const double quadLeft = glyphs.front().rect.left();
    const double padding = atlas().paddingPx() * 13.0 / atlas().fontPx();
    ASSERT_GT(padding, 0.3);
    for (const auto &[right, wanted] : {std::pair{quadLeft + 0.2, 0u}, std::pair{quadLeft - 0.05, 1u}}) {
        std::array<QRectF, 1> card{QRectF(QPointF(0, 0), QPointF(right, 40))};
        s.occlusion = card;
        HeatmapLabelLayout fresh;
        fresh.layout(cells, atlas(), camera, 1.0, s, glyphs);
        EXPECT_EQ(fresh.stats().wanted, wanted) << "card right edge " << right - quadLeft << " px from the quad";
        EXPECT_EQ(fresh.stats().labels, wanted);
    }
    // Rows below the hard minimum (13 + 2 x 2) want nothing; rows in the retention band do.
    HeatmapLabelLayout band;
    band.layout(cells, atlas(), fit(QRectF(0, 0, 160, 17), 1, 1), 1.0, style(), glyphs);
    EXPECT_EQ(band.stats().wanted, 1u) << "17 px rows are wanted (no turn-on margin here)";
    band.layout(cells, atlas(), fit(QRectF(0, 0, 160, 16.4), 1, 1), 1.0, style(), glyphs);
    EXPECT_EQ(band.stats().wanted, 0u);
}

// Principle 8: the same value and the same form give the same text in every chart layer
// (layers choose their form independently). Footprint numbers print each value through the
// same formatter, also in mixed-magnitude frames (no shared unit or decimals).
TEST(ChartNumbers, SameValueSameTextInEveryLayer) {
    for (const double value : {0.0042, 0.0642, 0.5, 1.005, 3.6, 12.5, 999.6, 12'345.0, 1'240'000.0, 2.1e9}) {
        SCOPED_TRACE(value);
        LabelCell cell;
        cell.value = value;
        formatLabelCell(cell, 1.0);
        for (const auto form : {chart::NumberForm::Full, chart::NumberForm::Compact}) {
            char shared[24];
            chart::formatChartNumber(value, shared, {form});
            EXPECT_STREQ(cell.asset[int(form)], shared);
            EXPECT_EQ(std::string(cell.usd[int(form)]), std::string("$") + shared);
        }
        char full[24], footer[24], cvd[24], badge[24];
        chart::formatChartNumber(value, full);
        chart::footerNumber(value, footer, false);
        chart::CvdGutterValues::format(value, cvd);
        const int n = chart::formatMoney(value, badge);
        badge[n] = 0;
        EXPECT_STREQ(footer, full);
        EXPECT_STREQ(cvd, full);
        EXPECT_STREQ(badge, cell.usd[0]);
    }
}

// No glyph outside the mapping's drawRect, over random views that cut cells at
// every edge (sub-cell pans and zooms), with a rect offset from the origin.
TEST_F(LabelLayout, NoGlyphOutsideTheDrawRect) {
    auto cells = window(40, 30);
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> u(0, 1);
    const QRectF rect(13.5, 7.25, 900, 500);
    size_t drawn = 0;
    for (int i = 0; i < 200; ++i) {
        const double cols = 6 + 20 * u(rng), rows = 8 + 20 * u(rng);
        const double t0 = (1000 - 3 + 30 * u(rng)) * minute, p0 = 100'000 - 3 + 20 * u(rng);
        const double dpr = i % 3 == 0 ? 1.0 : (i % 3 == 1 ? 1.5 : 2.0);
        layout.layout(cells, atlas(), mapping(rect, t0, t0 + cols * minute, p0, p0 + rows), dpr, style(), glyphs);
        drawn += glyphs.size();
        for (const auto &g : glyphs) {
            ASSERT_GE(g.rect.left(), rect.left() - 1e-9);
            ASSERT_GE(g.rect.top(), rect.top() - 1e-9);
            ASSERT_LE(g.rect.right(), rect.right() + 1e-9);
            ASSERT_LE(g.rect.bottom(), rect.bottom() + 1e-9);
        }
    }
    EXPECT_GT(drawn, 1000u);
}

// Each label's box is snapped to DEVICE pixels (round(x * dpr) / dpr), not to
// logical pixels: at 1.5x a half-logical-pixel origin is a whole device pixel.
TEST_F(LabelLayout, LabelBoxesSnapToDevicePixels) {
    auto cells = window(12, 10);
    for (const double dpr : {1.0, 1.5, 2.0}) {
        SCOPED_TRACE(dpr);
        const QRectF rect(0.3, 0.7, 12 * 61.3, 10 * 23.7); // odd sizes: centres fall between pixels
        layout.layout(cells, atlas(), mapping(rect, 1000.2 * minute, 1012.2 * minute, 100'000.4, 100'010.4), dpr, style(),
                      glyphs);
        ASSERT_GT(layout.stats().labels, 20u);
        size_t halfPixel = 0;
        for (const auto &[anchor, n] : labels(glyphs)) {
            EXPECT_NEAR(anchor.first * dpr, std::round(anchor.first * dpr), 1e-6);
            EXPECT_NEAR(anchor.second * dpr, std::round(anchor.second * dpr), 1e-6);
            halfPixel += std::abs(anchor.first - std::round(anchor.first)) > 0.25 ||
                         std::abs(anchor.second - std::round(anchor.second)) > 0.25;
        }
        if (dpr != 1.0) EXPECT_GT(halfPixel, 0u) << "some origins sit between logical pixels (device snapped)";
    }
}

// The hot path: the glyph runs are built once per LabelCells/currency; 120 frames
// of pans and zooms rebuild nothing and grow no vector.
TEST_F(LabelLayout, NoCapacityGrowthOver120Frames) {
    auto cells = window(100, 160); // the 16,000-cell query limit
    const QRectF rect(0, 0, 1600, 900);
    layout.layout(cells, atlas(), mapping(rect, 1010.0 * minute, 1030.0 * minute, 100'010, 100'040), 2.0, style(),
                  glyphs);
    ASSERT_GT(layout.stats().labels, 0u);
    const size_t internal = layout.capacityBytes(), outCapacity = glyphs.capacity();
    const uint64_t rebuilds = layout.stats().rebuilds;
    EXPECT_EQ(rebuilds, 1u);
    for (int i = 0; i < 120; ++i) {
        const double pan = 0.37 * i, zoom = 1.0 + 0.004 * i;
        layout.layout(cells, atlas(),
                      mapping(rect, (1010.0 + pan) * minute, (1010.0 + pan + 20 * zoom) * minute, 100'010 + pan / 2,
                              100'010 + pan / 2 + 30 * zoom),
                      2.0, style(), glyphs);
        ASSERT_GT(layout.stats().labels, 0u) << "frame " << i;
    }
    EXPECT_EQ(layout.capacityBytes(), internal);
    EXPECT_EQ(glyphs.capacity(), outCapacity);
    EXPECT_EQ(layout.stats().rebuilds, rebuilds) << "no glyph run rebuild while only the view changes";
    // A new result (or currency) rebuilds once.
    auto again = window(100, 160);
    layout.layout(again, atlas(), mapping(rect, 1010.0 * minute, 1050.0 * minute, 100'010, 100'050), 2.0, style(), glyphs);
    EXPECT_EQ(layout.stats().rebuilds, rebuilds + 1);
}

// The glyph budget, all or none: a form whose wanted labels need more than maxGlyphs glyphs
// is not used; Compact when it fits the budget, else no label at all, never a subset.
TEST_F(LabelLayout, TheGlyphBudgetIsAllOrNone) {
    auto cells = window(20, 20);
    const auto camera = fit(QRectF(0, 0, 20 * 90, 20 * 30), 20, 20);
    auto s = style();
    layout.layout(cells, atlas(), camera, 1.0, s, glyphs);
    ASSERT_EQ(layout.stats().labels, 400u);
    ASSERT_EQ(layout.stats().form, 0);
    size_t full = glyphs.size(), compact = 0;
    for (const auto &c : cells->cells) compact += std::strlen(c.usd[1]) - (std::strchr(c.usd[1], '$') ? 1 : 0);
    ASSERT_LT(compact, full);
    s.maxGlyphs = full - 1;
    HeatmapLabelLayout one;
    one.layout(cells, atlas(), camera, 1.0, s, glyphs);
    EXPECT_EQ(one.stats().labels, 400u) << "every label in the compact form";
    EXPECT_EQ(one.stats().form, 1);
    EXPECT_EQ(one.stats().droppedBudget, 0u);
    s.maxGlyphs = compact - 1;
    layout.layout(cells, atlas(), fit(QRectF(0, 0, 20 * 20, 20 * 30), 20, 20), 1.0, s, glyphs);
    layout.layout(cells, atlas(), camera, 1.0, s, glyphs);
    EXPECT_TRUE(glyphs.empty()) << "restoring a visible fit must revalidate the current budget";
    EXPECT_EQ(layout.stats().hidden, 400u);
    HeatmapLabelLayout none;
    none.layout(cells, atlas(), camera, 1.0, s, glyphs);
    EXPECT_EQ(none.stats().labels, 0u);
    EXPECT_TRUE(glyphs.empty());
    EXPECT_EQ(none.stats().hidden, 400u);
}

// Only labels the frame can show count for its decision: a wide label in a cell behind a
// footprint card or the footer band, or cut by the drawRect's edge, neither compacts nor
// hides the narrow labels that are visible.
TEST_F(LabelLayout, HiddenCellsDoNotDecideTheVisibleLabels) {
    auto cells = window(4, 1, 20000);
    const double values[] = {0.5, 0.6, 12.4, 0.7}; // x $100k: $50k $60k $1.24M $70k
    for (size_t i = 0; i < 4; ++i) {
        cells->cells[i].value = values[i];
        formatLabelCell(cells->cells[i], 100'000);
    }
    const double narrow = inkWidth("70k", 13) + 4 + chart::ChartTextRule::kHysteresisPx;
    ASSERT_LT(narrow, inkWidth("1.2M", 13) + 4);
    const auto camera = fit(QRectF(0, 0, 4 * narrow, 40), 4, 1);
    {
        HeatmapLabelLayout plain;
        plain.layout(cells, atlas(), camera, 1.0, style(), glyphs);
        EXPECT_EQ(plain.stats().labels, 0u) << "with the wide label visible, none fits";
    }
    for (const QRectF card : {QRectF(2 * narrow - 1, -5, narrow + 2, 50),   // a footprint card over the cell
                              QRectF(2 * narrow, 0, narrow, 40)}) {        // exactly the cell (footer band)
        std::array<QRectF, 1> cards{card};
        auto s = style();
        s.occlusion = cards;
        HeatmapLabelLayout fresh;
        fresh.layout(cells, atlas(), camera, 1.0, s, glyphs);
        EXPECT_EQ(fresh.stats().wanted, 3u);
        EXPECT_EQ(fresh.stats().labels, 3u);
        EXPECT_EQ(fresh.stats().form, 0) << "the narrow labels keep their full form";
    }
    // The wide cell cut by the drawRect's edge through its middle: its label can never draw.
    HeatmapLabelLayout clipped;
    auto view = mapping(QRectF(0, 0, 2.5 * narrow, 40), 1000.0 * minute, 1002.5 * minute, 100'000, 100'001);
    clipped.layout(cells, atlas(), view, 1.0, style(), glyphs);
    EXPECT_EQ(clipped.stats().labels, 2u);
    EXPECT_EQ(clipped.stats().form, 0);
}

// USD and asset text come from the query's preformatted buffers; switching
// rebuilds once and draws the other strings.
TEST_F(LabelLayout, CurrencyToggleDrawsTheOtherBuffer) {
    auto cells = window(4, 3);
    const QRectF rect(0, 0, 4 * 160, 3 * 40);
    auto s = style();
    layout.layout(cells, atlas(), fit(rect, 4, 3), 1.0, s, glyphs);
    const size_t usdGlyphs = glyphs.size();
    s.usd = false;
    layout.layout(cells, atlas(), fit(rect, 4, 3), 1.0, s, glyphs);
    EXPECT_EQ(layout.stats().rebuilds, 2u);
    EXPECT_EQ(layout.stats().labels, 12u);
    EXPECT_NE(glyphs.size(), usdGlyphs); // "$" and k/M vs the plain number
}

// Text colour follows the cell's palette colour: dark on bright cells.
TEST_F(LabelLayout, DarkTextOnBrightCells) {
    auto cells = window(2, 1, 0, [](uint32_t x, uint32_t) {
        return tiles::cellWord(tiles::kCellValid, x == 0 ? 6500 : 30000);
    });
    PaletteGradients white;
    white.bid = {{0, 0, 0, 0}, {1, 255, 255, 255}};
    white.ask = white.bid;
    auto s = style();
    s.palette = makePalette(white, {});
    layout.layout(cells, atlas(), fit(QRectF(0, 0, 400, 60), 2, 1), 1.0, s, glyphs);
    ASSERT_EQ(layout.stats().labels, 2u);
    std::set<QRgb> left, right;
    for (const auto &g : glyphs) (g.debugAnchor.x() < 200 ? left : right).insert(g.color.rgba());
    EXPECT_EQ(left, std::set<QRgb>{HeatmapLabelLayout::kLightText});
    EXPECT_EQ(right, std::set<QRgb>{HeatmapLabelLayout::kDarkText});
}
// The budgets at the shared renderer's limit: a 3840x2160 view of 96x108 cells with
// four-glyph labels (41,472 glyphs) draws all its labels and the renderer takes them with
// the small consumers' room; one Low glyph past ChartTextRenderer::kMaxGlyphs is dropped whole.
TEST_F(LabelLayout, A4kFrameFitsTheSharedTextLimit) {
    static_assert(HeatmapLabelLayout::kMaxGlyphs + 2000 <= size_t(ChartTextRenderer::kMaxGlyphs));
    auto cells = window(96, 108);
    for (auto &cell : cells->cells) {
        cell.value = 1.234; // x $100k: 123k in both forms
        formatLabelCell(cell, 100'000);
    }
    std::vector<ChartGlyphInstance> out;
    out.reserve(HeatmapLabelLayout::kMaxGlyphs);
    layout.layout(cells, atlas(), fit(QRectF(0, 0, 3840, 2160), 96, 108), 1.0, style(), out);
    ASSERT_EQ(layout.stats().labels, 96u * 108u);
    ASSERT_EQ(out.size(), 41'472u);
    QSGNode root;
    ChartTextRenderer renderer;
    renderer.beginFrame(&root, nullptr, atlas());
    renderer.submitGlyphs(out, ChartTextRenderer::Priority::Low);
    EXPECT_EQ(renderer.submittedGlyphs(), 41'472);
    std::vector<ChartGlyphInstance> rest(size_t(ChartTextRenderer::kMaxGlyphs) - out.size(), out.front());
    renderer.submitGlyphs(rest, ChartTextRenderer::Priority::Low);
    EXPECT_EQ(renderer.submittedGlyphs(), ChartTextRenderer::kMaxGlyphs) << "exactly at the limit";
    renderer.submitGlyphs({out.front()}, ChartTextRenderer::Priority::Low);
    EXPECT_EQ(renderer.droppedLowGlyphs(), 1);
    EXPECT_EQ(renderer.submittedGlyphs(), ChartTextRenderer::kMaxGlyphs);
    renderer.endFrame();
}

// The submit path (S7b review): ChartTextRenderer counts glyphs per colour with
// no per-call container and grows its colour buckets geometrically; ChartTextNode
// grows its geometry geometrically. Rising glyph counts reallocate O(log n) times,
// steady counts never.
TEST_F(LabelLayout, TextSubmissionAndGeometryGrowGeometrically) {
    std::vector<ChartGlyphInstance> batch;
    batch.reserve(40'000);
    auto fill = [&](size_t n) {
        batch.clear();
        for (size_t i = 0; i < n; ++i) {
            ChartGlyphInstance g;
            g.rect = QRectF(double(i % 900), double(i / 900), 6, 9);
            g.uv = QRectF(0, 0, 0.01, 0.5);
            g.color = QColor::fromRgba(i % 3 ? HeatmapLabelLayout::kLightText : HeatmapLabelLayout::kDarkText);
            batch.push_back(g);
        }
    };
    QSGNode root;
    ChartTextRenderer renderer;
    ChartTextNode node;
    size_t rendererGrowths = 0, nodeGrowths = 0, lastBytes = 0;
    int lastCapacity = 0;
    for (int frame = 0; frame < 120; ++frame) { // 250 .. 30,000 glyphs, rising every frame
        fill(250 + size_t(frame) * 250);
        renderer.beginFrame(&root, nullptr, atlas());
        renderer.submitGlyphs(batch, ChartTextRenderer::Priority::High);
        node.updateGeometry(batch);
        rendererGrowths += renderer.capacityBytes() != lastBytes;
        nodeGrowths += node.capacityGlyphs() != lastCapacity;
        lastBytes = renderer.capacityBytes();
        lastCapacity = node.capacityGlyphs();
    }
    EXPECT_LE(rendererGrowths, 30u) << "buckets grow geometrically, not to every new maximum";
    EXPECT_LE(nodeGrowths, 16u) << "geometry grows geometrically, not to every new maximum";
    // Exact-size growth would reallocate on all 120 rising frames.
    // Steady and falling counts: nothing grows.
    for (int frame = 0; frame < 120; ++frame) {
        fill(frame % 2 ? 30'000 : 12'000);
        renderer.beginFrame(&root, nullptr, atlas());
        renderer.submitGlyphs(batch, ChartTextRenderer::Priority::High);
        node.updateGeometry(batch);
        EXPECT_EQ(renderer.capacityBytes(), lastBytes);
        EXPECT_EQ(node.capacityGlyphs(), lastCapacity);
    }
    // Unused vertices after the drawn glyphs are degenerate (zero), so a shorter
    // frame draws nothing stale.
    fill(10);
    node.updateGeometry(batch);
    const auto *v = node.geometry()->vertexDataAsTexturedPoint2D();
    for (int i = 10 * 6; i < 30'000 * 6; i += 997) EXPECT_EQ(v[i].x, 0.0f) << i;
    // More colours than the counter tracks still submit every glyph.
    batch.clear();
    for (int i = 0; i < 40; ++i) {
        ChartGlyphInstance g;
        g.color = QColor::fromRgb(i * 5, 0, 0);
        batch.push_back(g);
    }
    renderer.beginFrame(&root, nullptr, atlas());
    renderer.submitGlyphs(batch, ChartTextRenderer::Priority::High);
    EXPECT_EQ(renderer.droppedGlyphs(), 0);
}

// The chart text charset before W-0176 added the chart symbols.
const QString kOneRowCharset = QStringLiteral(
    " 0123456789.+-,:/<>$%kMBABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz");
const QString kChartSymbols = QStringLiteral("\u0394\u00B1\u00B7\u2212\u03A3");

QString copyBundledFont(const QTemporaryDir& dir) {
    const QString path = dir.filePath("RobotoMono-Regular.ttf");
    if (!QFile::exists(path)) QFile::copy(":/fonts/RobotoMono/RobotoMono-Regular.ttf", path);
    return path;
}

MsdfAtlas buildMsdf(const QString& font, const QString& charset) {
    MsdfAtlas atlas;
    MsdfAtlas::BuildParams p;
    p.fontFamily = "Roboto Mono";
    p.fontPath = font;
    p.charset = charset;
    p.fontPx = 64;
    p.pxRange = 4.0f;
    EXPECT_TRUE(atlas.build(p));
    return atlas;
}

// Appending glyphs must leave every existing glyph on the same atlas texels with the
// same metrics: its rect in texels, its outline and advance, and the pixels of the
// original row. A different texel rect or row content shifts the sampled distance
// field and changes rendered chart text (golden 09.labels).
TEST(MsdfAtlasLayout, AppendingGlyphsKeepsExistingGlyphTexels) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString font = copyBundledFont(dir);
    ASSERT_TRUE(QFile::exists(font));
    const QByteArray previousFont = qgetenv("SENTINEL_MSDF_FONT");
    qputenv("SENTINEL_MSDF_FONT", font.toUtf8());
    const auto restore = qScopeGuard([&] {
        if (previousFont.isNull()) qunsetenv("SENTINEL_MSDF_FONT");
        else qputenv("SENTINEL_MSDF_FONT", previousFont);
    });

    const MsdfAtlas before = buildMsdf(font, kOneRowCharset);
    ASSERT_TRUE(before.isBuilt());
    // The production chart text atlas, as the chart builds it.
    chart::ChartLayers layers;
    layers.text.buildMsdfAtlas();
    ASSERT_TRUE(layers.text.atlasBuilt);
    const MsdfAtlas& after = layers.text.atlas.atlas();
    ASSERT_EQ(after.paddingPx(), before.paddingPx());

    const QImage a = before.image().convertToFormat(QImage::Format_RGB888);
    const QImage b = after.image().convertToFormat(QImage::Format_RGB888);
    ASSERT_EQ(b.width(), a.width()) << "appending a glyph must not widen the atlas";
    ASSERT_GE(b.height(), a.height());
    EXPECT_EQ(b.height() % a.height(), 0);
    EXPECT_EQ(b.copy(0, 0, a.width(), a.height()), a) << "the original row must keep its pixels";

    const auto texels = [](const MsdfAtlas& atlas, QChar c) {
        const QRectF uv = atlas.glyph(c).uv;
        const double w = atlas.image().width();
        const double h = atlas.image().height();
        return std::array<double, 4>{uv.x() * w, uv.y() * h, uv.width() * w, uv.height() * h};
    };
    for (const QChar c : kOneRowCharset) {
        SCOPED_TRACE(QString(c).toStdString());
        EXPECT_EQ(after.glyph(c).bounds, before.glyph(c).bounds);
        EXPECT_EQ(after.glyph(c).advance, before.glyph(c).advance);
        EXPECT_EQ(texels(after, c), texels(before, c));
    }

    // Each chart symbol has its own outline in its own cell below the original row.
    std::set<std::tuple<double, double, double, double>> shapes;
    for (const QChar c : kChartSymbols) {
        SCOPED_TRACE(QString(c).toStdString());
        const auto& glyph = after.glyph(c);
        EXPECT_GT(glyph.advance, 0.0f);
        EXPECT_GT(glyph.bounds.width(), 2.0 * after.paddingPx());
        EXPECT_GT(glyph.bounds.height(), 2.0 * after.paddingPx());
        EXPECT_GE(texels(after, c)[1], a.height());
        shapes.insert({glyph.bounds.x(), glyph.bounds.y(), glyph.bounds.width(), glyph.bounds.height()});
    }
    EXPECT_EQ(shapes.size(), size_t(kChartSymbols.size())) << "no shared missing-glyph box";

    // While the row count holds, a further glyph leaves the normalized UVs bit-identical.
    const QString production = kOneRowCharset + kChartSymbols;
    const MsdfAtlas more = buildMsdf(font, production + QStringLiteral("#"));
    ASSERT_EQ(more.image().size(), b.size());
    for (const QChar c : production) {
        SCOPED_TRACE(QString(c).toStdString());
        EXPECT_EQ(more.glyph(c).uv, after.glyph(c).uv);
    }
    EXPECT_GT(more.glyph(QChar('#')).advance, 0.0f);
}

// A cached atlas must round-trip the wrapped layout exactly.
TEST(MsdfAtlasLayout, CachedAtlasKeepsTheWrappedLayout) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString font = copyBundledFont(dir);
    const QString charset = kOneRowCharset + kChartSymbols;
    const MsdfAtlas built = buildMsdf(font, charset);
    const MsdfAtlas cached = buildMsdf(font, charset);
    ASSERT_TRUE(cached.isBuilt());
    EXPECT_EQ(cached.image().convertToFormat(QImage::Format_RGB888),
              built.image().convertToFormat(QImage::Format_RGB888));
    for (const QChar c : charset) {
        SCOPED_TRACE(QString(c).toStdString());
        EXPECT_EQ(cached.glyph(c).uv, built.glyph(c).uv);
        EXPECT_EQ(cached.glyph(c).bounds, built.glyph(c).bounds);
        EXPECT_EQ(cached.glyph(c).advance, built.glyph(c).advance);
    }
}

// An atlas cached under the one-row layout (key version msdf_atlas_v11) has every UV
// normalized to a different atlas size; it must not be loaded for the same charset.
TEST(MsdfAtlasLayout, OneRowLayoutCacheIsNotReused) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString font = copyBundledFont(dir);
    const QString charset = kOneRowCharset + kChartSymbols;
    const QString payload = QString("%1|%2|%3|%4|%5")
        .arg(font, QString::number(64), charset, QString::number(4.0f, 'f', 3), "msdf_atlas_v11");
    const QString key = QString::fromLatin1(
        QCryptographicHash::hash(payload.toUtf8(), QCryptographicHash::Sha1).toHex());
    const QString cacheDir =
        QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/glyph-cache/msdf";
    ASSERT_TRUE(QDir().mkpath(cacheDir));
    const QString base = QDir(cacheDir).filePath(key);
    QImage stale(4131, 97, QImage::Format_RGB888);
    stale.fill(Qt::black);
    ASSERT_TRUE(stale.save(base + ".png"));
    QFile meta(base + ".json");
    ASSERT_TRUE(meta.open(QIODevice::WriteOnly | QIODevice::Truncate));
    meta.write(QJsonDocument(QJsonObject{{"key", key}, {"fontPx", 64}, {"pxRange", 4.0}, {"paddingPx", 6}})
                   .toJson(QJsonDocument::Compact));
    meta.close();
    const auto removeStale = qScopeGuard([&] {
        QFile::remove(base + ".png");
        QFile::remove(base + ".json");
    });

    const MsdfAtlas atlas = buildMsdf(font, charset);
    ASSERT_TRUE(atlas.isBuilt());
    EXPECT_NE(atlas.image().size(), stale.size());
    EXPECT_GT(atlas.glyph(QChar(0x0394)).advance, 0.0f);
}
} // namespace

int main(int argc, char **argv) {
    QTemporaryDir home;
    if (!home.isValid()) return 1;
    qputenv("HOME", home.path().toUtf8());
    qputenv("CFFIXED_USER_HOME", home.path().toUtf8());
    QStandardPaths::setTestModeEnabled(true);
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    const auto data = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (!data.startsWith(home.path() + '/')) {
        qCritical() << "Test data directory escaped the temporary home:" << data;
        return 1;
    }
    Q_INIT_RESOURCE(sentinel_ui_fonts);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
