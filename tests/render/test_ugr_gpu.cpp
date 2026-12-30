// The main chart (UnifiedGridRenderer) on the GPU heatmap path, over
// a synthetic HMC2 recording through the shared HeatmapDataService (LabData's
// local configurator; the real recording is never touched). GPU cases use the
// selected QRhi backend (lab::OffscreenQuick) and skip with the reason when it
// cannot create one: a skipped case is no result.
#include "../support/FixedDisplayTime.hpp"
#include "chart/core/PriceFitter.hpp"
#include "../support/TestPaths.hpp"
#include "UnifiedGridRenderer.h"
#include "BookTopFixture.hpp"
#include "GoldenFlowSource.hpp"
#include "chart/core/FootprintLod.hpp"
#include "mainwindow/ChartAgentPort.hpp"
#include "chart/shell/HeatmapChartPort.hpp"
#include "chart/core/LiveEdge.hpp"
#include "datasources/CandleSeriesBuffer.hpp"
#include "lab/LabData.hpp"
#include "lab/OffscreenQuick.hpp"
#include "lab/RhiBackend.hpp"
#include "mainwindow/AgentApiInput.hpp"
#include "mainwindow/QmlSceneController.h"
#include "models/PriceAxisModel.hpp"
#include "models/TimeAxisModel.hpp"
#include "render/AlgoOverlayRenderer.hpp"
#include "render/CandlestickBatched.hpp"
#include "render/CandlestickOverlayItem.hpp"
#include "render/ChartPaneItem.hpp"
#include "chart/core/PaneValueAxis.hpp"
#include "render/heatmap/HeatmapSettingsModel.hpp"
#include "render/CandlePixelGeometry.hpp"
#include "render/PaneRenderSource.hpp"
#include "render/FrameContextBuilder.hpp"
#include "chart/core/FrameProducer.hpp"
#include "servermodel/TimeframeAggregator.hpp"
#include "render/profile/ProfileNode.hpp"
#include <QSGClipNode>
#include <typeinfo>
#include "render/PaperTradeOverlayModel.hpp"
#include "render/PaperTradeOverlayRenderer.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "render/heatmap/HeatmapCellQuery.hpp"
#include "render/heatmap/HeatmapPalette.hpp"
#include "servermodel/Hmc2Store.hpp"
#include "heatmap/LocalChunkTransport.hpp"
#include "../servermodel/FakeChunkTransport.hpp"
#include "SyntheticHmc2Fixture.hpp"
#include "marketdata/model/TradeData.h"
#include <QElapsedTimer>
#include <QNativeGestureEvent>
#include <QPointingDevice>
#include <QEventLoop>
#include <QGuiApplication>
#include <QQmlContext>
#include <QQmlComponent>
#include <QQmlEngine>
#include "render/TradeBubbleOverlayItem.hpp"
#include "chart/layers/ChartStack.hpp"
#include <QFile>
#include <QQuickRenderControl>
#include <QQuickView>
#include <QQuickWindow>
#include <QSGOpacityNode>
#include <QSGGeometryNode>
#include <QTemporaryDir>
#include <QTimer>
#include <QtQml/qqml.h>
#include <gtest/gtest.h>
#include <private/qquickitem_p.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstring>
#include <cmath>
#include <functional>
#include <limits>
#include <iostream>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <vector>
#include <cstdlib>
#include <new>

// Allocation counter for the lock-to-mid frame test (off unless a test turns it on).
namespace {
thread_local bool gCountAllocations = false;
thread_local size_t gAllocations = 0;
} // namespace
void* operator new(std::size_t size) {
    if (gCountAllocations) ++gAllocations;
    if (void* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace {
using namespace synthetic_hmc2;
QSGNode *paintRoot(QQuickItem *item) { return QQuickItemPrivate::get(item)->paintNode; }

// Body policy belongs to the production helper; image checks must use its
// device edges rather than the former round-to-nearest candle rasterization.
candle_pixels::Body bodyForFrame(const MappingFrameContext& frame, double bucket, double open, double close) {
    const auto& mapping = frame.mapping;
    const auto snap = candle_pixels::axisSnap(frame.raster);
    return candle_pixels::body(mapping.timeToScreenX(bucket), mapping.timeToScreenX(bucket + mapping.appendMs),
                               mapping.priceToScreenY(open), mapping.priceToScreenY(close),
                               frame.surfaceDpr, snap.x, snap.y);
}
void expectBodyRows(int top, int bottomExclusive, const candle_pixels::Body& expected, double dpr) {
    EXPECT_EQ(top, int(std::lround(expected.y.lo * dpr))) << "candle body top at this frame's rows";
    EXPECT_EQ(bottomExclusive, int(std::lround(expected.y.hi * dpr))) << "candle body bottom at this frame's rows";
}

// One synthetic recording (4 h) for the whole binary: the data path is configured
// once in main() and never reconfigured (a reconfigure with local chunk reads in
// flight is lab-only teardown territory, not the main chart's).
QTemporaryDir *fixtureDir = nullptr;
// A second recorded symbol at ~$0.00001 (price scale 1e10): a different price scale
// for the symbol-switch carry (its rows are 1e-8 near and 1e-7 deep).
recording::Hmc2Record tinyMinute(const std::string &layer, int64_t i) {
    auto r = syntheticMinute(layer, i);
    r.header.symbol = "TINY-USD";
    r.header.priceScale = 1e10;
    r.midOpen = r.midClose = r.midMin = r.midMax = r.midOpen * 100 / 1e10;
    return r;
}
// A third recorded symbol at BTC's price and price scale on another native grid: $4 rows
// in both layers. BTC's $10 tick is no multiple of them; ALT's own ticks start at $20.
recording::Hmc2Record altMinute(const std::string &layer, int64_t i) {
    auto r = syntheticMinute(layer, i);
    const int64_t units = 400;
    const double mid = r.midOpen;
    r.header.symbol = "ALT-USD";
    r.header.rowTickUnits = units;
    const int64_t shift = std::llround(mid * 100 / double(units)) - (r.bidRowLo + r.bidRowHi + 1) / 2;
    r.bidRowLo += shift; r.bidRowHi += shift; r.askRowLo += shift; r.askRowHi += shift;
    for (auto &e : r.entries) e.row += shift;
    return r;
}
void configureFixture() {
    fixtureDir = new QTemporaryDir;
    writeRecording(*fixtureDir, 4 * 60);
    lab::LabData::setLocalSymbolsForTest({"BTC-USD", "TINY-USD", "ALT-USD"});
    {
        recording::Hmc2Store writer(fixtureDir->path().toStdString());
        for (int64_t i = 0; i < 4 * 60; ++i)
            for (const char *layer : {"deep", "near"}) {
                writer.append(tinyMinute(layer, i));
                writer.append(altMinute(layer, i));
            }
    }
    lab::LabData::configure(fixtureDir->path().toStdString(), epoch + 4 * kHourMs);
}

heatmap::HeatmapChartSettings brightSettings() {
    heatmap::HeatmapChartSettings s;
    s.palettePreset = "Fire";
    s.sensitivityMin = 0.001; // the fixture's sizes (0.01..0.53) span the palette
    s.sensitivityMax = 1;
    return s;
}

class UgrGpu : public testing::Test {
protected:
    std::unique_ptr<lab::OffscreenQuick> scene;
    UnifiedGridRenderer *ugr = nullptr;
    QString error;
    // 4 h of history; views well inside it.
    const int64_t viewLo = epoch + 2 * kHourMs, viewHi = epoch + 2 * kHourMs + 40 * minute;
    void SetUp() override {
        if (const QString why = lab::gpuUnavailableReason(); !why.isEmpty()) GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
        scene = std::make_unique<lab::OffscreenQuick>();
        ASSERT_TRUE(scene->create(QSize(640, 320), &error)) << error.toStdString();
        scene->window()->setColor(Qt::black);
        ugr = new UnifiedGridRenderer(scene->window()->contentItem());
        ugr->setSize(QSizeF(640, 320));
        ugr->setHeatmapService(&lab::LabData::instance().service());
        ugr->setActiveSymbol("BTC-USD");
        ugr->view()->setTimeframe(int(minute));
        ugr->setHeatmapChartSettings(brightSettings());
    }
    void TearDown() override {
        delete ugr;
        ugr = nullptr;
        if (scene) scene->renderFrame(&error);
        scene.reset();
    }
    heatmap::gpu::HeatmapGpuLayer &layer() const { return *ugr->gpuHeatmapLayer(); }
    void gpuOn() { ugr->view()->setViewport(viewLo, viewHi, 99'900, 100'300); }
    void liveTradeAt(int64_t timeMs) {
        Trade trade{};
        trade.product_id = "BTC-USD";
        trade.price = 100'100;
        trade.size = 1;
        trade.timestamp = std::chrono::system_clock::time_point(std::chrono::milliseconds(timeMs));
        ugr->onTradeReceived(trade);
    }
    // Renders frames (offscreen rendering emits no frameSwapped: ask for each)
    // until done() holds or `ms` pass; onFrame runs after every frame.
    template <class Done, class OnFrame>
    bool pump(int ms, Done done, OnFrame onFrame) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < ms) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            ugr->update();
            image = scene->renderFrame(&error);
            if (image.isNull()) return false;
            onFrame();
            if (done()) return true;
        }
        return false;
    }
    template <class Done>
    bool pump(int ms, Done done) { return pump(ms, done, [] {}); }
    // Frames only when the scene asks for one (a real render loop): no update()
    // from the test, so the chart's own scheduling must keep work moving.
    template <class Done>
    bool pumpOnRequest(int ms, Done done, int *rendered = nullptr) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < ms) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            if (scene->frameRequested()) {
                image = scene->renderFrame(&error);
                if (image.isNull()) return false;
                if (rendered) ++*rendered;
            }
            if (done()) return true;
        }
        return false;
    }
    // True once no frame was requested for quietMs (within maxMs): the scene
    // went idle. Frames rendered meanwhile are counted in *rendered.
    bool pumpUntilQuiet(int quietMs, int maxMs, int *rendered = nullptr) {
        QElapsedTimer total, quiet;
        total.start();
        quiet.start();
        while (total.elapsed() < maxMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            if (scene->frameRequested()) {
                image = scene->renderFrame(&error);
                if (image.isNull()) return false;
                if (rendered) ++*rendered;
                quiet.restart();
            }
            if (quiet.elapsed() >= quietMs) return true;
        }
        return false;
    }
    double timeSpan() const {
        return double(ugr->getViewState()->getVisibleTimeEnd() - ugr->getViewState()->getVisibleTimeStart());
    }
    double priceSpan() const { return ugr->getViewState()->getMaxPrice() - ugr->getViewState()->getMinPrice(); }
    void initialPricePct5() {
        ClientConfig config;
        config.heatmap.initialPricePct = 5;
        ugr->applyClientConfig(config);
    }
    bool frames(int n) {
        int left = n;
        pump(10'000, [&] { return --left <= 0; });
        return left <= 0 && !image.isNull();
    }
    bool settle() {
        int streak = 0;
        const bool ok = pump(30'000, [&] {
            const auto &st = layer().tileStats();
            // A zoom glide (A2) is part of settling: it lands on a rung (a test's manual
            // glide clock moves on while it settles).
            if (ugr->zoomGliding()) clockMs += 20;
            const bool ready = layer().densitySuspended()
                ? st.residentSources.load() == 0 && st.drawnTfMs.load() == 0
                : layer().settled();
            streak = ready && !st.crossfading.load() && !st.holding.load() && !ugr->zoomGliding()
                         ? streak + 1
                         : 0;
            return streak >= 3;
        });
        if (!ok && error.isEmpty()) error = QStringLiteral("did not settle");
        return ok;
    }
    // Fraction of the view's width the current picture draws from content (span
    // or live bins, not loading) in the last frame.
    double coverage() const {
        const auto mapping = ugr->currentTimeAxisMapping();
        return coverage(mapping.viewStartMs, mapping.viewEndMs);
    }
    // Drawn fraction of [lo, hi): the view, or the range a view had before it changed.
    double coverage(double lo, double hi) const {
        double drawn = 0;
        for (const auto &s : layer().tileStats().segments())
            if (s.layer == 0 && s.kind != heatmap::gpu::HeatmapTileStats::Segment::Loading)
                drawn += std::max(0.0, std::min(hi, double(s.hiMs)) - std::max(lo, double(s.loMs)));
        return hi > lo ? drawn / (hi - lo) : 0;
    }
    qint64 clockMs = 1'000;
    QImage image;
    // Whole-pixel mapping: what the last frame drew (the source of
    // GET /api/v1/viewport `drawn`).
    chart_raster::RasterCamera drawn() const { return ugr->currentFrameContext().raster; }
    // The time window the next frame draws at rest (whole ms around it; a zoom glide's
    // target): the price fit's candles.
    std::pair<int64_t, int64_t> drawnWindow() const {
        const auto cam = ugr->restCameraNow(false);
        return {int64_t(std::floor(cam.drawnStartMs)), int64_t(std::ceil(cam.drawnEndMs))};
    }
    static bool whole(double v) { return std::abs(v - std::round(v)) < 1e-6; }
    // Smooth zoom (A2): the glide clock under the test's control, and wheel input as
    // the platform delivers it (a mouse notch: no pixel delta, no scroll phase).
    void manualZoomClock() { ugr->setZoomClockForTest([this] { return clockMs; }); }
    void notch(int clicks, QPointF at, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
        QWheelEvent event(at, scene->window()->mapToGlobal(at), {}, {0, 120 * clicks}, Qt::NoButton, modifiers,
                          Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(scene->window(), &event);
    }
    // A trackpad scroll event (pixel deltas, a phase).
    void scroll(int angle, Qt::ScrollPhase phase, QPointF at) {
        QWheelEvent event(at, scene->window()->mapToGlobal(at), {0, angle / 4}, {0, angle}, Qt::NoButton,
                          Qt::NoModifier, phase, false);
        QCoreApplication::sendEvent(scene->window(), &event);
    }
    void wheelAngle(int angle, QPointF at) { // a mouse wheel event of `angle` units (120: one notch)
        QWheelEvent event(at, scene->window()->mapToGlobal(at), {}, {0, angle}, Qt::NoButton, Qt::NoModifier,
                          Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(scene->window(), &event);
    }
    // The chart's tick prediction for a price span over [start, end) about ap at fracY
    // (ChartCamera::tickPredictor): the Manual tick, including its one-pixel floor.
    chart_raster::TickAt tickOver(qint64 start, qint64 end, double ap, double fracY) const {
        return [this, start, end, ap, fracY](double span) {
            const double hi = ap + fracY * span;
            const int64_t units = layer().predictTickUnits({double(start), double(end), hi - span, hi});
            return units > 0 ? heatmap::fromUnits(units, layer().priceScale()) : 0.0;
        };
    }
    void pinch(Qt::NativeGestureType type, double value, QPointF at) {
        QNativeGestureEvent event(type, QPointingDevice::primaryPointingDevice(), 2, at, at,
                                  scene->window()->mapToGlobal(at), value, QPointF());
        QCoreApplication::sendEvent(scene->window(), &event);
    }
    // One frame at glide time `ms`, then the frames to the landing (the clock past the
    // glide's end): the landing frame is the first frame drawn after it.
    bool frameAt(qint64 ms) {
        clockMs = ms;
        return frames(1);
    }
    bool landGlide() {
        clockMs += chart_raster::kZoomGlideMs + 1;
        return frames(1);
    }
    void noLabels() {
        auto settings = brightSettings();
        settings.showLabels = false; // nothing drawn inside a cell
        ugr->setHeatmapChartSettings(settings);
    }
    // An explicit price window of `rowsPx` device px per row of the drawn tick
    // about its centre (auto price scale off), then two frames.
    // The nearest whole-row view of the stored price span (rows on device pixel edges).
    bool wholeRows() {
        return setRows(std::max(1.0, std::round(drawn().heightDev * layer().tickPrice() / priceSpan())));
    }
    bool setRows(double rowsPx) {
        const auto *view = ugr->getViewState();
        const double centre = (view->getMinPrice() + view->getMaxPrice()) * 0.5;
        const double span = drawn().heightDev * layer().tickPrice() / rowsPx;
        ugr->view()->setViewport(view->getVisibleTimeStart(), view->getVisibleTimeEnd(), centre - span / 2, centre + span / 2);
        return frames(2);
    }
    // The greatest common divisor of the vertical colour runs that touch neither
    // edge, over a spread of pixel columns: the drawn row height. The grey veil and
    // loading hatches are screen-space stripes inside whole cells: their runs are
    // skipped (the cells around them are still whole rows).
    static bool hatch(QRgb c) {
        const int hi = std::max({qRed(c), qGreen(c), qBlue(c)}), lo = std::min({qRed(c), qGreen(c), qBlue(c)});
        return (hi > 0 && hi - lo <= 8) || c == qRgb(27, 41, 61) || c == qRgb(14, 20, 31);
    }
    static int bandHeight(const QImage &picture) {
        int g = 0;
        for (int x = 20; x < picture.width() - 20; x += 37) {
            int start = 0;
            for (int y = 1; y <= picture.height(); ++y) {
                if (y < picture.height() && picture.pixel(x, y) == picture.pixel(x, start)) continue;
                if (start > 0 && y < picture.height() && !hatch(picture.pixel(x, start))) g = std::gcd(g, y - start);
                start = y;
            }
        }
        return g;
    }
    // Pixels of `now` that differ from `before` shifted by (dx, dy), over the
    // interior both cover (a margin away from every edge). The veil and loading
    // hatches are stripes in screen pixels by design (they never move with the
    // cells): hatch pixels are not compared; *compared counts the rest.
    // The largest colour channel difference between `now` and `before` moved by (dx, dy).
    static int shiftedDelta(const QImage &now, const QImage &before, int dx, int dy, int margin = 20) {
        int delta = 0;
        for (int y = margin; y < now.height() - margin; ++y)
            for (int x = margin; x < now.width() - margin; ++x) {
                const QRgb a = now.pixel(x, y), b = before.pixel(x - dx, y - dy);
                delta = std::max({delta, std::abs(qRed(a) - qRed(b)), std::abs(qGreen(a) - qGreen(b)),
                                  std::abs(qBlue(a) - qBlue(b)), std::abs(qAlpha(a) - qAlpha(b))});
            }
        return delta;
    }
    static int shiftedDifferences(const QImage &now, const QImage &before, int dx, int dy, int margin = 20,
                                  int *compared = nullptr) {
        int differences = 0, n = 0;
        for (int y = margin; y < now.height() - margin; ++y)
            for (int x = margin; x < now.width() - margin; ++x) {
                const QRgb a = now.pixel(x, y), b = before.pixel(x - dx, y - dy);
                if (hatch(a) && hatch(b)) continue;
                differences += a != b;
                ++n;
            }
        if (compared) *compared = n;
        return differences;
    }
};

TEST_F(UgrGpu, SettlesOnTheProductionPath) {
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    const auto &s = layer().tileStats();
    EXPECT_EQ(s.errors.load(), 0u);
    EXPECT_EQ(s.missingDraws.load(), 0u);
    EXPECT_GT(s.residentSources.load(), 0u);
    EXPECT_GT(layer().tickUnits(), 0);
    EXPECT_DOUBLE_EQ(ugr->view()->heatmapTickSize(), layer().tickPrice()) << "heatmapTickSize reports the drawn tick";
    EXPECT_GT(coverage(), 0.99);
    // The paint root is the gpu one: a plain node whose first child gates the tile node.
    QSGNode *root = paintRoot(ugr);
    ASSERT_TRUE(root);
    EXPECT_EQ(root->type(), QSGNode::BasicNodeType);
    ASSERT_TRUE(root->firstChild());
    EXPECT_EQ(root->firstChild()->type(), QSGNode::OpacityNodeType);
    EXPECT_EQ(static_cast<QSGOpacityNode *>(root->firstChild())->opacity(), 1.0);
    EXPECT_EQ(root->firstChild()->firstChild()->type(), QSGNode::RenderNodeType);
    // The camera can leave the heatmap density envelope.
    EXPECT_EQ(ugr->getViewState()->maxTimeSpanMs(), 8192.0 * minute);
}

// Candles map through the
// frame's TimeAxisMapping; the heatmap's column and row edges are exactly (not +-1) where
// the mapping puts the timeframe and bin boundaries, on whole device pixels; a candle's
// body is centred to the nearest whole pixel in its heatmap column. A body whose
// open/close sit on bin edges starts and ends on heatmap row edges. The same under drags of 0.3 and 2.7 device
// px (whole-pixel moves of 0 and 3 px), and a release keeps the dragged picture.
TEST_F(UgrGpu, CandlesAlignWithHeatmapColumns) {
    noLabels();
    // 41.3 columns over 640 px (15.5 px each: drawn at 15), starting a third of a column
    // in (not minute-aligned), about $417 over 320 px on whole rows of the drawn tick.
    const int64_t lo = viewLo + minute / 3;
    ugr->view()->setViewport(lo, lo + 41 * minute + 3 * minute / 10, 99'900, 100'317);
    ASSERT_TRUE(settle()) << error.toStdString();
    ASSERT_TRUE(wholeRows()) << error.toStdString();
    ASSERT_TRUE(settle()) << error.toStdString();
    const double tick = layer().tickPrice();
    ASSERT_GT(tick, 0);
    // Bullish bodies whose open and close are bin edges, wicks beyond the view.
    const double open = std::round(100'050 / tick) * tick, close = open + 12 * tick;
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int64_t t = (lo / minute - 2) * minute; t < lo + 44 * minute; t += minute)
        bars.push_back({t, t + minute, open, 100'400, 99'800, close, 1.0, true, 0, false});
    buffer.applyHistory("BTC-USD", 60000, bars);
    auto *candles = new CandlestickOverlayItem(scene->window()->contentItem());
    candles->setSize(ugr->size());
    candles->setMappingProvider(ugr);
    candles->setCandleBuffer(&buffer);
    candles->setSymbol("BTC-USD");
    candles->setTimeframeMs(60000);

    auto check = [&](const char *label) {
        SCOPED_TRACE(label);
        // The heatmap alone, then with the candles.
        candles->setVisible(false);
        ASSERT_TRUE(frames(3)) << error.toStdString();
        const QImage heat = image;
        const auto frame = ugr->currentFrameContext();
        const auto mapping = frame.mapping;
        const auto cam = drawn();
        ASSERT_TRUE(mapping.valid && cam.valid);
        ASSERT_EQ(cam.colPx, 15);
        EXPECT_FALSE(cam.free) << "whole rows";
        candles->setVisible(true);
        ASSERT_TRUE(frames(3)) << error.toStdString();
        const QImage withCandles = image;
        // Column edges: whole pixels, measured exactly there and nowhere else.
        auto edgeStrength = [&](int x) {
            int changes = 0;
            for (int y = 5; y < 315; y += 2) changes += heat.pixel(x - 1, y) != heat.pixel(x, y);
            return changes;
        };
        std::vector<int> edges;
        for (int64_t t = (int64_t(mapping.viewStartMs) / minute + 1) * minute; t < mapping.viewEndMs; t += minute) {
            const double x = mapping.timeToScreenX(double(t));
            EXPECT_TRUE(whole(x)) << "column edge at x=" << x;
            edges.push_back(int(std::lround(x)));
        }
        int matched = 0;
        for (const int e : edges) {
            if (e < 2 || e > 637) continue;
            EXPECT_GE(edgeStrength(e), 40) << "a heatmap column edge at x=" << e;
            EXPECT_EQ(edgeStrength(e - 1), 0) << "inside the column left of x=" << e;
            EXPECT_EQ(edgeStrength(e + 1), 0) << "inside the column right of x=" << e;
            matched += edgeStrength(e) >= 40;
        }
        EXPECT_GE(matched, 35);
        for (int x = 2; x < 638; ++x)
            if (edgeStrength(x) > 0)
                EXPECT_TRUE(std::find(edges.begin(), edges.end(), x) != edges.end())
                    << "a vertical edge at x=" << x << " where no column boundary maps";
        // Row edges: every vertical colour change of the heatmap is a bin edge.
        int rowEdges = 0;
        for (int x = 7; x < 640; x += 53)
            for (int y = 1; y < 320; ++y)
                if (heat.pixel(x, y - 1) != heat.pixel(x, y)) {
                    EXPECT_TRUE(whole(cam.priceAtYDev(y) / tick)) << "a row edge at y=" << y << " x=" << x;
                    ++rowEdges;
                }
        EXPECT_GE(rowEdges, 50);
        const double yClose = mapping.priceToScreenY(close), yOpen = mapping.priceToScreenY(open);
        ASSERT_TRUE(whole(yClose) && whole(yOpen)) << yClose << " " << yOpen;
        const int yMid = int(std::lround((yClose + yOpen) / 2));
        int checked = 0;
        for (size_t i = 0; i + 1 < edges.size(); ++i) {
            const int a = edges[i], b = edges[i + 1];
            if (a < 2 || b > 637) continue;
            int first = -1, last = -1;
            for (int x = a; x < b; ++x)
                if (withCandles.pixel(x, yMid) != heat.pixel(x, yMid)) {
                    if (first < 0) first = x;
                    last = x;
                }
            ASSERT_GE(first, 0) << "a candle body in the column [" << a << ", " << b << ")";
            const int width = std::min(b - a - 2, int(std::lround(13 * frame.surfaceDpr)));
            const int inset = (b - a - width) / 2;
            EXPECT_EQ(first, a + inset) << "body left equals column left + capped-width inset";
            EXPECT_EQ(last + 1, a + inset + width) << "body right keeps the requested width";
            EXPECT_LE(std::abs(first + last - (a + b - 1)), 1) << "nearest whole-pixel centre";
            // The body's rows (beside the wick): from the close's row edge to the open's.
            int top = -1, bottom = -1;
            for (int y = 0; y < 320; ++y)
                if (withCandles.pixel(first + 1, y) != heat.pixel(first + 1, y)) {
                    if (top < 0) top = y;
                    bottom = y;
                }
            const auto expected = bodyForFrame(frame, mapping.screenXToTime(a), open, close);
            EXPECT_FLOAT_EQ(expected.y.lo, yClose) << "close is a heatmap bin edge";
            EXPECT_FLOAT_EQ(expected.y.hi, yOpen) << "open is a heatmap bin edge";
            expectBodyRows(top, bottom + 1, expected, frame.surfaceDpr);
            ++checked;
        }
        EXPECT_GE(checked, 35);
    };
    check("still");
    for (const double drag : {0.3, 2.7}) {
        const auto before = drawn();
        ugr->view()->beginPanAt(320, 160);
        ugr->view()->updatePanAt(320 + drag, 160 + drag);
        check(drag < 1 ? "dragged 0.3 px" : "dragged 2.7 px");
        const auto during = drawn();
        EXPECT_EQ(before.leftColIndex - during.leftColIndex, std::llround(drag));
        EXPECT_EQ(during.topRowIndex - before.topRowIndex, std::llround(drag));
        const QImage dragged = image;
        ugr->view()->endPanAt();
        ASSERT_TRUE(frames(3)) << error.toStdString();
        EXPECT_EQ(drawn().leftColIndex, during.leftColIndex) << "the release keeps the dragged columns";
        EXPECT_EQ(drawn().topRowIndex, during.topRowIndex) << "the release keeps the dragged rows";
        EXPECT_EQ(image, dragged) << "the release does not move the picture";
    }
    delete candles;
}

// B3's small/wide columns and both device ratios on the real sync/render path.
// Inspect submitted geometry as well as the heatmap pixels: C3 has a one-pixel
// body under its wick, so an image alone cannot distinguish those two quads.
TEST_F(UgrGpu, CandleBodyEdgesAtEveryColumnWidthAndDeviceRatio) {
    noLabels();
    ugr->setWidth(320);
    auto* view = ugr->getViewState();
    view->setAutoPriceScale(false);
    CandleSeriesBuffer buffer;
    auto* candles = new CandlestickOverlayItem(scene->window()->contentItem());
    candles->setSize(ugr->size());
    candles->setMappingProvider(ugr);
    candles->setCandleBuffer(&buffer);
    candles->setSymbol("BTC-USD");
    candles->setTimeframeMs(60000);
    for (double dpr : {1.0, 2.0}) {
        ASSERT_TRUE(scene->setDevicePixelRatio(dpr, &error)) << error.toStdString();
        emit scene->window()->screenChanged(scene->window()->screen());
        for (int columns : {3, 4, 5, 8, 10, 11, 12, 15, 20, 32, 60}) {
            if (columns < 2 * dpr) continue; // below the 2 logical px zoom-out limit
            SCOPED_TRACE(::testing::Message() << "C=" << columns << " dpr=" << dpr);
            const qint64 lo = epoch + minute / 3;
            ugr->view()->setViewport(lo, lo + std::llround(320 * dpr * minute / columns), 99'900, 100'300);
            ASSERT_TRUE(settle()) << error.toStdString();
            const double tick = drawn().tick;
            const double open = std::round(100'050 / tick) * tick, close = open + 4 * tick;
            std::vector<CandleSeriesBuffer::CandleBar> bars;
            for (qint64 t = lo / minute * minute; t < view->getVisibleTimeEnd() + minute; t += minute)
                bars.push_back({t, t + minute, open, close, open, close, 1, true, 0, false});
            buffer.applyHistory("BTC-USD", 60000, bars);
            ugr->view()->beginPanAt(320, 160);
            ugr->view()->updatePanAt(320 + 0.3 / dpr, 160 + 0.3 / dpr);
            ASSERT_TRUE(frames(3)) << error.toStdString();
            const auto cam = drawn();
            ASSERT_FALSE(cam.free);
            ASSERT_EQ(cam.colPx, columns);
            ASSERT_EQ(cam.dpr, dpr);
            const auto mapping = ugr->currentTimeAxisMapping();
            const auto* root = paintRoot(candles);
            ASSERT_TRUE(root);
            const auto* geometry = static_cast<const QSGGeometryNode*>(root->lastChild())->geometry();
            const auto* v = geometry->vertexDataAsColoredPoint2D();
            ASSERT_GT(geometry->vertexCount(), 0);
            const double width = candle_pixels::snappedBodyWidth(
                columns, dpr, candle_pixels::kCandleBodyFraction, candle_pixels::kCandleMaxBodyLogicalPx);
            const double inset = std::floor((columns - width) * 0.5);
            int checked = 0;
            for (int i = 0; i < geometry->vertexCount(); i += 6) {
                if (v[i].x < 0 || v[i+2].x > 320) continue;
                const qint64 t = std::llround(mapping.screenXToTime(v[i].x - inset / dpr) / minute) * minute;
                EXPECT_NEAR(v[i].x * dpr, cam.xDev(t) + inset, 1e-4);
                EXPECT_NEAR(v[i+2].x * dpr, cam.xDev(t) + inset + width, 1e-4);
                EXPECT_NEAR(v[i].y * dpr, cam.yDev(close), 1e-4);
                EXPECT_NEAR(v[i+1].y * dpr, cam.yDev(open), 1e-4);
                // The heatmap changes exactly at the column boundary beside this body.
                const int edge = std::lround(cam.xDev(t));
                if (edge > 0 && edge < image.width()) {
                    int changes = 0;
                    for (int y = 5; y < image.height() - 5; y += 2)
                        changes += image.pixel(edge-1, y) != image.pixel(edge, y);
                    EXPECT_GT(changes, 0);
                }
                ++checked;
            }
            EXPECT_GE(checked, columns <= 20 ? 10 : 3) << "including the widest columns";
            ugr->view()->endPanAt();
        }
    }
    delete candles;
}

// A pan in 0.3 x 0.2 device px steps moves the heatmap, the
// candles and the axis labels by the same whole pixels every frame (the picture is
// the first frame translated; label positions shift by exactly that much).
TEST_F(UgrGpu, APanMovesEveryLayerByTheSameWholePixels) {
    noLabels();
    const int64_t lo = viewLo + minute / 3;
    ugr->view()->setViewport(lo, lo + 41 * minute + 3 * minute / 10, 99'900, 100'317); // fractional px per column
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int64_t t = (lo / minute - 2) * minute; t < lo + 44 * minute; t += minute) {
        const double base = 100'000 + double((t / minute) % 9) * 13.7;
        bars.push_back({t, t + minute, base, base + 61.3, base - 47.9, base + 22.1, 1.0, true, 0, false});
    }
    buffer.applyHistory("BTC-USD", 60000, bars);
    auto *candles = new CandlestickOverlayItem(scene->window()->contentItem());
    candles->setSize(ugr->size());
    candles->setMappingProvider(ugr);
    candles->setCandleBuffer(&buffer);
    candles->setSymbol("BTC-USD");
    candles->setTimeframeMs(60000);
    PriceAxisModel priceAxis;
    TimeAxisModel timeAxis;
    priceAxis.setTarget(ugr);
    timeAxis.setTarget(ugr);
    ASSERT_TRUE(settle()) << error.toStdString();
    ASSERT_TRUE(wholeRows()) << error.toStdString(); // whole rows: labels on whole pixels
    ASSERT_TRUE(settle()) << error.toStdString();
    ASSERT_TRUE(frames(3)) << error.toStdString();
    const QImage base = image;
    std::vector<AxisModel::TickSnapshot> price0, time0, ticks;
    priceAxis.copyTicks(price0);
    timeAxis.copyTicks(time0);
    ASSERT_GE(price0.size(), 2u);
    ASSERT_GE(time0.size(), 2u);
    auto positionOf = [](const std::vector<AxisModel::TickSnapshot> &list, double value) -> std::optional<double> {
        for (const auto &t : list)
            if (t.value == value) return t.position;
        return std::nullopt;
    };
    ugr->view()->beginPanAt(320, 160);
    int moved = 0;
    for (int i = 1; i <= 40; ++i) {
        const QPointF drag(0.3 * i, 0.2 * i);
        ugr->view()->updatePanAt(320 + drag.x(), 160 + drag.y());
        ASSERT_TRUE(frames(1)) << error.toStdString();
        const int dx = int(std::llround(drag.x())), dy = int(std::llround(drag.y()));
        int pixels = 0;
        EXPECT_EQ(shiftedDifferences(image, base, dx, dy, 20, &pixels), 0)
            << "frame " << i << ": not the first picture moved by (" << dx << ", " << dy << ")";
        EXPECT_GT(pixels, 100'000) << "frame " << i;
        int compared = 0;
        priceAxis.copyTicks(ticks);
        for (const auto &t : ticks) {
            EXPECT_TRUE(whole(t.position)) << "price label at y=" << t.position;
            if (const auto p0 = positionOf(price0, t.value)) {
                EXPECT_DOUBLE_EQ(t.position - *p0, double(dy)) << "frame " << i << " price label " << t.value;
                ++compared;
            }
        }
        timeAxis.copyTicks(ticks);
        for (const auto &t : ticks) {
            EXPECT_TRUE(whole(t.position)) << "time label at x=" << t.position;
            if (const auto p0 = positionOf(time0, t.value)) {
                EXPECT_DOUBLE_EQ(t.position - *p0, double(dx)) << "frame " << i << " time label " << t.value;
                ++compared;
            }
        }
        EXPECT_GE(compared, 3) << "frame " << i << ": labels kept across the pan";
        moved += dx != 0;
    }
    const QImage dragged = image;
    ugr->view()->endPanAt();
    ASSERT_TRUE(frames(3)) << error.toStdString();
    EXPECT_EQ(image, dragged) << "the release does not move the picture";
    EXPECT_GE(moved, 35);
    delete candles;
}

// A stored price span that is no whole-row view of the drawn tick ($417 over 320 px)
// rests free: the drawn price window is exactly the stored one, the heatmap, the candle
// bodies and the price labels all map through that frame's camera, a drag moves the whole
// picture by whole device pixels and its release keeps the picture.
TEST_F(UgrGpu, AnOffRowSpanRestsFreeAndEveryLayerFollows) {
    noLabels();
    const int64_t lo = viewLo + minute / 3;
    ugr->view()->setViewport(lo, lo + 41 * minute + 3 * minute / 10, 99'900, 100'317);
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    const double open = 100'050.3, close = 100'151.7;
    for (int64_t t = (lo / minute - 2) * minute; t < lo + 44 * minute; t += minute)
        bars.push_back({t, t + minute, open, 100'250, 99'950, close, 1.0, true, 0, false});
    buffer.applyHistory("BTC-USD", 60000, bars);
    auto *candles = new CandlestickOverlayItem(scene->window()->contentItem());
    candles->setSize(ugr->size());
    candles->setMappingProvider(ugr);
    candles->setCandleBuffer(&buffer);
    candles->setSymbol("BTC-USD");
    candles->setTimeframeMs(60000);
    PriceAxisModel priceAxis;
    priceAxis.setTarget(ugr);
    ASSERT_TRUE(settle()) << error.toStdString();
    ASSERT_TRUE(frames(3)) << error.toStdString();
    const QRgb body = QColor("#2EBD85").rgb();
    std::vector<AxisModel::TickSnapshot> ticks;
    auto check = [&](const char *label) {
        SCOPED_TRACE(label);
        const auto cam = drawn();
        const auto frame = ugr->currentFrameContext();
        ASSERT_TRUE(cam.valid);
        EXPECT_TRUE(cam.free);
        EXPECT_FALSE(ugr->zoomGliding());
        EXPECT_EQ(cam.colPxF, double(cam.colPx)) << "columns stay whole";
        const int64_t bucket = (lo / minute + 20) * minute;
        const auto expected = bodyForFrame(frame, bucket, open, close);
        const int x = int(std::floor((expected.x.lo + (expected.x.hi - expected.x.lo) * 0.25) * frame.surfaceDpr));
        int top = -1, bottom = -1;
        for (int y = 0; y < image.height(); ++y)
            if (image.pixel(x, y) == body) {
                if (top < 0) top = y;
                bottom = y;
            }
        ASSERT_GE(top, 0) << "a candle body";
        EXPECT_LE(std::abs(top - expected.y.lo * frame.surfaceDpr), 1.0) << "body top at this frame's rows";
        EXPECT_LE(std::abs(bottom + 1 - expected.y.hi * frame.surfaceDpr), 1.0) << "body bottom at this frame's rows";
        priceAxis.copyTicks(ticks);
        ASSERT_FALSE(ticks.empty());
        for (const auto &t : ticks)
            EXPECT_NEAR(t.position, cam.yDev(t.value) / cam.dpr, 1e-6) << "price label " << t.value;
    };
    const auto before = drawn();
    EXPECT_NEAR(before.drawnMaxPrice, 100'317, 1e-6) << "exactly the stored window";
    EXPECT_NEAR(before.drawnMinPrice, 99'900, 1e-6);
    check("still");
    const QImage base = image;
    ugr->view()->beginPanAt(320, 160);
    ugr->view()->updatePanAt(320 + 7.3, 160 + 4.6);
    ASSERT_TRUE(frames(2)) << error.toStdString();
    check("dragged");
    // Fractional row edges blend with coverage: the moved picture matches to within one
    // 8-bit level (the float coverage of an edge at another origin).
    EXPECT_LE(shiftedDelta(image, base, 7, 5), 1) << "the drag moves the picture by whole pixels";
    EXPECT_NEAR(drawn().topF - before.topF, 5.0, 1e-6);
    const QImage dragged = image;
    ugr->view()->endPanAt();
    ASSERT_TRUE(frames(3)) << error.toStdString();
    check("released");
    EXPECT_LE(shiftedDelta(image, dragged, 0, 0), 1) << "the release does not move the picture";
    delete candles;
}

// A tick or Auto/Manual change through the shell's settings route (the one the
// settings model's controls call: UnifiedGridRenderer::setHeatmapChartSettings, the
// layer, its tickChanged, ViewCommands) keeps the stored price bounds and the limits, and
// the drawn price window stays the stored one across Manual presets, at dpr 1 and 2.
TEST_F(UgrGpu, ATickChangeKeepsTheStoredBoundsAndTheDrawnWindow) {
    noLabels();
    for (const double dpr : {1.0, 2.0}) {
        SCOPED_TRACE(testing::Message() << "dpr " << dpr);
        ASSERT_TRUE(scene->setDevicePixelRatio(dpr, &error)) << error.toStdString();
        emit scene->window()->screenChanged(scene->window()->screen());
        auto settings = brightSettings();
        settings.showLabels = false;
        ugr->setHeatmapChartSettings(settings, true);
        const int64_t lo = viewLo + minute / 3;
        ugr->view()->setViewport(lo, lo + 41 * minute + 3 * minute / 10, 99'900, 100'317);
        ASSERT_TRUE(settle()) << error.toStdString();
        const auto *view = ugr->getViewState();
        const double minPrice = view->getMinPrice(), maxPrice = view->getMaxPrice();
        const double minSpan = view->minPriceSpan(), maxSpan = view->maxPriceSpan();
        ASSERT_FALSE(layer().offeredTickUnits().empty());
        const int64_t finest = layer().offeredTickUnits().front();
        struct Step { const char *name; int64_t units; };
        for (const Step step : {Step{"finest preset", finest}, Step{"manual $5", 500},
                                Step{"manual $25", 2500}, Step{"manual $1", 100}}) {
            SCOPED_TRACE(step.name);
            settings.manualTick = step.units;
            ugr->setHeatmapChartSettings(settings, true);
            ASSERT_TRUE(settle()) << error.toStdString();
            EXPECT_EQ(view->getMinPrice(), minPrice) << "the stored bounds stay";
            EXPECT_EQ(view->getMaxPrice(), maxPrice);
            EXPECT_EQ(view->minPriceSpan(), minSpan) << "the limits stay";
            EXPECT_EQ(view->maxPriceSpan(), maxSpan);
            const auto cam = drawn();
            ASSERT_TRUE(cam.valid);
            EXPECT_GE(cam.pxPerPrice() * cam.tick, 1.0 - 1e-9) << "rows of at least one device pixel";
            EXPECT_NEAR(cam.yDev(maxPrice), 0.0, 0.5 + 1e-6) << "the drawn window is the stored one";
            EXPECT_NEAR(cam.yDev(minPrice), double(cam.heightDev), 0.5 + 1e-6);
        }
    }
}

// Wheel clicks at 30% of the height until the rows step 2 -> 3 (one
// click): the price under the cursor (the published mapping's inverse)
// moves by less than a row across the step, and stays within half a device pixel of
// the continuous camera.
TEST_F(UgrGpu, TheCursorPriceStaysWithinARowAcrossAnIntegerStep) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    const double tick = layer().tickPrice();
    ASSERT_GT(tick, 0);
    ASSERT_TRUE(setRows(2.3)); // anchored at the centre: the cursor below is a new position
    ASSERT_EQ(drawn().rowPx, 2);
    const double y = 0.3 * 320;
    const auto *view = ugr->getViewState();
    auto continuous = [&] { return view->getMaxPrice() - y / 320 * priceSpan(); };
    double before = 0, after = 0;
    bool stepped = false;
    for (int i = 0; i < 10 && !stepped; ++i) {
        // What is drawn under the cursor before this wheel event stays under it (every
        // event, the first at the new position included), within half a device pixel.
        const auto mapping = ugr->currentTimeAxisMapping();
        const double under = mapping.screenYToPrice(y);
        notch(1, {320, y});
        ASSERT_TRUE(settle()) << error.toStdString();
        const auto cam = drawn();
        const auto now = ugr->currentTimeAxisMapping();
        EXPECT_LE(std::abs(now.priceToScreenY(under) - y), 0.5 / cam.dpr + 1e-6) << "wheel " << i;
        EXPECT_LE(std::abs(now.screenYToPrice(y) - continuous()), 0.5 * tick / cam.rowPx + 1e-9) << "wheel " << i;
        if (cam.rowPx == 3) {
            before = under;
            after = now.screenYToPrice(y);
            stepped = true;
        }
    }
    ASSERT_TRUE(stepped);
    EXPECT_LT(std::abs(after - before), tick) << "the price under the cursor jumped across the step";
}

// Every zoom keeps the content drawn under
// the cursor within half a device pixel of it: the first wheel click at a new cursor
// position, later ones elsewhere, the time and price axis drags (continuous, then the
// nearest rung), starting at fractional pixels per cell (the stored bounds differ from
// the drawn ones, so zooming about the stored point would translate the picture).
TEST_F(UgrGpu, ZoomKeepsTheDrawnContentUnderTheCursor) {
    noLabels();
    const int64_t lo = viewLo + minute / 3;
    ugr->view()->setViewport(lo, lo + 41 * minute + 3 * minute / 10, 99'900, 100'317);
    ASSERT_TRUE(settle()) << error.toStdString();
    enum Kind { Wheel, TimeAxis, PriceAxis };
    struct Event { Kind kind; double delta, x, y; };
    const Event events[] = {{Wheel, 1, 200, 100},  {Wheel, 1, 200, 100},  {Wheel, -1, 500, 250},
                            {TimeAxis, 60, 100, 0}, {PriceAxis, -60, 0, 280}, {Wheel, 2, 90, 40},
                            {TimeAxis, -90, 610, 0}, {PriceAxis, 80, 0, 30},  {Wheel, -2, 333, 177}};
    int i = 0;
    for (const auto &e : events) {
        SCOPED_TRACE(testing::Message() << "event " << i++);
        const auto before = ugr->currentTimeAxisMapping();
        const double y = e.kind == TimeAxis ? 160 : e.y, x = e.kind == PriceAxis ? 320 : e.x;
        const double t = before.screenXToTime(x), p = before.screenYToPrice(y);
        if (e.kind == Wheel) {
            notch(int(e.delta), {e.x, e.y});
        } else {
            for (int step = 0; step < 3; ++step) { // a drag: three moves, then the release
                if (e.kind == TimeAxis) ugr->view()->zoomTimeDrag(e.delta, e.x);
                else ugr->view()->zoomPriceDrag(e.delta, e.y);
                ASSERT_TRUE(frames(1)) << error.toStdString();
            }
            ugr->view()->endZoomGesture();
        }
        ASSERT_TRUE(settle()) << error.toStdString();
        const auto after = ugr->currentTimeAxisMapping();
        const double half = 0.5 / drawn().dpr + 1e-6;
        if (e.kind != PriceAxis) EXPECT_LE(std::abs(after.timeToScreenX(t) - x), half) << "time under the cursor";
        if (e.kind != TimeAxis) EXPECT_LE(std::abs(after.priceToScreenY(p) - y), half) << "price under the cursor";
        EXPECT_FALSE(drawn().free) << "landed on a rung";
    }
}

// A timeframe switch at fractional pixels per column keeps the Now column
// where it is drawn (within half a device pixel), not where the stored bounds put it.
TEST_F(UgrGpu, TimeframeSwitchKeepsTheDrawnNowColumn) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(pump(10'000, [&] { return layer().liveAnchorMs() > 0; })) << "the recording's availability";
    const int64_t anchor = layer().liveAnchorMs();
    ASSERT_EQ(anchor, epoch + 4 * kHourMs);
    const int64_t start = anchor - minute / 2 - 29 * minute - minute / 7; // Now ~70% across
    ugr->view()->setViewport(start, start + 41 * minute + 3 * minute / 10, 99'900, 100'317);
    ASSERT_FALSE(ugr->view()->autoScrollEnabled());
    ASSERT_TRUE(frames(3)) << error.toStdString();
    auto nowCentre = [&](int64_t tf) { return double((anchor + tf - 1) / tf * tf) - double(tf) / 2; };
    double x = ugr->currentTimeAxisMapping().timeToScreenX(nowCentre(minute));
    ASSERT_GT(x, 0.6 * 640);
    ASSERT_LT(x, 0.8 * 640);
    for (const int64_t tf : {5 * minute, 15 * minute, minute}) {
        ugr->view()->setTimeframe(int(tf));
        ASSERT_TRUE(frames(2)) << error.toStdString();
        const double now = ugr->currentTimeAxisMapping().timeToScreenX(nowCentre(tf));
        EXPECT_LE(std::abs(now - x), 0.5 / drawn().dpr + 1e-6) << "Now column at tf " << tf;
        x = now;
    }
}

// Following live, a timeframe switch at fractional pixels per
// column keeps the Now column where it is drawn (the view stays anchored at its end,
// the live edge one padding inside; the padding scales with the span).
TEST_F(UgrGpu, TimeframeSwitchWhileFollowingLiveKeepsTheDrawnNowColumn) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(pump(10'000, [&] { return layer().liveAnchorMs() > 0; })) << "the recording's availability";
    const int64_t anchor = layer().liveAnchorMs();
    const int64_t span = int64_t(std::llround(640.0 / 2.4 * double(minute))); // 2.4 px columns, drawn at 2
    ugr->view()->setViewport(anchor - span, anchor, 99'900, 100'300);
    ugr->view()->enableAutoScroll(true);
    ASSERT_TRUE(frames(3)) << error.toStdString();
    ASSERT_TRUE(ugr->view()->autoScrollEnabled());
    ASSERT_EQ(drawn().colPx, 2);
    auto nowCentre = [&](int64_t tf) { return double((anchor + tf - 1) / tf * tf) - double(tf) / 2; };
    double x = ugr->currentTimeAxisMapping().timeToScreenX(nowCentre(minute));
    ASSERT_GT(x, 0.5 * 640);
    ASSERT_LT(x, 640);
    for (const int64_t tf : {5 * minute, 15 * minute, minute}) {
        ugr->view()->setTimeframe(int(tf));
        ASSERT_TRUE(frames(2)) << error.toStdString();
        EXPECT_TRUE(ugr->view()->autoScrollEnabled()) << "still following live";
        const double now = ugr->currentTimeAxisMapping().timeToScreenX(nowCentre(tf));
        EXPECT_LE(std::abs(now - x), 0.5 / drawn().dpr + 1e-6) << "Now column at tf " << tf;
        x = now;
    }
}

// With the auto price scale on and no candle fit, a wheel zoom
// (time only) leaves the price window and the drawn rows exactly where they were, at a
// fractional price span (the drawn price under the cursor differs from the stored one).
TEST_F(UgrGpu, AutoScaleWheelWithoutAFitKeepsThePrice) {
    noLabels();
    const int64_t lo = viewLo + minute / 3;
    ugr->view()->setViewport(lo, lo + 41 * minute + 3 * minute / 10, 99'900, 100'317);
    ASSERT_TRUE(settle()) << error.toStdString();
    auto *view = ugr->getViewState();
    view->setAutoPriceScale(true); // no candle buffer: autoPriceFit has nothing to fit
    ASSERT_TRUE(ugr->view()->autoPriceScale());
    ASSERT_TRUE(frames(2)) << error.toStdString();
    const double p0 = view->getMinPrice(), p1 = view->getMaxPrice();
    const auto before = drawn();
    for (const auto &[clicks, y] : {std::pair{1, 60.0}, {-1, 250.0}, {2, 20.0}}) {
        notch(clicks, {320, y});
        ASSERT_TRUE(settle()) << error.toStdString();
        EXPECT_EQ(view->getMinPrice(), p0) << "wheel at y=" << y << ": time only, the price stays";
        EXPECT_EQ(view->getMaxPrice(), p1);
        EXPECT_EQ(drawn().topRowIndex, before.topRowIndex) << "the drawn rows did not move";
        EXPECT_EQ(drawn().rowPx, before.rowPx);
    }
}

// A tick proposal queued by a frame is dropped when the tick
// policy changes before the GUI thread commits it (a Manual tick chosen, a timeframe or
// symbol switch): the stale tick is never drawn.
TEST_F(UgrGpu, AStaleTickProposalIsNeverCommitted) {
    enum Change { None, ManualTick, Timeframe, Symbol };
    for (const Change change : {None, ManualTick, Timeframe, Symbol}) {
        SCOPED_TRACE(testing::Message() << "change " << int(change));
        ugr->setActiveSymbol("BTC-USD");
        ugr->view()->setTimeframe(int(minute));
        noLabels();
        const int64_t lo = viewLo + minute / 3;
        ugr->view()->setViewport(lo, lo + 41 * minute + 3 * minute / 10, 99'900, 100'317);
        ASSERT_TRUE(settle()) << error.toStdString();
        const int64_t t0 = layer().tickUnits();
        auto coarse = brightSettings();
        coarse.showLabels = false;
        coarse.manualTick = 2500; // a coarser Manual preset in the next frame
        ugr->setHeatmapChartSettings(coarse, true);
        ugr->update();
        image = scene->renderFrame(&error); // the frame that proposes; its commit is queued
        ASSERT_FALSE(image.isNull()) << error.toStdString();
        ASSERT_EQ(layer().tickUnits(), t0) << "the proposing frame draws the committed tick";
        if (change == ManualTick) {
            auto manual = coarse;

            manual.manualTick = 500; // $5
            ugr->setHeatmapChartSettings(manual, true);
        } else if (change == Timeframe) {
            ugr->view()->setTimeframe(int(5 * minute));
        } else if (change == Symbol) {
            ugr->setActiveSymbol("TINY-USD");
        }
        QCoreApplication::processEvents(); // the queued commit runs
        if (change == None) {
            EXPECT_NE(layer().tickUnits(), t0) << "control: the proposal commits";
            continue;
        }
        // A symbol switch clears the tick (none until the new symbol's data chooses one).
        EXPECT_EQ(layer().tickUnits(), change == Symbol || change == Timeframe ? 0 : t0) << "the stale proposal is dropped";
        if (change == ManualTick) {
            ASSERT_TRUE(frames(3)) << error.toStdString();
            EXPECT_EQ(layer().tickUnits(), 500) << "the Manual tick is drawn next";
        }
        ugr->setHeatmapChartSettings(brightSettings());
    }
}

// A Manual tick chosen at render time (no viewport change,
// candles and axis models otherwise idle) keeps the drawn
// price window, and every layer follows in the SAME frame: in the first frame that draws
// the new tick, the candle bodies and the price axis labels are at that frame's rows.
TEST_F(UgrGpu, ATickChangeMovesEveryLayerInTheSameFrame) {
    noLabels();
    const int64_t lo = viewLo + minute / 3;
    ugr->view()->setViewport(lo, lo + 41 * minute + 3 * minute / 10, 99'900, 100'317);
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    const double open = 100'050, close = 100'150;
    for (int64_t t = (lo / minute - 2) * minute; t < lo + 44 * minute; t += minute)
        bars.push_back({t, t + minute, open, 100'250, 99'950, close, 1.0, true, 0, false});
    buffer.applyHistory("BTC-USD", 60000, bars);
    auto *candles = new CandlestickOverlayItem(scene->window()->contentItem());
    candles->setSize(ugr->size());
    candles->setMappingProvider(ugr);
    candles->setCandleBuffer(&buffer);
    candles->setSymbol("BTC-USD");
    candles->setTimeframeMs(60000);
    PriceAxisModel priceAxis;
    priceAxis.setTarget(ugr);
    ASSERT_TRUE(settle()) << error.toStdString();
    ASSERT_TRUE(frames(3)) << error.toStdString();
    const auto previousFrame = ugr->currentFrameContext();
    const double tick0 = previousFrame.raster.tick;
    const uint64_t version = ugr->getViewState()->getViewportVersion();
    auto settings = brightSettings();
    settings.showLabels = false;
    settings.manualTick = 2500; // a coarser Manual preset, with no viewport change
    ugr->setHeatmapChartSettings(settings, true);
    const QRgb body = QColor("#2EBD85").rgb();
    bool seen = false;
    std::vector<AxisModel::TickSnapshot> ticks;
    for (int i = 0; i < 10 && !seen; ++i) {
        ASSERT_TRUE(frames(1)) << error.toStdString();
        const auto cam = drawn();
        if (cam.tick == tick0) continue;
        seen = true; // the first frame that draws the new tick
        EXPECT_EQ(ugr->getViewState()->getViewportVersion(), version) << "a tick-only change";
        const auto frame = ugr->currentFrameContext();
        const int64_t bucket = (lo / minute + 20) * minute;
        const auto expected = bodyForFrame(frame, bucket, open, close);
        // The stored span is no whole-row view of either tick: the price axis rests free
        // on the stored window, so the tick change does not move the picture.
        EXPECT_TRUE(cam.free);
        EXPECT_NEAR(cam.drawnMaxPrice, ugr->getViewState()->getMaxPrice(), 1e-6);
        EXPECT_NEAR(cam.drawnMinPrice, ugr->getViewState()->getMinPrice(), 1e-6);
        EXPECT_NEAR(cam.pxPerPrice(), previousFrame.raster.pxPerPrice(), 1e-9);
        // Inside the body, beside the wick, in physical image coordinates.
        const int x = int(std::floor((expected.x.lo + (expected.x.hi - expected.x.lo) * 0.25) * frame.surfaceDpr));
        int top = -1, bottom = -1;
        for (int y = 0; y < image.height(); ++y)
            if (image.pixel(x, y) == body) {
                if (top < 0) top = y;
                bottom = y;
            }
        expectBodyRows(top, bottom + 1, expected, frame.surfaceDpr);
        priceAxis.copyTicks(ticks);
        ASSERT_FALSE(ticks.empty());
        for (const auto &t : ticks)
            EXPECT_DOUBLE_EQ(t.position, cam.yDev(t.value) / cam.dpr) << "price label " << t.value << " at this frame's rows";
    }
    EXPECT_TRUE(seen) << "the tick changed";
    delete candles;
}

class CandleTickFrameProvider : public UnifiedGridRenderer {
public:
    MappingFrameContext frame;
    MappingFrameContext currentFrameContext() const override { return frame; }
};
class CandleTickGeometryItem : public CandlestickOverlayItem {
public:
    explicit CandleTickGeometryItem(bool volumeOnly = false) : CandlestickOverlayItem(nullptr, volumeOnly) {}
    using CandlestickOverlayItem::updatePaintNode;
};

TEST(UgrCandleCpu, LiveQuietCandlesRenderExactlyTheAggregatorOutput) {
    constexpr int64_t start = 1'796'083'200'000;
    for (const int64_t tf : {1000, 60'000}) {
        SCOPED_TRACE(tf);
        CandleTickFrameProvider provider;
        CandleSeriesBuffer buffer;
        TimeframeAggregator server({tf});
        int64_t seq = 0;
        const auto deliver = [&](const QString& symbol, int64_t timeframe, const OHLCVBar& bar) {
            if (timeframe != tf) return;
            buffer.applyUpdate(symbol, tf, {bar.timestamp_ms, bar.timestamp_ms + tf,
                bar.open, bar.high, bar.low, bar.close, bar.volume}, ++seq, bar.is_closed);
        };
        QObject::connect(&server, &TimeframeAggregator::barUpdated, &buffer, deliver);
        QObject::connect(&server, &TimeframeAggregator::barClosed, &buffer, deliver);
        server.onTrade({std::chrono::system_clock::time_point(std::chrono::milliseconds(start + 100)),
            "BTC-USD", "first", AggressorSide::Buy, 100, 1});
        server.onTrade({std::chrono::system_clock::time_point(std::chrono::milliseconds(start + 200)),
            "BTC-USD", "last", AggressorSide::Buy, 102, 1});
        int64_t now = start + 2 * tf;
        server.advance("BTC-USD", now);
        ASSERT_EQ(server.getHistory("BTC-USD", tf).size(), 2u);
        const auto forming = server.formingBar("BTC-USD", tf);
        ASSERT_TRUE(forming);
        EXPECT_EQ(forming->timestamp_ms, now);
        EXPECT_DOUBLE_EQ(forming->close, 102);
        EXPECT_DOUBLE_EQ(forming->volume, 0);

        CandleTickGeometryItem candles;
        candles.setSize({640, 320}); candles.setSymbol("BTC-USD"); candles.setTimeframeMs(tf);
        candles.setCandleBuffer(&buffer); candles.setMappingProvider(&provider);
        GridViewState view; view.setViewport(start, start + 8 * tf, 90, 110);
        struct Tick : chart::ITickAuthority {
            void chooseTickForView(const heatmap::gpu::ViewWindow&) override {}
            double tickPrice() const override { return 1; }
            void noteRaster(int, int, double) override {}
        } tick;
        chart::FrameProducer producer;
        chart::PublishedFrame published;
        std::unique_ptr<QSGNode> root;
        const auto paint = [&] {
            chart::FrameInputs inputs;
            inputs.context = FrameContextBuilder::build({0, 0, 640, 320}, 1, tf, [&] { return now; }, &view, {});
            inputs.timeframeMs = tf;
            inputs.camera.raster = {start, start + 8 * tf, 90, 110, {}, double(tf), 1, 640, 320, 1};
            producer.produce(inputs, tick, published);
            provider.frame = published.current();
            root.reset(candles.updatePaintNode(root.release(), nullptr));
            return static_cast<QSGGeometryNode*>(root->childAtIndex(1))->geometry();
        };
        ASSERT_EQ(paint()->vertexCount(), 3 * 6) << "one traded, one closed quiet, one forming quiet bar";
        // Wall time may run ahead of delivered journal watermarks. A fresh geometry
        // rebuild must still stop at the last received bar, even with open live coverage.
        now += 3 * tf + tf / 2;
        candles.setWickWidth(2);
        EXPECT_EQ(paint()->vertexCount(), 3 * 6) << "the client clock cannot manufacture server bars";
        server.advance("BTC-USD", now);
        const auto history = server.getHistory("BTC-USD", tf);
        ASSERT_EQ(history.size(), 5u);
        auto* bodies = paint();
        ASSERT_EQ(bodies->vertexCount(), (history.size() + 1) * 6);
        const auto* vertices = bodies->vertexDataAsColoredPoint2D();
        for (int i = 1; i <= 5; ++i) {
            const auto expected = bodyForFrame(provider.frame, start + i * tf, 102, 102);
            EXPECT_FLOAT_EQ(vertices[i * 6].x, expected.x.lo);
            EXPECT_FLOAT_EQ(vertices[i * 6 + 2].x, expected.x.hi);
            EXPECT_FLOAT_EQ(vertices[i * 6].y, expected.y.lo);
            EXPECT_FLOAT_EQ(vertices[i * 6 + 1].y, expected.y.hi);
        }
    }
}

TEST(UgrCandleCpu, FootprintSpineSquareBodiesAndUncoveredFullBodiesMatchSlotGeometry) {
    CandleTickFrameProvider provider;
    auto& frame = provider.frame;
    frame.activeTimeframeMs = 1000; frame.viewportValid = true;
    frame.viewportTimeStart = 1000; frame.viewportTimeEnd = 3000;
    frame.surfaceDpr = 1;
    frame.surfaceBounds = {0, 0, 200, 180};
    frame.raster = chart_raster::computeRaster({1000, 3000, 95, 105, {}, 1000, 1, 200, 180, 1}, {});
    frame.mapping = chart_raster::toMapping(frame.raster);
    provider.layers()->setFootprintEnabled(true);
    provider.layers()->setFootprintCandle("spine");
    auto& coverage = provider.footprintPresentation()->coverage;
    coverage.tick = 1; coverage.timeframeMs = 1000; coverage.barCount = 1;
    coverage.bars[0] = {1000, 2000, 98, 104}; ++coverage.revision;
    CandleSeriesBuffer buffer;
    buffer.applyHistory("BTC-USD", 1000, {{1000, 2000, 99, 103, 98, 102, 1},
                                          {2000, 3000, 102, 103, 98, 99, 1}});
    CandleTickGeometryItem candles;
    candles.setSize({200, 180}); candles.setSymbol("BTC-USD"); candles.setTimeframeMs(1000);
    candles.setCandleBuffer(&buffer); candles.setMappingProvider(&provider); candles.setWickWidth(3);
    std::unique_ptr<QSGNode> root(candles.updatePaintNode(nullptr, nullptr));
    auto* bodies = static_cast<QSGGeometryNode*>(root->childAtIndex(1))->geometry();
    auto* wicks = static_cast<QSGGeometryNode*>(root->childAtIndex(0))->geometry();
    ASSERT_EQ(bodies->vertexCount(), 12); // covered spine body + uncovered full body, one quad each
    ASSERT_EQ(wicks->vertexCount(), 12);
    const auto* b = bodies->vertexDataAsColoredPoint2D();
    const auto* w = wicks->vertexDataAsColoredPoint2D();
    const auto first = bodyForFrame(frame, 1000, 99, 102);
    EXPECT_FLOAT_EQ(b[0].x, 1); EXPECT_FLOAT_EQ(b[2].x, 9);
    EXPECT_FLOAT_EQ(w[0].x, 4); EXPECT_FLOAT_EQ(w[2].x, 7);
    EXPECT_NEAR((w[0].x + w[2].x) / 2, (b[0].x + b[2].x) / 2, .5);
    // Square ends: the spine is one rectangle; no vertex leaves it.
    for (int i = 0; i < 6; ++i) {
        EXPECT_TRUE(b[i].x == 1 || b[i].x == 9) << i;
        EXPECT_TRUE(b[i].y == first.y.lo || b[i].y == first.y.hi) << i;
    }
    EXPECT_FLOAT_EQ(b[0].y, first.y.lo); EXPECT_FLOAT_EQ(b[1].y, first.y.hi);
    const auto second = bodyForFrame(frame, 2000, 102, 99);
    EXPECT_FLOAT_EQ(b[6].x, second.x.lo); EXPECT_FLOAT_EQ(b[8].x, second.x.hi);
    EXPECT_FLOAT_EQ(b[6].y, second.y.lo); EXPECT_FLOAT_EQ(b[7].y, second.y.hi);
    EXPECT_FLOAT_EQ(w[8].x - w[6].x, 3);
    for (int i = 6; i < 12; ++i) EXPECT_GT(b[i].a, 0) << "uncovered bar draws its own full body";
    provider.layers()->setFootprintCandle("full");
    ASSERT_EQ(candles.updatePaintNode(root.get(), nullptr), root.get());
    ASSERT_EQ(bodies->vertexCount(), 12);
    b = bodies->vertexDataAsColoredPoint2D(); w = wicks->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(b[0].x, first.x.lo); EXPECT_FLOAT_EQ(b[2].x, first.x.hi);
    EXPECT_FLOAT_EQ(b[6].x, second.x.lo); EXPECT_FLOAT_EQ(b[8].x, second.x.hi);
    EXPECT_FLOAT_EQ(w[2].x - w[0].x, 3); EXPECT_FLOAT_EQ(w[8].x - w[6].x, 3);
    EXPECT_EQ(wicks->vertexCount(), 12) << "one wick per bar and no outline behind the candle";
    candles.setBodyOpacity(.5);
    ASSERT_EQ(candles.updatePaintNode(root.get(), nullptr), root.get());
    EXPECT_EQ(wicks->vertexCount(), 12) << "no solid backing under translucent candles";
    candles.setBodyOpacity(1);
    candles.setCandleStyle(1);
    ASSERT_EQ(candles.updatePaintNode(root.get(), nullptr), root.get());
    EXPECT_EQ(wicks->vertexCount(), 12) << "hollow candle interior stays open";
    candles.setMappingProvider(nullptr);
}

TEST(UgrCandleCpu, EquityGeometryCentresOnActualEnd) {
    constexpr int64_t hour = 3600000, day = 24 * hour;
    for (auto [tf, duration] : {std::pair{4 * hour, 5 * hour / 2}, std::pair{30 * day, 28 * day}}) {
        CandleTickFrameProvider provider;
        auto& frame = provider.frame;
        const int64_t start = 1700000000000LL;
        frame.activeTimeframeMs = tf;
        frame.viewportValid = true;
        frame.viewportTimeStart = start - tf;
        frame.viewportTimeEnd = start + 3 * tf;
        frame.surfaceDpr = 1;
        frame.surfaceBounds = {0, 0, 400, 180};
        frame.raster = chart_raster::computeRaster({start - tf, start + 3 * tf, 95, 105, {},
                                                     double(tf), 1, 400, 180, 1}, {});
        frame.mapping = chart_raster::toMapping(frame.raster);
        CandleSeriesBuffer buffer;
        buffer.replaceObserved("EQ:AAPL", tf, {{start, start + duration, 99, 103, 98, 102, 1}});
        CandleTickGeometryItem candles;
        candles.setSize({400, 180});
        candles.setSymbol("EQ:AAPL");
        candles.setTimeframeMs(tf);
        candles.setCandleBuffer(&buffer);
        candles.setMappingProvider(&provider);
        std::unique_ptr<QSGNode> root(candles.updatePaintNode(nullptr, nullptr));
        auto* bodies = static_cast<QSGGeometryNode*>(root->childAtIndex(1))->geometry();
        ASSERT_EQ(bodies->vertexCount(), 6);
        const auto* vertices = bodies->vertexDataAsColoredPoint2D();
        EXPECT_NEAR((vertices[0].x + vertices[2].x) / 2,
                    frame.mapping.timeToScreenX(start + duration / 2), 1.0);
    }
}

// Times from the Dec 21, 2026 extended-hours schedule. Prices and sizes
// are synthetic. Both premarket bars are valid despite reported zero volume.
TEST(UgrCandleCpu, FourHourEquitySegmentsPreserveClockTimeAndLeaveClosuresEmpty) {
    constexpr int64_t half = 1'800'000, tf = 8 * half, start = 1'797'843'600'000;
    constexpr int stops[] = {0, 8, 11, 19, 24, 32}; // 04:00, 08:00, 09:30, 13:30, 16:00, 20:00 ET
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int i = 0; i < 5; ++i)
        bars.push_back({start + half * stops[i], start + half * stops[i + 1], 101, 103, 98, 99,
                        i == 2 || i == 3 ? 1000.0 : 0.0});
    buffer.replaceObserved("EQ:AAPL", tf, bars);
    for (double dpr : {1., 1.5, 2.}) {
        for (int width : {8, 24, 80, 160}) {
            SCOPED_TRACE(::testing::Message() << "width=" << width << " dpr=" << dpr);
            CandleTickFrameProvider provider;
            auto& f = provider.frame;
            f.activeTimeframeMs = tf;
            f.viewportValid = true;
            f.viewportTimeStart = start;
            f.viewportTimeEnd = start + 6 * tf;
            f.surfaceDpr = dpr;
            f.surfaceBounds = {0, 0, double(width * 6), 180};
            f.raster = chart_raster::computeRaster({start, start + 6 * tf, 95, 105, {},
                                                     double(tf), 1, double(width * 6), 180, dpr}, {});
            f.mapping = chart_raster::toMapping(f.raster);
            CandleTickGeometryItem candles;
            candles.setSize(f.surfaceBounds.size());
            candles.setSymbol("EQ:AAPL");
            candles.setTimeframeMs(tf);
            candles.setCandleBuffer(&buffer);
            candles.setMappingProvider(&provider);
            std::unique_ptr<QSGNode> root(candles.updatePaintNode(nullptr, nullptr));
            auto* geom = static_cast<QSGGeometryNode*>(root->childAtIndex(1))->geometry();
            ASSERT_EQ(geom->vertexCount(), 30);
            const auto* v = geom->vertexDataAsColoredPoint2D();
            for (int i = 0; i < 5; ++i) {
                const auto left = f.mapping.timeToScreenX(bars[i].timeStartMs);
                const auto right = f.mapping.timeToScreenX(bars[i].timeEndMs);
                EXPECT_NEAR((v[6*i].x + v[6*i+2].x) * .5, (left + right) * .5, 1/dpr + 1e-4);
                EXPECT_GE(v[6*i].x, left - .51/dpr);
                EXPECT_LE(v[6*i+2].x, right + .51/dpr);
                if (i) EXPECT_LE(v[6*i-4].x, v[6*i].x);
            }
            if (width == 80 && dpr == 1) {
                EXPECT_FLOAT_EQ(v[2].x - v[0].x, 68);
                EXPECT_FLOAT_EQ(v[8].x - v[6].x, 26);
                EXPECT_FLOAT_EQ(v[14].x - v[12].x, 68);
            }
            candles.setMappingProvider(nullptr);
        }
    }
}

TEST(UgrCandleCpu, NonPositiveIntervalsClearExistingGeometry) {
    CandleTickFrameProvider provider;
    CandleTickGeometryItem candles;
    CandleSeriesBuffer buffer;
    constexpr qint64 bucket = 1'200'000;
    const CandleSeriesBuffer::CandleBar bar{bucket, bucket + 1000, 100, 110, 90, 105, 1, true, 0, false};
    // Two received bars give the line style a segment.
    auto next = bar; next.timeStartMs += 1000; next.timeEndMs += 1000;
    buffer.applyHistory("BTC-USD", 1000, {bar, next});
    candles.setSize({640, 320});
    candles.setMappingProvider(&provider);
    candles.setCandleBuffer(&buffer);
    candles.setSymbol("BTC-USD");
    chart_raster::RasterInputs in;
    in.timeStart = bucket; in.timeEnd = bucket + 10'000;
    in.minPrice = 80; in.maxPrice = 120;
    in.tfMs = 1000; in.tick = 1;
    in.itemWidthLogical = 640; in.itemHeightLogical = 320; in.dpr = 1;
    provider.frame.raster = chart_raster::computeRaster(in, {});
    provider.frame.mapping = chart_raster::toMapping(provider.frame.raster);
    provider.frame.viewportValid = true;
    provider.frame.viewportTimeStart = in.timeStart;
    provider.frame.viewportTimeEnd = in.timeEnd;
    provider.frame.activeTimeframeMs = 1000;
    const auto vertices = [](QSGNode* root) {
        int count = 0;
        for (auto* child = root->firstChild(); child; child = child->nextSibling())
            count += static_cast<QSGGeometryNode*>(child)->geometry()->vertexCount();
        return count;
    };
    QSGNode* root = nullptr;
    for (int style : {0, 1, 2}) {
        candles.setCandleStyle(style);
        for (int tfMs : {0, -1000}) {
            candles.setTimeframeMs(1000);
            provider.frame.activeTimeframeMs = 1000;
            root = candles.updatePaintNode(root, nullptr);
            EXPECT_GT(vertices(root), 0);
            candles.setTimeframeMs(tfMs);
            provider.frame.activeTimeframeMs = tfMs;
            root = candles.updatePaintNode(root, nullptr);
            EXPECT_EQ(vertices(root), 0) << "style=" << style << " tfMs=" << tfMs;
        }
        candles.setTimeframeMs(1000);
        provider.frame.activeTimeframeMs = 1000;
        root = candles.updatePaintNode(root, nullptr);
        EXPECT_GT(vertices(root), 0);
    }
    delete root;
}

// 100 ms draws only traded buckets and synthesizes no quiet bars; whole seconds keep
// the received trade-free buckets and covered interior carry bars.
TEST(UgrCandleCpu, HundredMsDrawsOnlyTradedBucketsWholeSecondsKeepCarryBars) {
    constexpr qint64 bucket = 1'200'000;
    const auto counts = [](QSGNode* root) {
        auto* wicks = static_cast<QSGGeometryNode*>(root->firstChild());
        auto* bodies = static_cast<QSGGeometryNode*>(root->firstChild()->nextSibling());
        return std::pair{wicks->geometry()->vertexCount() / 6, bodies->geometry()->vertexCount() / 6};
    };
    for (const qint64 tf : {qint64(100), qint64(1000)}) {
        CandleTickFrameProvider provider;
        CandleTickGeometryItem candles;
        CandleSeriesBuffer buffer;
        // Slots 0..8 with gaps at 4 and 7: three traded bars (0, 3, 8), four volume-0 bars.
        std::vector<CandleSeriesBuffer::CandleBar> bars;
        const std::pair<int, double> layout[] = {{0, 2}, {1, 0}, {2, 0}, {3, 5}, {5, 0}, {6, 0}, {8, 1}};
        double close = 100;
        for (const auto& [slot, volume] : layout) {
            const qint64 start = bucket + slot * tf;
            const double open = close;
            if (volume > 0) close += 4;
            bars.push_back({start, start + tf, open, std::max(open, close) + (volume > 0 ? 2 : 0),
                            std::min(open, close) - (volume > 0 ? 2 : 0), close, volume, true, 0, false});
        }
        // The page covers slot 9 too, but no received bar follows that empty bucket.
        buffer.applyHistory("BTC-USD", tf, bars, bucket, bucket + 10 * tf);
        candles.setSize({640, 320});
        candles.setMappingProvider(&provider);
        candles.setCandleBuffer(&buffer);
        candles.setSymbol("BTC-USD");
        candles.setTimeframeMs(int(tf));
        chart_raster::RasterInputs in;
        in.timeStart = bucket; in.timeEnd = bucket + 20 * tf;
        in.minPrice = 80; in.maxPrice = 130;
        in.tfMs = tf; in.tick = 1;
        in.itemWidthLogical = 640; in.itemHeightLogical = 320; in.dpr = 1;
        provider.frame.raster = chart_raster::computeRaster(in, {});
        provider.frame.mapping = chart_raster::toMapping(provider.frame.raster);
        provider.frame.viewportValid = true;
        provider.frame.viewportTimeStart = in.timeStart;
        provider.frame.viewportTimeEnd = in.timeEnd;
        provider.frame.activeTimeframeMs = tf;
        QSGNode* root = candles.updatePaintNode(nullptr, nullptr);
        const auto [wicks, bodies] = counts(root);
        if (tf == 100) {
            EXPECT_EQ(wicks, 3) << "100 ms draws only the traded buckets";
            EXPECT_EQ(bodies, 3);
        } else {
            // 7 buffered bars + interior gap slots 4 and 7; nothing after the last bar.
            EXPECT_EQ(wicks, 9) << "whole seconds keep trade-free and synthesized carry bars";
            EXPECT_EQ(bodies, 9);
        }
        delete root;
    }
}

// A bucket without a bar draws as a flat carry bar only where history or the
// stream covered it: a span that was never fetched draws nothing.
TEST(UgrCandleCpu, CarryBarsFillOnlyFetchedBuckets) {
    constexpr qint64 tf = 60'000, t0 = 1'792'000'020'000 / tf * tf;
    const auto bodies = [](QSGNode* root) {
        auto* node = static_cast<QSGGeometryNode*>(root->firstChild()->nextSibling());
        return node->geometry()->vertexCount() / 6;
    };
    CandleTickFrameProvider provider;
    CandleTickGeometryItem candles;
    CandleSeriesBuffer buffer;
    // Two separate pages: nothing proves the 99 buckets between them.
    buffer.applyHistory("BTC-USD", tf, {{t0, t0 + tf, 100, 104, 98, 102, 1, true, 0, false}});
    buffer.applyHistory("BTC-USD", tf, {{t0 + 100 * tf, t0 + 101 * tf, 102, 106, 101, 105, 1, true, 0, false}});
    candles.setSize({1280, 320});
    candles.setMappingProvider(&provider);
    candles.setCandleBuffer(&buffer);
    candles.setSymbol("BTC-USD");
    candles.setTimeframeMs(int(tf));
    chart_raster::RasterInputs in;
    in.timeStart = t0 - 5 * tf; in.timeEnd = t0 + 110 * tf;
    in.minPrice = 90; in.maxPrice = 110;
    in.tfMs = tf; in.tick = 1;
    in.itemWidthLogical = 1280; in.itemHeightLogical = 320; in.dpr = 1;
    provider.frame.raster = chart_raster::computeRaster(in, {});
    provider.frame.mapping = chart_raster::toMapping(provider.frame.raster);
    provider.frame.viewportValid = true;
    provider.frame.viewportTimeStart = in.timeStart;
    provider.frame.viewportTimeEnd = in.timeEnd;
    provider.frame.activeTimeframeMs = tf;
    ASSERT_GE(provider.frame.mapping.gridWidth, 101);
    QSGNode* root = candles.updatePaintNode(nullptr, nullptr);
    EXPECT_EQ(bodies(root), 2) << "an unfetched hole is not a quiet stretch";
    // An empty page that proves the hole had no trades.
    buffer.applyHistory("BTC-USD", tf, {}, t0 + tf, t0 + 100 * tf);
    root = candles.updatePaintNode(root, nullptr);
    EXPECT_EQ(bodies(root), 101) << "99 carry bars between the two real bars";
    delete root;
}

// Line style: no segment crosses a span that was never fetched.
TEST(UgrCandleCpu, LineBreaksAcrossUnfetchedSpans) {
    constexpr qint64 tf = 60'000, t0 = 1'792'000'020'000 / tf * tf;
    const auto segments = [](QSGNode* root) {
        auto* node = static_cast<QSGGeometryNode*>(root->firstChild()->nextSibling());
        return node->geometry()->vertexCount() / 6;
    };
    CandleTickFrameProvider provider;
    CandleTickGeometryItem candles;
    CandleSeriesBuffer buffer;
    buffer.applyHistory("BTC-USD", tf, {{t0, t0 + tf, 100, 104, 98, 102, 1, true, 0, false}});
    buffer.applyHistory("BTC-USD", tf, {{t0 + 100 * tf, t0 + 101 * tf, 102, 106, 101, 105, 1, true, 0, false}});
    candles.setSize({1280, 320});
    candles.setMappingProvider(&provider);
    candles.setCandleBuffer(&buffer);
    candles.setSymbol("BTC-USD");
    candles.setTimeframeMs(int(tf));
    candles.setCandleStyle(2);
    chart_raster::RasterInputs in;
    in.timeStart = t0 - 5 * tf; in.timeEnd = t0 + 110 * tf;
    in.minPrice = 90; in.maxPrice = 110;
    in.tfMs = tf; in.tick = 1;
    in.itemWidthLogical = 1280; in.itemHeightLogical = 320; in.dpr = 1;
    provider.frame.raster = chart_raster::computeRaster(in, {});
    provider.frame.mapping = chart_raster::toMapping(provider.frame.raster);
    provider.frame.viewportValid = true;
    provider.frame.viewportTimeStart = in.timeStart;
    provider.frame.viewportTimeEnd = in.timeEnd;
    provider.frame.activeTimeframeMs = tf;
    QSGNode* root = candles.updatePaintNode(nullptr, nullptr);
    EXPECT_EQ(segments(root), 0) << "two closes 100 buckets apart, nothing fetched between";
    buffer.applyHistory("BTC-USD", tf, {}, t0 + tf, t0 + 100 * tf);
    root = candles.updatePaintNode(root, nullptr);
    EXPECT_EQ(segments(root), 100) << "a quiet span joins through its carry bars";
    delete root;
}

TEST(UgrCandleCpu, ATickChangeBodyOracleRejectsPreviousFrameGeometry) {
    CandleTickFrameProvider provider;
    CandleTickGeometryItem candles;
    CandleSeriesBuffer buffer;
    constexpr qint64 bucket = 1'200'000;
    constexpr double open = 100'050, close = 100'150;
    buffer.applyHistory("BTC-USD", 60000, {{bucket, bucket + minute, open, 100'250, 99'950, close, 1, true, 0, false}});
    candles.setSize({640, 320});
    candles.setMappingProvider(&provider);
    candles.setCandleBuffer(&buffer);
    candles.setSymbol("BTC-USD");
    candles.setTimeframeMs(60000);
    QSGNode* root = nullptr;
    for (double dpr : {1.0, 2.0}) {
        chart_raster::RasterInputs in;
        in.timeStart = bucket - minute + minute / 3;
        in.timeEnd = in.timeStart + 41 * minute + 3 * minute / 10;
        in.maxPrice = 100'317;
        in.minPrice = in.maxPrice - 320 * dpr * 10 / 3; // 3 px rows of $10, 7.5 px of $25 (free)
        in.tfMs = minute;
        in.tick = 10;
        in.itemWidthLogical = 640;
        in.itemHeightLogical = 320;
        in.dpr = dpr;
        const auto previous = chart_raster::computeRaster(in, {});
        ASSERT_FALSE(previous.free);
        in.tick = 25;
        const auto current = chart_raster::computeRaster(in, previous.step());
        const auto frameFor = [&](const chart_raster::RasterCamera& camera) {
            MappingFrameContext frame;
            frame.raster = camera;
            frame.mapping = chart_raster::toMapping(camera);
            frame.surfaceDpr = dpr;
            frame.viewportValid = true;
            frame.viewportTimeStart = in.timeStart;
            frame.viewportTimeEnd = in.timeEnd;
            return frame;
        };
        const auto previousFrame = frameFor(previous), currentFrame = frameFor(current);
        const auto stale = bodyForFrame(previousFrame, bucket, open, close);
        const auto expected = bodyForFrame(currentFrame, bucket, open, close);
        ASSERT_TRUE(expected.y.lo != stale.y.lo || expected.y.hi != stale.y.hi);
        provider.frame = previousFrame;
        root = candles.updatePaintNode(root, nullptr);
        auto* geometry = static_cast<QSGGeometryNode*>(root->lastChild())->geometry();
        ASSERT_EQ(geometry->vertexCount(), 6);
        const auto* v = geometry->vertexDataAsColoredPoint2D();
        expectBodyRows(std::lround(v[0].y * dpr), std::lround(v[1].y * dpr), stale, dpr);
        // Tick-only publication: generation, viewport and item size stay fixed.
        provider.frame = currentFrame;
        root = candles.updatePaintNode(root, nullptr);
        geometry = static_cast<QSGGeometryNode*>(root->lastChild())->geometry();
        ASSERT_EQ(geometry->vertexCount(), 6);
        v = geometry->vertexDataAsColoredPoint2D();
        expectBodyRows(std::lround(v[0].y * dpr), std::lround(v[1].y * dpr), expected, dpr);
    }
    delete root;
}

// The price fit covers the candles drawn, not only those in the stored
// window. At 2.4 continuous px per column (drawn at 2) a centred 266.7-column window
// draws 320 columns: an outlier candle 150 minutes left of the centre is drawn but lies
// outside the stored window.
TEST_F(UgrGpu, PriceFitCoversCandlesDrawnOutsideTheStoredWindow) {
    noLabels();
    const int64_t centre = viewLo + 20 * minute;
    const int64_t span = int64_t(std::llround(640.0 / 2.4 * double(minute)));
    ugr->view()->setViewport(centre - span / 2, centre - span / 2 + span, 99'900, 100'300);
    ASSERT_TRUE(frames(2)) << error.toStdString();
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    const int64_t outlier = centre - 150 * minute;
    for (int64_t t = centre - 170 * minute; t < centre + 170 * minute; t += minute)
        bars.push_back(t == outlier ? CandleSeriesBuffer::CandleBar{t, t + minute, 100'000, 101'500, 99'000, 100'050, 1.0, true, 0, false}
                                    : CandleSeriesBuffer::CandleBar{t, t + minute, 100'000, 100'100, 100'000, 100'050, 1.0, true, 0, false});
    buffer.applyHistory("BTC-USD", 60000, bars);
    ugr->setCandleBuffer(&buffer);
    const auto *view = ugr->getViewState();
    const auto cam = ugr->rasterCameraNow(false);
    ASSERT_EQ(cam.colPx, 2);
    ASSERT_LT(cam.drawnStartMs, double(outlier)) << "the outlier is drawn";
    ASSERT_GE(view->getVisibleTimeStart(), outlier + minute) << "and outside the stored window";
    ASSERT_TRUE(ugr->view()->fitPriceToData());
    EXPECT_LE(view->getMinPrice(), 99'000) << "the drawn outlier's low is in the fit";
    EXPECT_GE(view->getMaxPrice(), 101'500) << "and its high";
    // The auto price scale's refit on a time change uses the drawn window too (a 1 ms
    // shift: the stored window still excludes the outlier, the drawn one has it).
    ugr->getViewState()->setViewport(view->getVisibleTimeStart() + 1, view->getVisibleTimeEnd() + 1, 99'990,
                                     100'010);
    ASSERT_TRUE(ugr->view()->autoPriceScale());
    ASSERT_GE(view->getVisibleTimeStart(), outlier + minute);
    ASSERT_LT(ugr->rasterCameraNow(false).drawnStartMs, double(outlier));
    EXPECT_LE(view->getMinPrice(), 99'000);
    EXPECT_GE(view->getMaxPrice(), 101'500);
    ugr->setCandleBuffer(nullptr);
}

// A direct (API) viewport of 1 ms draws at least one ms per device pixel
// (C <= tf), so every whole-pixel drag commits exactly: the release keeps the dragged
// columns.
TEST_F(UgrGpu, AHighZoomReleaseKeepsTheDrawnColumns) {
    noLabels();
    chart::ViewportRequest request;
    request.startMs = viewLo + 7'777;
    request.endMs = viewLo + 7'778;
    request.priceMin = 99'900;
    request.priceMax = 100'300;
    ASSERT_TRUE(ugr->view()->controller().commands().applyViewportRequest(request).isEmpty());
    ASSERT_TRUE(frames(2)) << error.toStdString();
    auto before = drawn();
    EXPECT_EQ(before.colPx, int(minute)) << "at least one ms per device pixel (C <= tf)";
    for (const double drag : {1.0, -3.0, 0.6, 2.4}) {
        SCOPED_TRACE(testing::Message() << "drag " << drag);
        ugr->view()->beginPanAt(320, 160);
        ugr->view()->updatePanAt(320 + drag, 160);
        ASSERT_TRUE(frames(2)) << error.toStdString();
        const auto during = drawn();
        EXPECT_EQ(before.leftColIndex - during.leftColIndex, std::llround(drag));
        ugr->view()->endPanAt();
        ASSERT_TRUE(frames(2)) << error.toStdString();
        const auto after = drawn();
        EXPECT_EQ(after.leftColIndex, during.leftColIndex) << "the release keeps the dragged columns";
        EXPECT_EQ(after.topRowIndex, during.topRowIndex);
        before = after;
    }
}

// Following live, the committed view advances by 0.3 device px
// worth of time per frame (as followGpuLive moves it): between whole-pixel steps the
// picture is unchanged; at a step it translates by whole pixels; C is constant. On whole
// rows the pictures are byte-identical; on a price axis resting free (fractional rows
// drawn with coverage) they match to within one 8-bit level.
TEST_F(UgrGpu, FollowLiveMovesByWholePixelSteps) {
    noLabels();
    for (const bool free : {false, true}) {
        SCOPED_TRACE(free ? "free rows" : "whole rows");
        ugr->view()->setViewport(viewLo, viewLo + 41 * minute + 3 * minute / 10, 99'900, 100'317); // 15.5 px columns
        ASSERT_TRUE(settle()) << error.toStdString();
        if (!free) ASSERT_TRUE(wholeRows()) << error.toStdString();
        ugr->view()->enableAutoScroll(true);
        ASSERT_TRUE(settle()) << error.toStdString();
        ASSERT_TRUE(ugr->view()->autoScrollEnabled());
        auto *view = ugr->getViewState();
        const auto cam0 = drawn();
        ASSERT_TRUE(cam0.valid);
        ASSERT_EQ(cam0.free, free);
        ASSERT_EQ(cam0.colPx, 15);
        const int64_t step = int64_t(std::llround(0.3 * double(minute) / cam0.colPx));
        const qint64 s0 = view->getVisibleTimeStart(), e0 = view->getVisibleTimeEnd();
        const double p0 = view->getMinPrice(), p1 = view->getMaxPrice();
        const int tolerance = free ? 1 : 0;
        QImage previous = image;
        int64_t m = cam0.leftColIndex;
        int identical = 0, steps = 0;
        for (int i = 1; i <= 40; ++i) {
            view->setViewport(s0 + i * step, e0 + i * step, p0, p1);
            ASSERT_TRUE(frames(1)) << error.toStdString();
            const auto cam = drawn();
            ASSERT_TRUE(view->isAutoScrollEnabled());
            EXPECT_EQ(cam.colPx, cam0.colPx) << "frame " << i;
            EXPECT_EQ(cam.free, free) << "frame " << i;
            const int k = int(cam.leftColIndex - m);
            if (k == 0) {
                EXPECT_LE(shiftedDelta(image, previous, 0, 0), tolerance)
                    << "frame " << i << ": no whole-pixel step, yet the picture changed";
                ++identical;
            } else {
                EXPECT_LE(shiftedDelta(image, previous, -k, 0), tolerance) << "frame " << i << ": not a " << k << " px move";
                ++steps;
            }
            previous = image;
            m = cam.leftColIndex;
        }
        EXPECT_GE(identical, 20);
        EXPECT_GE(steps, 10);
        ugr->view()->enableAutoScroll(false);
    }
}

// A time-only click glide while price rests free, and a horizontal drag committed before
// it lands: the release translates the glide's end (no rebase), so it lands when the
// plain glide does.
TEST_F(UgrGpu, ATimeGlideOverAFreePriceKeepsItsEndAcrossADragCommit) {
    noLabels();
    const int64_t lo = viewLo + minute / 3;
    manualZoomClock();
    struct Landed { qint64 ms = -1; int rebases = 0; bool free = false; };
    auto run = [&](bool drag) {
        Landed out;
        ugr->view()->setViewport(lo, lo + 41 * minute + 3 * minute / 10, 99'900, 100'317);
        if (!settle()) return out;
        out.free = drawn().free;
        const qint64 t0 = clockMs;
        const int rebases = ugr->glideRebasesForTest();
        ugr->view()->zoomTimeClicks(1, 320);
        if (drag) {
            if (!frameAt(t0 + 40)) return out;
            ugr->view()->beginPanAt(320, 160);
            ugr->view()->updatePanAt(340, 160); // 20 px right
            ugr->view()->endPanAt();
        }
        for (qint64 ms = 50; ms <= 400; ms += 10) {
            if (!frameAt(t0 + ms)) return out;
            if (!ugr->timeGliding()) {
                out.ms = ms;
                break;
            }
        }
        out.rebases = ugr->glideRebasesForTest() - rebases;
        EXPECT_FALSE(ugr->priceGliding()) << "a time click over a free price starts no price glide";
        return out;
    };
    const Landed plain = run(false), dragged = run(true);
    ASSERT_TRUE(plain.free && dragged.free) << "price rests free";
    ASSERT_GE(plain.ms, 0) << error.toStdString();
    ASSERT_GE(dragged.ms, 0) << error.toStdString();
    EXPECT_EQ(dragged.rebases, 0) << "the release is a translation, not a retarget";
    EXPECT_EQ(dragged.ms, plain.ms) << "the glide timing is unchanged";
}

// The heatmap draws at its density boundary; the independent camera keeps compressing.
TEST_F(UgrGpu, TheCameraContinuesPastOnePixelHeatmapColumnsTo8192Intervals) {
    noLabels(); gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    auto *view = ugr->getViewState();
    const auto end = view->getVisibleTimeEnd();
    view->setViewport(end - 640 * minute, end, view->getMinPrice(), view->getMaxPrice());
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_EQ(drawn().colPxF, 1);
    EXPECT_FALSE(layer().densitySuspended());
    ASSERT_TRUE(paintRoot(ugr)->firstChild()->firstChild());
    EXPECT_GT(layer().tileStats().residentSources.load(), 0u);
    view->setViewport(end - 642 * minute, end, view->getMinPrice(), view->getMaxPrice());
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_TRUE(layer().densitySuspended());
    EXPECT_FALSE(paintRoot(ugr)->firstChild()->firstChild());
    for (int i = 0; i < 80; ++i) ugr->view()->zoomTimeClicks(-1, 320);
    ASSERT_EQ(timeSpan(), 8192.0 * minute);
    ASSERT_TRUE(settle()) << error.toStdString();
    const auto cam = drawn();
    EXPECT_NEAR(cam.colPxF, 640.0 / 8192, 1e-9);
    EXPECT_NEAR((cam.drawnEndMs - cam.drawnStartMs) / double(minute), 8192.0, 1e-6);
    EXPECT_TRUE(layer().densitySuspended());
    EXPECT_EQ(layer().tileStats().residentBytes.load(), 0u);
}

// Spec rules 6-8 and plan section 2: a timeframe switch keeps the old picture
// until the new one is ready (the controller serial switches; nothing clears the
// heatmap), so the drawn coverage never shrinks.
TEST_F(UgrGpu, TimeframeSwitchNeverShrinksCoverage) {
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    const double before = coverage();
    ASSERT_GT(before, 0.99);
    // Pixels the heatmap colours (not the black background): the image itself
    // never blanks, whatever the node's stats say.
    auto painted = [&] {
        int n = 0;
        for (int y = 2; y < 320; y += 4)
            for (int x = 2; x < 640; x += 4) n += image.pixel(x, y) != qRgb(0, 0, 0);
        return n;
    };
    const int paintedBefore = painted();
    ASSERT_GT(paintedBefore, 1000);
    double worst = 1;
    int frames = 0, fewestPainted = INT_MAX;
    // The switch widens the view five-fold about its end (TimeframeSwitchKeepsTheColumnsOnScreen),
    // so the range that was on screen is what must never lose coverage; the newly revealed
    // range draws the loading hatch (not black) until the 5m spans land.
    const double lo0 = viewLo, hi0 = viewHi;
    ugr->view()->setTimeframe(int(5 * minute));
    ASSERT_TRUE(pump(30'000, [&] { return layer().settled(); }, [&] {
        ++frames;
        worst = std::min(worst, coverage(lo0, hi0));
        fewestPainted = std::min(fewestPainted, painted());
    })) << error.toStdString();
    EXPECT_GE(worst, before - 1e-9) << "a frame of the switch drew less of the view";
    EXPECT_GE(fewestPainted, paintedBefore / 2) << "a frame of the switch blanked the chart";
    EXPECT_EQ(layer().tileStats().drawnTfMs.load(), 5 * minute);
    // 40 of the 200 minutes lie before the recording: nothing there, everything else drawn.
    EXPECT_GT(coverage(), 0.79);
    // And back to 1m (recent-tf): the view returns to the original 40 minutes.
    worst = 1;
    ugr->view()->setTimeframe(int(minute));
    ASSERT_TRUE(pump(30'000, [&] { return layer().settled(); }, [&] { worst = std::min(worst, coverage(lo0, hi0)); }))
        << error.toStdString();
    EXPECT_GE(worst, before - 1e-9);
    std::cout << "[ugr] tf switch frames=" << frames << std::endl;
}

// Spec rule 1: a longer timeframe is how to see further back. A timeframe switch keeps
// the columns on screen (the span scales by the timeframe ratio about the view end),
// instead of keeping the time span (four 1h columns, then 1,600 1m columns).
TEST_F(UgrGpu, TimeframeSwitchKeepsTheColumnsOnScreen) {
    gpuOn(); // 40 one-minute columns ending at viewHi, auto-scroll off
    ASSERT_TRUE(settle()) << error.toStdString();
    const auto *view = ugr->getViewState();
    // A switch is one viewport change (INV-003): the new limits never re-clamp the old
    // view as a separate step before the scaled view lands.
    auto switchTf = [&](int64_t tfMs) {
        const uint64_t before = view->getViewportVersion();
        ugr->view()->setTimeframe(int(tfMs));
        return view->getViewportVersion() - before;
    };
    EXPECT_EQ(switchTf(5 * minute), 1u) << "1m -> 5m";
    EXPECT_EQ(view->getVisibleTimeEnd(), viewHi) << "the view end is the anchor";
    EXPECT_EQ(view->getVisibleTimeEnd() - view->getVisibleTimeStart(), 40 * 5 * minute) << "40 columns of 5m";
    EXPECT_EQ(switchTf(minute), 1u) << "5m -> 1m";
    EXPECT_EQ(view->getVisibleTimeEnd(), viewHi);
    EXPECT_EQ(view->getVisibleTimeEnd() - view->getVisibleTimeStart(), 40 * minute) << "40 columns of 1m again";
    // A switch preserves these 300 columns, inside the 640-column density limit.
    ugr->view()->setViewport(viewHi - 300 * minute, viewHi, 99'900, 100'300);
    EXPECT_EQ(switchTf(5 * minute), 1u);
    EXPECT_EQ(view->getVisibleTimeEnd() - view->getVisibleTimeStart(), 300 * 5 * minute);
    EXPECT_EQ(view->getVisibleTimeEnd(), viewHi);
    // Shorter timeframe from a view wider than its column limit: the old span is read
    // before the new limit re-clamps it (72 h of 1h became 30.8 min of 1m), and
    // the limit is not published on its own first (it would clamp 72 h to 320 min).
    ugr->view()->setTimeframe(int(60 * minute));
    ugr->view()->setViewport(viewHi - 72 * kHourMs, viewHi, 99'900, 100'300);
    ASSERT_EQ(view->getVisibleTimeEnd() - view->getVisibleTimeStart(), 72 * kHourMs);
    EXPECT_EQ(switchTf(minute), 1u) << "72 h at 1h -> 1m";
    EXPECT_EQ(view->getVisibleTimeEnd() - view->getVisibleTimeStart(), 72 * minute) << "72 columns of 1m";
    EXPECT_EQ(view->getVisibleTimeEnd(), viewHi);
    ASSERT_TRUE(pump(30'000, [&] { return layer().settled(); }, [] {})) << error.toStdString();
}

// Follow-live: the switch lands on the live edge with the new span, still in one
// viewport change (no separate re-anchor after the scaled view).
TEST_F(UgrGpu, TimeframeSwitchUnderFollowLiveIsOneViewportChange) {
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    ugr->view()->enableAutoScroll(true);
    const auto *view = ugr->getViewState();
    const int64_t anchor = layer().liveAnchorMs();
    ASSERT_GT(anchor, 0);
    const uint64_t before = view->getViewportVersion();
    ugr->view()->setTimeframe(int(5 * minute));
    EXPECT_EQ(view->getViewportVersion() - before, 1u);
    const int64_t span = view->getVisibleTimeEnd() - view->getVisibleTimeStart();
    EXPECT_EQ(span, 40 * 5 * minute);
    const int64_t tf = 5 * minute;
    const int64_t liveEnd = (anchor + tf - 1) / tf * tf;
    // The padding follows the new span, kept to the pixel the Now column was drawn at
    // (smooth zoom A2: within one drawn pixel of time of the nominal padding).
    const int64_t nominal = liveEnd + std::max<int64_t>(tf, int64_t(double(span) * 0.08));
    EXPECT_LE(std::abs(view->getVisibleTimeEnd() - nominal), tf / ugr->restCameraNow(false).colPx);
    ASSERT_TRUE(pump(30'000, [&] { return layer().settled(); }, [] {})) << error.toStdString();
}

// FM-104 on the main chart: the chart moves to a new scene (a new QRhi); the node
// reports the loss, the controller rebuilds the released images, it settles again.
TEST_F(UgrGpu, ComesBackAfterTheQRhiIsRecreated) {
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    const uint64_t uploads = layer().tileStats().sourcesUploaded.load();
    ugr->setParentItem(nullptr);
    ugr->setParent(nullptr); // the old content item must not delete it with its window
    ASSERT_FALSE(scene->renderFrame(&error).isNull());
    scene = std::make_unique<lab::OffscreenQuick>();
    ASSERT_TRUE(scene->create(QSize(640, 320), &error)) << error.toStdString();
    ugr->setParentItem(scene->window()->contentItem());
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_GT(layer().tileStats().sourcesUploaded.load(), uploads) << "released images came back and were uploaded";
    EXPECT_EQ(layer().tileStats().errors.load(), 0u);
}

// Overlays keep their QSGNode hosting on the gpu root after the gated tile node (so on
// top of it), and the gate blocks the tile node while the heatmap layer is off.
TEST_F(UgrGpu, HeatmapOffGatesTheTileNodeUnderTheOverlays) {
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    ugr->layers()->setHeatmapEnabled(false);
    ASSERT_TRUE(frames(5)) << error.toStdString();
    QSGNode *root = paintRoot(ugr);
    ASSERT_TRUE(root && root->firstChild());
    EXPECT_EQ(root->firstChild()->type(), QSGNode::OpacityNodeType) << "the tile node is the first (bottom) child";
    EXPECT_EQ(static_cast<QSGOpacityNode *>(root->firstChild())->opacity(), 0.0) << "heatmap layer off: gated";
    EXPECT_GE(root->childCount(), 2) << "overlays follow the tile node";
}

// Inspect actual root children, including containers, without coupling to registry implementation.
template <class Node> bool hasNode(QSGNode* node) {
    if (dynamic_cast<Node*>(node)) return true;
    for (auto* child = node->firstChild(); child; child = child->nextSibling())
        if (hasNode<Node>(child)) return true;
    return false;
}

// The foreground ends with the text and then the crosshair (its price badge covers the axis
// label it lands on).
std::string tradeLayerNodeName(QSGNode* node, QSGNode* foreground) {
    if (node == foreground->lastChild()) return "crosshair";
    if (node == foreground->lastChild()->previousSibling()) return "text";
    if (hasNode<profile_render::ProfileNode>(node)) return "profiles";
    if (node->type() == QSGNode::OpacityNodeType) {
        if (node->childCount() == 1 && node->firstChild()->type() == QSGNode::GeometryNodeType)
            return "footprintCells";
        return hasNode<QSGClipNode>(node) ? "ladder" : "unknown";
    }
    return "unknown";
}

std::vector<std::string> tradeLayerOrder(QSGNode* fields, QSGNode* profiles, QSGNode* foreground) {
    std::vector<std::string> order;
    for (auto* plane : {fields, profiles, foreground}) {
        for (auto* node = plane->firstChild(); node; node = node->nextSibling())
            order.push_back(node == fields->firstChild() ? "heatmap" : tradeLayerNodeName(node, foreground));
    }
    return order;
}
const std::vector<std::string> expectedTradeLayers{"heatmap", "footprintCells", "profiles", "ladder", "text", "crosshair"};

TEST_F(UgrGpu, LateEnableKeepsRegistryOrderAndTextLast) {
    gpuOn();
    auto* axis = new PriceAxisModel(ugr);
    axis->setTarget(ugr);
    ASSERT_TRUE(ugr->setProperty("priceAxisSource", QVariant::fromValue<QObject*>(axis)));
    ASSERT_TRUE(settle()) << error.toStdString();
    auto* root = paintRoot(ugr);
    auto* profileItem = ugr->findChild<QQuickItem*>("chartProfiles");
    auto* textItem = ugr->findChild<QQuickItem*>("chartForeground");
    ASSERT_TRUE(profileItem && textItem);
    ASSERT_TRUE(paintRoot(profileItem) && paintRoot(textItem));
    auto* profiles = paintRoot(profileItem)->firstChild();
    auto* foreground = paintRoot(textItem)->firstChild();
    ASSERT_TRUE(root && profiles && foreground);
    ASSERT_TRUE(hasNode<ChartTextNode>(foreground->lastChild()->previousSibling()));
    ugr->layers()->setProfilesEnabled(true); // the market profile's container is lazy
    ASSERT_TRUE(frames(5)) << error.toStdString();
    ugr->layers()->setFootprintEnabled(true);
    ASSERT_TRUE(frames(5)) << error.toStdString();
    EXPECT_EQ(tradeLayerOrder(root, profiles, foreground), expectedTradeLayers);
}

// Node construction needs a window but no initialized RHI or GPU draw.
TEST(TradeLayerNodes, LateEnableKeepsRegistryOrderAndTextLast) {
    QQuickWindow window;
    chart::ChartLayers layers;
    layers.heatmap.initialize();
    std::unique_ptr<QSGNode> root(layers.registry.createRoot(nullptr));
    std::unique_ptr<QSGNode> profiles(layers.registry.createOutputRoot(chart::LayerPlane::Profiles));
    std::unique_ptr<QSGNode> foreground(layers.registry.createOutputRoot(chart::LayerPlane::Foreground));
    auto& atlas = layers.text.atlas;
    auto& text = layers.text.renderer;
    chart::ChartFrame snapshotFrame;
    auto& context = snapshotFrame.context;
    context.surfaceBounds = QRectF(0, 0, 640, 320);
    context.mapping.viewStartMs = 0; context.mapping.viewEndMs = 60000;
    context.mapping.viewMinPrice = 100; context.mapping.viewMaxPrice = 200;
    const auto frame = [&](bool enableProfiles, bool enableFootprint) {
        layers.profiles.presentation().enabled = enableProfiles;
        context.overlays.footprint = enableFootprint;
        layers.registry.sync(snapshotFrame);
        layers.registry.updateNodes(snapshotFrame, {&window, root.get(), text, atlas, false});
    };
    frame(false, false);
    auto* textRoot = foreground->firstChild()->lastChild()->previousSibling();
    textRoot->appendChildNode(new ChartTextNode());
    for (bool heatmap : {false, true}) for (bool footprint : {false, true}) {
        context.overlays.heatmap = heatmap;
        frame(true, footprint);
        EXPECT_EQ(tradeLayerOrder(root.get(), profiles->firstChild(), foreground->firstChild()), expectedTradeLayers);
        EXPECT_EQ(profiles->firstChild()->childCount(), 1) << "the market profile stays in the profile plane in every mix";
        EXPECT_TRUE(hasNode<ChartTextNode>(textRoot));
    }
}

TEST(TradeLayerNodes, FixedHeatmapLabelsStructure) {
    QQuickWindow window;
    chart::ChartLayers layers;
    layers.heatmap.initialize();
    std::unique_ptr<QSGNode> root(layers.registry.createRoot(nullptr));
    std::unique_ptr<QSGNode> profiles(layers.registry.createOutputRoot(chart::LayerPlane::Profiles));
    std::unique_ptr<QSGNode> foreground(layers.registry.createOutputRoot(chart::LayerPlane::Foreground));
    auto& atlas = layers.text.atlas;
    auto& text = layers.text.renderer;
    chart::ChartFrame frame;
    frame.context.surfaceBounds = QRectF(0, 0, 640, 320);
    frame.context.mapping.viewStartMs = 0; frame.context.mapping.viewEndMs = 60000;
    frame.context.mapping.viewMinPrice = 100; frame.context.mapping.viewMaxPrice = 200;
    layers.registry.sync(frame);
    layers.registry.updateNodes(frame, {&window, root.get(), text, atlas, false});
    auto* textRoot = foreground->firstChild()->lastChild();
    textRoot->appendChildNode(new ChartTextNode()); // no Metal texture needed
    ASSERT_EQ(root->childCount(), 2);
    EXPECT_EQ(tradeLayerNodeName(root->childAtIndex(1), textRoot), "footprintCells");
    EXPECT_EQ(root->firstChild()->type(), QSGNode::OpacityNodeType);
    EXPECT_TRUE(hasNode<ChartTextNode>(textRoot));
}

// The chart has one GPU root path from its first frame: a plain node whose first
// child gates the tile node. It is kept across views and settles; detaching the
// service ends the controller and the root stays.
TEST_F(UgrGpu, TheChartHasExactlyOneRootPath) {
    ASSERT_TRUE(frames(3)) << error.toStdString();
    QSGNode *root = paintRoot(ugr);
    ASSERT_TRUE(root) << "a root from the first frame, before any viewport";
    EXPECT_EQ(root->type(), QSGNode::BasicNodeType);
    ASSERT_TRUE(root->firstChild());
    EXPECT_EQ(root->firstChild()->type(), QSGNode::OpacityNodeType);
    EXPECT_FALSE(root->firstChild()->firstChild()) << "the tile is created only for an admitted frame";
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_EQ(paintRoot(ugr), root) << "one root, never replaced";
    ASSERT_TRUE(root->firstChild()->firstChild());
    EXPECT_EQ(root->firstChild()->firstChild()->type(), QSGNode::RenderNodeType);
    EXPECT_GT(ugr->getViewState()->maxTimeSpanMs(), 0.0) << "the GPU clamps apply";
    EXPECT_EQ(lab::LabData::instance().service().controllerCount(), 1u);
    ugr->setHeatmapService(nullptr);
    EXPECT_EQ(lab::LabData::instance().service().controllerCount(), 0u);
    ASSERT_TRUE(frames(3)) << error.toStdString();
    EXPECT_EQ(paintRoot(ugr), root);
    ugr->setHeatmapService(&lab::LabData::instance().service());
    ASSERT_TRUE(settle()) << error.toStdString() << " (service attached again)";
}

// Spec rules 1 and 9 through the chart (port of LabItemTest.
// ShiftWheelScalesPriceOnlyWithinTheClamps): Shift+wheel scales price only (macOS delivers
// it as a horizontal delta); a Manual tick no longer stops the price zoom-out: the price
// limit (twice the price rounded up to a power of two) does, while the heatmap draws a
// coarser tick with rows of at least one device pixel and the Manual choice stays; time
// zoom-out stops at the independent 8192-interval camera maximum.
TEST_F(UgrGpu, ShiftWheelScalesPriceOnlyWithinTheClamps) {
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    auto *view = ugr->getViewState();
    auto timeSpan = [&] { return double(view->getVisibleTimeEnd() - view->getVisibleTimeStart()); };
    auto priceSpan = [&] { return view->getMaxPrice() - view->getMinPrice(); };
    auto wheel = [&](QPoint angle, Qt::KeyboardModifiers modifiers) {
        const QPointF at(320, 160);
        QWheelEvent event(at, scene->window()->mapToGlobal(at), {}, angle, Qt::NoButton, modifiers, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(scene->window(), &event);
    };
    const double time0 = timeSpan(), price0 = priceSpan();
    wheel({120, 0}, Qt::ShiftModifier); // Shift+wheel as macOS sends it
    EXPECT_EQ(timeSpan(), time0) << "price only";
    // Smooth zoom (A2): one click is one price rung, whole device px per row at the
    // tick drawn there.
    EXPECT_LT(priceSpan(), price0);
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_FALSE(drawn().free);
    EXPECT_TRUE(whole(drawn().heightDev * drawn().tick / priceSpan())) << 320 * drawn().tick / priceSpan() << " px rows";
    const double price1 = priceSpan();
    wheel({0, 120}, Qt::ShiftModifier); // a mouse that keeps the vertical delta
    EXPECT_LT(priceSpan(), price1);
    EXPECT_EQ(timeSpan(), time0);
    // Manual $10: past the former $1600 cap (one row per two logical px) up to the limit.
    auto manual = brightSettings();

    manual.manualTick = 1000;
    ugr->setHeatmapChartSettings(manual, true);
    ASSERT_GT(view->maxPriceSpan(), 1600);
    for (int i = 0; i < 80; ++i) {
        wheel({-120, 0}, Qt::ShiftModifier);
        if (i % 8 == 7) ASSERT_TRUE(settle()) << error.toStdString(); // the drawn tick follows
    }
    EXPECT_NEAR(priceSpan(), view->maxPriceSpan(), 1e-6) << "the price limit, not the tick, stops it";
    // Plain wheel reaches the camera maximum with the heatmap suspended.
    for (int i = 0; i < 80; ++i) wheel({0, -120}, Qt::NoModifier);
    EXPECT_EQ(timeSpan(), 8192.0 * minute);
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_EQ(layer().manualTickUnits(), 1000) << "the Manual choice stays";
    EXPECT_TRUE(layer().densitySuspended());
    EXPECT_EQ(layer().tileStats().drawnTfMs.load(), 0);
}

// MainWindowGPU destroys its HeatmapDataService (a member)
// before the base QWidget deletes the chart. The chart's layer must not touch
// the controller or the service afterwards (Guard Malloc run in CMake).
TEST_F(UgrGpu, TheServiceMayDieBeforeTheChart) {
    // A passive transport: the controller is created and requests chunks, and no
    // read is in flight at teardown (a local reader's in-flight read on teardown is
    // the lab-only FM-125, unrelated to this order).
    FakeChunkTransport *transport = nullptr;
    auto service = std::make_unique<heatmap::HeatmapDataService>([&](QObject *) -> heatmap::ChunkTransport * {
        transport = new FakeChunkTransport;
        return transport;
    }, heatmap::HeatmapBudgets{}, [](heatmap::ChunkTransport &t) { static_cast<FakeChunkTransport &>(t).goOnline(); });
    ugr->setHeatmapService(service.get());
    gpuOn();
    ASSERT_TRUE(frames(3)) << error.toStdString();
    ASSERT_NE(layer().controller(), nullptr);
    EXPECT_EQ(service->controllerCount(), 1u);
    service.reset(); // as ~MainWindowGPU's members go first
    EXPECT_EQ(layer().controller(), nullptr) << "the layer forgot the controller the service deleted";
    ASSERT_TRUE(frames(3)) << error.toStdString();
    ugr->view()->setTimeframe(int(5 * minute)); // GUI-side work after the service is gone
    ASSERT_TRUE(frames(2)) << error.toStdString();
    delete ugr; // as the base QWidget deletes the dock
    ugr = nullptr;
    ASSERT_FALSE(scene->renderFrame(&error).isNull());
}

// The first price window from the book top (seedGpuViewport): initial_price_pct of
// a 2048-row band at $1 (the configured initial band); a later
// book or trade does not replace it. A symbol switch reseeds from the new book top.
TEST_F(UgrGpu, BookTopSeedsTheFirstPriceWindow) {
    initialPricePct5();
    ugr->setLiveBook(bookWithTop(100'100, 100'101));
    ASSERT_TRUE(ugr->getViewState()->isTimeWindowValid());
    const qint64 start = ugr->getViewState()->getVisibleTimeStart(), end = ugr->getViewState()->getVisibleTimeEnd();
    EXPECT_NEAR(priceSpan(), 102.4, 1e-9) << "the seed: 5% of a 2048-row $1 band";
    ASSERT_TRUE(frames(3)) << error.toStdString();
    const double lo = ugr->getViewState()->getMinPrice();
    ugr->setLiveBook(bookWithTop(100'120, 100'121));
    Trade trade{};
    trade.product_id = "BTC-USD";
    trade.price = 100'125;
    ugr->onTradeReceived(trade);
    ASSERT_TRUE(frames(3)) << error.toStdString();
    EXPECT_NEAR(priceSpan(), 102.4, 1e-9);
    EXPECT_DOUBLE_EQ(ugr->getViewState()->getMinPrice(), lo) << "a later book or trade does not move it";
    EXPECT_EQ(ugr->getViewState()->getVisibleTimeStart(), start);
    EXPECT_EQ(ugr->getViewState()->getVisibleTimeEnd(), end);
    ugr->setActiveSymbol("ETH-USD");
    ugr->setLiveBook(bookWithTop(3'000, 3'000.5));
    EXPECT_NEAR(priceSpan(), 102.4, 1e-9);
    EXPECT_LT(ugr->getViewState()->getMinPrice(), 3'000);
    EXPECT_GT(ugr->getViewState()->getMaxPrice(), 3'000.5);
}

// The chart schedules its own frames while the node has work
// (budgeted uploads, a crossfade) and stops when idle; the test renders only
// when the scene asks.
TEST_F(UgrGpu, NodeWorkGetsItsFramesWithoutOutsideRedraws) {
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    // A tick change with a long crossfade.
    auto s = brightSettings();
    s.crossfadeMs = 400;

    s.manualTick = 500; // $5
    ugr->setHeatmapChartSettings(s, true);
    const auto &stats = layer().tileStats();
    int rendered = 0;
    bool faded = false;
    ASSERT_TRUE(pumpOnRequest(3000, [&] {
        faded = faded || stats.crossfading.load();
        return faded && !stats.crossfading.load() && layer().settled();
    }, &rendered)) << "the crossfade stalled (frames rendered: " << rendered << ")";
    // Small upload budget: a new timeframe's sources page in over many frames.
    s.uploadBudgetBytes = 64 << 10;
    ugr->setHeatmapChartSettings(s);
    rendered = 0;
    ugr->view()->setTimeframe(int(15 * minute));
    ASSERT_TRUE(pumpOnRequest(15'000, [&] { return layer().settled(); }, &rendered))
        << "uploads stalled (frames rendered: " << rendered << ")";
    EXPECT_GE(rendered, 2) << "budgeted uploads took more than one frame";
    // Idle: frame requests stop. Settle leaves bounded one-shot stragglers whose
    // timing depends on the machine (the afterRendering wantsFrame hand-off, its
    // sceneChanged echo under QQuickRenderControl, the final picture's label
    // signature redraw), so the check is a quiet window, not a count inside a
    // fixed 500 ms: a chart that keeps asking never goes quiet.
    rendered = 0;
    EXPECT_TRUE(pumpUntilQuiet(400, 3000, &rendered))
        << "the idle chart kept asking for frames (" << rendered << " in 3 s)";
    EXPECT_LE(rendered, 3) << "an idle chart stops asking for frames";
}

// Follow-live activation returns to the live anchor (the
// recording's end here: no live subscription) from history and from the future.
TEST_F(UgrGpu, FollowLiveReturnsFromHistoryAndFromTheFuture) {
    gpuOn(); // a historical view (2 h before the end); follow-live off
    ASSERT_TRUE(settle()) << error.toStdString();
    const double span = timeSpan();
    const int64_t anchor = layer().liveAnchorMs();
    ASSERT_EQ(anchor, epoch + 4 * kHourMs);
    const int64_t expectedEnd = anchor + std::max<int64_t>(minute, int64_t(span * 0.08));
    ugr->view()->enableAutoScroll(true);
    EXPECT_EQ(ugr->getViewState()->getVisibleTimeEnd(), expectedEnd) << "from history";
    EXPECT_EQ(timeSpan(), span);
    ugr->view()->setViewport(epoch + 10 * kHourMs, epoch + 10 * kHourMs + int64_t(span), 99'900, 100'300); // the future
    ugr->view()->enableAutoScroll(true);
    EXPECT_EQ(ugr->getViewState()->getVisibleTimeEnd(), expectedEnd) << "from the future";
    ASSERT_TRUE(settle()) << error.toStdString();
}

// Owner decision (auto-fit): double-click on the price axis fits price to the visible
// candles' high/low plus a small margin, in one viewport change, keeping follow-live.
TEST_F(UgrGpu, PriceAxisFitLandsTheVisibleCandlesInView) {
    gpuOn(); // 99,900..100,300 over [viewLo, viewHi)
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int64_t t = viewLo; t < viewHi; t += minute) {
        const double base = 101'000 + double((t - viewLo) / minute) * 10; // 101,000 .. 101,390 + 50
        bars.push_back({t, t + minute, base, base + 50, base - 20, base + 30, 1.0, true, 0, false});
    }
    // A candle outside the view does not count.
    bars.push_back({viewHi + 10 * minute, viewHi + 11 * minute, 90'000, 120'000, 80'000, 90'000, 1.0, true, 0, false});
    buffer.applyHistory("BTC-USD", 60000, bars);
    ugr->setCandleBuffer(&buffer);
    const auto *view = ugr->getViewState();
    const uint64_t before = view->getViewportVersion();
    const int64_t t0 = view->getVisibleTimeStart(), t1 = view->getVisibleTimeEnd();
    ASSERT_TRUE(ugr->view()->fitPriceToData());
    EXPECT_EQ(view->getViewportVersion() - before, 1u) << "one viewport change";
    EXPECT_EQ(view->getVisibleTimeStart(), t0) << "price only";
    EXPECT_EQ(view->getVisibleTimeEnd(), t1);
    const double lo = 101'000 - 20, hi = 101'000 + 39 * 10 + 50;
    const double margin = (hi - lo) * UnifiedGridRenderer::kFitPriceMargin;
    EXPECT_NEAR(view->getMinPrice(), lo - margin, 1e-6) << "no tick drawn yet: the fit is not widened";
    EXPECT_NEAR(view->getMaxPrice(), hi + margin, 1e-6);
    // Whole-pixel plan A8: once a tick is drawn the fit (and the auto price scale's
    // refit on the tick change) is an integer number of device pixels per row, never
    // narrower than the margined span, and the drawn window is the fitted one.
    ASSERT_TRUE(settle()) << error.toStdString();
    const double tick = layer().tickPrice();
    ASSERT_GT(tick, 0);
    ASSERT_TRUE(ugr->view()->fitPriceToData());
    ASSERT_TRUE(frames(2)) << error.toStdString();
    const double span = view->getMaxPrice() - view->getMinPrice();
    EXPECT_TRUE(whole(320 * tick / span)) << "rows of " << 320 * tick / span << " px";
    EXPECT_GE(span, (hi - lo) * (1 + 2 * UnifiedGridRenderer::kFitPriceMargin) * (1 - 1e-12));
    EXPECT_LE(view->getMinPrice(), lo);
    EXPECT_GE(view->getMaxPrice(), hi);
    EXPECT_NEAR(drawn().drawnMinPrice, view->getMinPrice(), 1e-6) << "drawn == stored";
    EXPECT_NEAR(drawn().drawnMaxPrice, view->getMaxPrice(), 1e-6);
    // Following live stays on (a price fit is not a pan).
    ugr->view()->enableAutoScroll(true);
    ugr->view()->setViewport(view->getVisibleTimeStart(), view->getVisibleTimeEnd(), 99'000, 99'100);
    ugr->view()->enableAutoScroll(true);
    ASSERT_TRUE(ugr->view()->autoScrollEnabled());
    ugr->view()->fitPriceToData();
    EXPECT_TRUE(ugr->view()->autoScrollEnabled());
    ugr->setCandleBuffer(nullptr);
}

// A fine Manual tick ($10: at most $1600 over 320 px before) never crops a fit: candles
// spanning $5000 are contained with the margin, the heatmap draws a coarser tick with
// whole rows of at least one device pixel, and the Manual choice stays.
TEST_F(UgrGpu, PriceAxisFitUnderAFineManualTickContainsTheCandles) {
    gpuOn();
    auto manual = brightSettings();

    manual.manualTick = 1000;
    ugr->setHeatmapChartSettings(manual, true);
    const auto *view = ugr->getViewState();
    ASSERT_TRUE(pump(30'000, [&] { return layer().priceScaleCurrent() && layer().tickUnits() > 0; }));
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int i = 0; i < 40; ++i) { // 100,000 rising to 105,000
        const int64_t t = viewLo + i * minute;
        const double close = 100'000 + 5000.0 * (i + 1) / 40;
        bars.push_back({t, t + minute, close - 125, close, close - 125, close, 1.0, true, 0, false});
    }
    buffer.applyHistory("BTC-USD", 60000, bars);
    ugr->setCandleBuffer(&buffer);
    ugr->setLiveBook(bookWithTop(103'499, 103'501));
    ASSERT_TRUE(ugr->view()->fitPriceToData());
    const double lo = 100'000, hi = 105'000, margin = (hi - lo) * chart::PriceFitter::kFitPriceMargin;
    EXPECT_LE(view->getMinPrice(), lo - margin + 1e-6) << "the lowest low, with the margin";
    EXPECT_GE(view->getMaxPrice(), hi + margin - 1e-6) << "the highest high, with the margin";
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_EQ(layer().manualTickLocked(), true);
    EXPECT_EQ(layer().manualTickUnits(), 1000) << "the Manual choice stays";
    EXPECT_GT(layer().tickUnits(), 1000) << "a coarser tick draws";
    const auto cam = drawn();
    EXPECT_FALSE(cam.free) << "the fit rests on whole rows of the drawn tick";
    EXPECT_GE(cam.rowPx, 1);
    ugr->setCandleBuffer(nullptr);
}

// No visible candle: the price axis fit keeps the span and centres the live price.
TEST_F(UgrGpu, PriceAxisFitWithoutCandlesCentresTheLivePrice) {
    gpuOn();
    ugr->setLiveBook(bookWithTop(101'999, 102'001));
    const auto *view = ugr->getViewState();
    const double span = priceSpan();
    const uint64_t before = view->getViewportVersion();
    ASSERT_TRUE(ugr->view()->fitPriceToData());
    EXPECT_EQ(view->getViewportVersion() - before, 1u);
    EXPECT_NEAR(view->getMinPrice(), 102'000 - span / 2, 1e-6);
    EXPECT_NEAR(view->getMaxPrice(), 102'000 + span / 2, 1e-6);
}

// Owner decision (auto-fit): double-click on the time axis shows the data's available
// range (the 4 h recording here) inside the independent camera limit, live edge padded.
TEST_F(UgrGpu, TimeAxisFitShowsTheAvailableRange) {
    gpuOn(); // 40 minutes in the middle of the recording
    const auto *view = ugr->getViewState();
    const int64_t anchor = layer().liveAnchorMs();
    ASSERT_EQ(anchor, epoch + 4 * kHourMs);
    ASSERT_EQ(layer().oldestAvailableMs(), epoch);
    const double p0 = view->getMinPrice(), p1 = view->getMaxPrice();
    const uint64_t before = view->getViewportVersion();
    ASSERT_TRUE(ugr->view()->fitTimeToData());
    EXPECT_EQ(view->getViewportVersion() - before, 1u) << "one viewport change";
    EXPECT_EQ(view->getMinPrice(), p0) << "time only";
    EXPECT_EQ(view->getMaxPrice(), p1);
    const int64_t span = view->getVisibleTimeEnd() - view->getVisibleTimeStart();
    EXPECT_LE(view->getVisibleTimeStart(), epoch + minute) << "the oldest data is in view";
    EXPECT_GE(view->getVisibleTimeStart(), epoch - 2 * minute);
    EXPECT_EQ(view->getVisibleTimeEnd(), anchor + std::max<int64_t>(minute, int64_t(double(span) * 0.08)))
        << "the live edge one padding inside";
    EXPECT_FALSE(ugr->view()->autoScrollEnabled()) << "a historical view stays historical";
    // A narrow chart keeps the same camera maximum and fits the whole recording,
    // with live-edge padding, whether historical or following live.
    ugr->setSize(QSizeF(100, 320));
    const int64_t maxSpan = int64_t(view->maxTimeSpanMs());
    ASSERT_EQ(maxSpan, 8192 * minute);
    ugr->view()->setViewport(viewLo, viewLo + 20 * minute, 99'900, 100'300);
    ASSERT_TRUE(ugr->view()->fitTimeToData());
    EXPECT_EQ(view->getVisibleTimeEnd() - view->getVisibleTimeStart(), span);
    EXPECT_LE(view->getVisibleTimeStart(), epoch) << "the whole four-hour recording still fits";
    EXPECT_EQ(view->getVisibleTimeEnd(), anchor + std::max<int64_t>(minute, int64_t(double(span) * 0.08)));
    EXPECT_FALSE(ugr->view()->autoScrollEnabled());
    ugr->view()->enableAutoScroll(true);
    ASSERT_TRUE(ugr->view()->fitTimeToData());
    EXPECT_EQ(view->getVisibleTimeEnd() - view->getVisibleTimeStart(), span);
    EXPECT_LE(view->getVisibleTimeStart(), epoch);
    EXPECT_EQ(view->getVisibleTimeEnd(), anchor + std::max<int64_t>(minute, int64_t(double(span) * 0.08)));
    EXPECT_TRUE(ugr->view()->autoScrollEnabled());
    ugr->setSize(QSizeF(640, 320));
}

// A view that starts inside a candle (1m candles, view from :30 s):
// the first overlapping candle counts for the fit, with the extreme in it.
TEST_F(UgrGpu, PriceFitCountsTheCandleUnderTheLeftEdge) {
    gpuOn();
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int64_t t = viewLo; t < viewLo + 40 * minute; t += minute) {
        const double low = t == viewLo ? 95'000 : 100'000; // the extreme in the first candle
        bars.push_back({t, t + minute, 100'100, 100'200, low, 100'150, 1.0, true, 0, false});
    }
    buffer.applyHistory("BTC-USD", 60000, bars);
    ugr->setCandleBuffer(&buffer);
    ugr->view()->setViewport(viewLo + 30'000, viewLo + 30'000 + 39 * minute, 99'900, 100'300);
    ASSERT_TRUE(ugr->view()->fitPriceToData());
    EXPECT_LE(ugr->getViewState()->getMinPrice(), 95'000) << "the candle that straddles the left edge counts";
    ugr->setCandleBuffer(nullptr);
}

// ── Auto price scale ──────────────────────────────────────────────────────
// Candles every tf over [from, to): bar i has low base + i * step and high low + 50.
std::vector<CandleSeriesBuffer::CandleBar> risingBars(int64_t from, int64_t to, int64_t tf, double base,
                                                      double step = 10) {
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    int i = 0;
    for (int64_t t = from / tf * tf; t < to; t += tf, ++i) {
        const double low = base + step * i;
        bars.push_back({t, t + tf, low + 10, low + 50, low, low + 40, 1.0, true, 0, false});
    }
    return bars;
}
// The fitted range for the candles overlapping [start, end): high/low plus the margin.
std::pair<double, double> expectedFit(const std::vector<CandleSeriesBuffer::CandleBar> &bars, int64_t start,
                                      int64_t end) {
    double lo = 1e300, hi = -1e300;
    for (const auto &b : bars)
        if (b.timeStartMs < end && b.timeEndMs > start) lo = std::min(lo, b.low), hi = std::max(hi, b.high);
    const double margin = (hi - lo) * UnifiedGridRenderer::kFitPriceMargin;
    return {lo - margin, hi + margin};
}

// While on, the price follows the visible candles as the view moves in time (keyboard
// pan, drag, chart wheel, time axis zoom), each in ONE viewport change; drags and
// keyboard pans move time only; the wheel zooms time and keeps it on.
TEST_F(UgrGpu, AutoScaleFollowsTheVisibleCandlesAcrossTimeChanges) {
    gpuOn(); // explicit price: auto price scale off
    ASSERT_FALSE(ugr->view()->autoPriceScale()) << "an explicit price range turns it off";
    CandleSeriesBuffer buffer;
    const auto bars = risingBars(viewLo - 4 * kHourMs, viewHi + kHourMs, minute, 90'000);
    buffer.applyHistory("BTC-USD", 60000, bars);
    ugr->setCandleBuffer(&buffer);
    const auto *view = ugr->getViewState();
    auto expectFitted = [&](const char *what) {
        const auto [lo, hi] = expectedFit(bars, drawnWindow().first, drawnWindow().second);
        EXPECT_NEAR(view->getMinPrice(), lo, 1e-6) << what;
        EXPECT_NEAR(view->getMaxPrice(), hi, 1e-6) << what;
    };
    uint64_t v = view->getViewportVersion();
    ugr->view()->setAutoPriceScale(true);
    EXPECT_TRUE(ugr->view()->autoPriceScale());
    EXPECT_EQ(view->getViewportVersion() - v, 1u);
    expectFitted("on");
    v = view->getViewportVersion();
    ugr->view()->panLeft();
    EXPECT_EQ(view->getViewportVersion() - v, 1u) << "a time pan and its refit: one change";
    expectFitted("keyboard pan");
    // A drag with vertical motion moves time only.
    const int64_t t0 = view->getVisibleTimeStart();
    ugr->view()->beginPanAt(320, 160);
    ugr->view()->updatePanAt(160, 40);
    EXPECT_EQ(view->getPanVisualOffset().y(), 0.0) << "no vertical pan while on";
    v = view->getViewportVersion();
    ugr->view()->endPanAt();
    EXPECT_EQ(view->getViewportVersion() - v, 1u);
    EXPECT_GT(view->getVisibleTimeStart(), t0) << "dragged left: later times";
    expectFitted("drag");
    v = view->getViewportVersion();
    ugr->view()->panUp();
    EXPECT_EQ(view->getViewportVersion(), v) << "keyboard vertical pan ignored";
    // The chart wheel zooms time only and keeps it on.
    const double span0 = timeSpan();
    v = view->getViewportVersion();
    notch(-2, {320, 160});
    EXPECT_EQ(view->getViewportVersion() - v, 1u);
    EXPECT_GT(timeSpan(), span0);
    EXPECT_TRUE(ugr->view()->autoPriceScale()) << "the wheel keeps it on";
    expectFitted("wheel zoom out");
    v = view->getViewportVersion();
    ugr->view()->zoomTimeClicks(2, 320); // the time axis wheel
    EXPECT_EQ(view->getViewportVersion() - v, 1u);
    expectFitted("time axis wheel");
    v = view->getViewportVersion();
    ugr->view()->zoomTimeDrag(240, 320); // a time axis drag: one change per move, one at the release
    EXPECT_EQ(view->getViewportVersion() - v, 1u);
    expectFitted("time axis drag");
    ugr->view()->endZoomGesture();
    EXPECT_EQ(view->getViewportVersion() - v, 2u);
    expectFitted("time axis drag release");
    ugr->setCandleBuffer(nullptr);
}

// Candle updates refit only when they are in view and change the fit: one change, or none.
TEST_F(UgrGpu, AutoScaleRefitsOnCandleUpdatesOnlyWhenTheFitChanges) {
    gpuOn();
    CandleSeriesBuffer buffer;
    auto bars = risingBars(viewLo, viewHi, minute, 100'000);
    buffer.applyHistory("BTC-USD", 60000, bars);
    ugr->setCandleBuffer(&buffer);
    ugr->view()->setAutoPriceScale(true);
    const auto *view = ugr->getViewState();
    const double lo0 = view->getMinPrice(), hi0 = view->getMaxPrice();
    uint64_t v = view->getViewportVersion();
    auto update = [&](int64_t t, double low, double high, uint64_t seq, const char *symbol = "BTC-USD") {
        buffer.applyUpdate(symbol, 60000, {t, t + minute, low, high, low, high, 1.0, false, 0, false}, seq, false);
    };
    update(viewLo + 10 * minute, 100'120, 100'140, 1); // inside the range
    EXPECT_EQ(view->getViewportVersion(), v) << "no new extreme: no viewport change";
    update(viewLo + 20 * minute, 100'200, 101'000, 2); // a new high in view
    EXPECT_EQ(view->getViewportVersion() - v, 1u);
    EXPECT_GT(view->getMaxPrice(), 101'000) << "the new high is in view";
    EXPECT_NEAR(view->getMinPrice(), 100'000 - 1'000 * UnifiedGridRenderer::kFitPriceMargin, 1e-6) << "refitted";
    EXPECT_LT(view->getMinPrice(), lo0);
    EXPECT_GT(view->getMaxPrice(), hi0);
    v = view->getViewportVersion();
    update(viewHi + 30 * minute, 50'000, 150'000, 3); // out of view
    update(viewLo + 5 * minute, 50'000, 150'000, 4, "ETH-USD"); // another symbol
    EXPECT_EQ(view->getViewportVersion(), v) << "nothing in view changed";
    // Off: a new extreme in view leaves the range alone.
    ugr->view()->setAutoPriceScale(false);
    update(viewLo + 21 * minute, 99'000, 102'000, 5);
    EXPECT_EQ(view->getViewportVersion(), v);
    ugr->setCandleBuffer(nullptr);
}

// A price zoom (axis drag/wheel) turns it off; off, the range stays where the user left
// it across time pans and timeframe switches, and drags pan price again. On, a
// timeframe switch lands on the new timeframe's candles in its single viewport change,
// and history arriving later refits.
TEST_F(UgrGpu, PriceZoomTurnsAutoScaleOffAndTheRangeSurvivesATimeframeSwitch) {
    gpuOn();
    CandleSeriesBuffer buffer;
    const int64_t tf5 = 5 * minute, tf15 = 15 * minute;
    buffer.applyHistory("BTC-USD", 60000, risingBars(viewLo - kHourMs, viewHi + kHourMs, minute, 100'000));
    const auto bars5 = risingBars(viewHi - 60 * tf5, viewHi + 10 * tf5, tf5, 105'000, 20);
    buffer.applyHistory("BTC-USD", 300000, bars5);
    ugr->setCandleBuffer(&buffer);
    ugr->view()->setAutoPriceScale(true);
    const auto *view = ugr->getViewState();
    ugr->view()->zoomPriceClicks(1, 100);
    EXPECT_FALSE(ugr->view()->autoPriceScale()) << "a price zoom turns it off";
    const double lo = view->getMinPrice(), hi = view->getMaxPrice();
    ugr->view()->setTimeframe(int(tf5));
    EXPECT_EQ(view->getMinPrice(), lo) << "off: the range survives the switch";
    EXPECT_EQ(view->getMaxPrice(), hi);
    ugr->view()->panLeft();
    EXPECT_EQ(view->getMinPrice(), lo) << "and a time pan";
    ugr->view()->beginPanAt(320, 160);
    ugr->view()->updatePanAt(320, 200);
    EXPECT_EQ(view->getPanVisualOffset().y(), 40.0) << "off: vertical pan again";
    ugr->view()->endPanAt();
    EXPECT_GT(view->getMinPrice(), lo);
    // On again (the price-axis double-click), back to 1m, then 5m: fitted in one change.
    ugr->view()->setTimeframe(int(minute));
    ASSERT_TRUE(ugr->view()->fitPriceToData());
    EXPECT_TRUE(ugr->view()->autoPriceScale());
    uint64_t v = view->getViewportVersion();
    ugr->view()->setTimeframe(int(tf5));
    EXPECT_EQ(view->getViewportVersion() - v, 1u) << "scaled span and fitted price: one change";
    {
        const auto [flo, fhi] = expectedFit(bars5, drawnWindow().first, drawnWindow().second);
        EXPECT_NEAR(view->getMinPrice(), flo, 1e-6);
        EXPECT_NEAR(view->getMaxPrice(), fhi, 1e-6);
    }
    // 15m not held yet: the switch keeps the price; the history page refits (one change).
    const double plo = view->getMinPrice();
    v = view->getViewportVersion();
    ugr->view()->setTimeframe(int(tf15));
    EXPECT_EQ(view->getViewportVersion() - v, 1u);
    EXPECT_EQ(view->getMinPrice(), plo);
    const auto bars15 = risingBars(view->getVisibleTimeStart(), view->getVisibleTimeEnd(), tf15, 98'000, 0);
    v = view->getViewportVersion();
    buffer.applyHistory("BTC-USD", 900000, bars15);
    EXPECT_EQ(view->getViewportVersion() - v, 1u);
    const auto [flo, fhi] = expectedFit(bars15, drawnWindow().first, drawnWindow().second);
    EXPECT_NEAR(view->getMinPrice(), flo, 1e-6);
    EXPECT_NEAR(view->getMaxPrice(), fhi, 1e-6);
    ugr->setCandleBuffer(nullptr);
}

// A symbol switch ends an untouched seed: the new symbol inherits a placed view. A
// later resize keeps its time window (a seed would follow the width), and a sub-minute
// timeframe switch before the new symbol's first trade keeps its columns like any
// placed view.
TEST_F(UgrGpu, ASymbolSwitchEndsTheUntouchedSeed) {
    const auto *view = ugr->getViewState();
    auto &controller = ugr->view()->controller();
    ugr->view()->setTimeframe(1000);
    ugr->view()->setViewport(viewLo, viewLo + 400 * 1000, 99'900, 100'300);
    ugr->view()->enableAutoScroll(false);
    controller.flags().pristine = true; // as a seeded view nobody touched
    ugr->setActiveSymbol("ETH-USD");
    EXPECT_FALSE(controller.flags().pristine);
    const int64_t start = view->getVisibleTimeStart(), end = view->getVisibleTimeEnd();
    ugr->setSize(QSizeF(800, 320));
    EXPECT_EQ(view->getVisibleTimeStart(), start) << "a resize keeps the inherited window";
    EXPECT_EQ(view->getVisibleTimeEnd(), end);
    ASSERT_EQ(controller.session().lastTradeMs, 0) << "no trade of the new symbol yet";
    ugr->view()->setTimeframe(5000);
    const int64_t switchedStart = view->getVisibleTimeStart(), switchedEnd = view->getVisibleTimeEnd();
    // The same timeframe switch from the same window, explicitly a placed view.
    ugr->view()->setTimeframe(1000);
    ugr->view()->setViewport(start, end, view->getMinPrice(), view->getMaxPrice());
    controller.flags().pristine = false;
    ugr->view()->setTimeframe(5000);
    EXPECT_EQ(switchedStart, view->getVisibleTimeStart()) << "the columns are kept as for a placed view";
    EXPECT_EQ(switchedEnd, view->getVisibleTimeEnd());
}

// A symbol switch keeps the state. On: the new symbol's candles fit. Off: the zoom is
// carried as a percentage (span / price) with the current price at the same height,
// here from BTC ~86k to a 0.00001 symbol. The time window (Now column, bar width) stays.
TEST_F(UgrGpu, SymbolSwitchKeepsTheAutoScaleState) {
    gpuOn();
    CandleSeriesBuffer buffer;
    const auto btc = risingBars(viewLo - kHourMs, viewHi + kHourMs, minute, 85'500);
    std::vector<CandleSeriesBuffer::CandleBar> tiny;
    for (int64_t t = viewLo - kHourMs; t < viewHi + kHourMs; t += minute)
        tiny.push_back({t, t + minute, 0.0000100, 0.0000104, 0.0000097, 0.0000101, 1.0, true, 0, false});
    buffer.applyHistory("BTC-USD", 60000, btc);
    buffer.applyHistory("TINY-USD", 60000, tiny);
    ugr->setCandleBuffer(&buffer);
    const auto *view = ugr->getViewState();
    const int64_t t0 = view->getVisibleTimeStart(), t1 = view->getVisibleTimeEnd();
    // On.
    ugr->view()->setAutoPriceScale(true);
    ugr->setActiveSymbol("TINY-USD");
    EXPECT_TRUE(ugr->view()->autoPriceScale());
    {
        const auto [lo, hi] = expectedFit(tiny, t0, t1);
        EXPECT_NEAR(view->getMinPrice(), lo, 1e-15) << "the new symbol's candles fit";
        EXPECT_NEAR(view->getMaxPrice(), hi, 1e-15);
    }
    EXPECT_EQ(view->getVisibleTimeStart(), t0) << "the time window stays";
    EXPECT_EQ(view->getVisibleTimeEnd(), t1);
    ugr->setActiveSymbol("BTC-USD");
    {
        const auto [lo, hi] = expectedFit(btc, t0, t1);
        EXPECT_NEAR(view->getMinPrice(), lo, 1e-6);
        EXPECT_NEAR(view->getMaxPrice(), hi, 1e-6);
    }
    // Off: 85,500..87,500 with the book at 86,000 (a quarter up the view).
    ugr->view()->setViewport(t0, t1, 85'500, 87'500);
    ASSERT_FALSE(ugr->view()->autoPriceScale());
    ugr->setLiveBook(bookWithTop(85'999, 86'001));
    ugr->setActiveSymbol("TINY-USD");
    EXPECT_FALSE(ugr->view()->autoPriceScale());
    ugr->setLiveBook(bookWithTop(0.0000099, 0.0000101));
    const double mid = 0.00001, span = mid * 2'000 / 86'000;
    EXPECT_NEAR(view->getMaxPrice() - view->getMinPrice(), span, span * 1e-9) << "the same span / price";
    EXPECT_NEAR(view->getMinPrice(), mid - 0.25 * span, span * 1e-9) << "the price at the same height";
    EXPECT_EQ(view->getVisibleTimeStart(), t0);
    EXPECT_EQ(view->getVisibleTimeEnd(), t1);
    // And back: the carry works both ways.
    ugr->setActiveSymbol("BTC-USD");
    ugr->setLiveBook(bookWithTop(85'999, 86'001));
    EXPECT_NEAR(view->getMinPrice(), 85'500, 1e-6);
    EXPECT_NEAR(view->getMaxPrice(), 87'500, 1e-6);
    ugr->setCandleBuffer(nullptr);
}

// A drag commits only at release, so the fit and the candle checks use
// the window on screen (the committed one shifted by the drag): revealed candles fit
// during the drag, updates beyond the committed end refit, a cancelled drag refits back.
TEST_F(UgrGpu, AutoScaleFitsTheDisplayedWindowDuringADrag) {
    gpuOn();
    CandleSeriesBuffer buffer;
    const auto bars = risingBars(viewLo - 4 * kHourMs, viewHi + kHourMs, minute, 90'000);
    buffer.applyHistory("BTC-USD", 60000, bars);
    ugr->setCandleBuffer(&buffer);
    ugr->view()->setAutoPriceScale(true);
    auto *view = ugr->getViewState();
    const int64_t t0 = view->getVisibleTimeStart(), t1 = view->getVisibleTimeEnd();
    ugr->view()->beginPanAt(320, 160);
    ugr->view()->updatePanAt(160, 160); // a quarter of the width left: 10 minutes later
    const auto [s, e] = view->displayedTimeWindow();
    EXPECT_EQ(s, t0 + 10 * minute);
    EXPECT_EQ(e, t1 + 10 * minute);
    EXPECT_EQ(view->getVisibleTimeStart(), t0) << "nothing committed before release";
    {
        const auto [lo, hi] = expectedFit(bars, s, e);
        EXPECT_NEAR(view->getMinPrice(), lo, 1e-6) << "fitted to the displayed window during the drag";
        EXPECT_NEAR(view->getMaxPrice(), hi, 1e-6);
    }
    auto update = [&](int64_t t, double low, double high, uint64_t seq) {
        buffer.applyUpdate("BTC-USD", 60000, {t, t + minute, low, high, low, high, 1.0, false, 0, false}, seq, false);
    };
    uint64_t v = view->getViewportVersion();
    update(t0 + 2 * minute, 50'000, 150'000, 1); // committed, no longer on screen
    EXPECT_EQ(view->getViewportVersion(), v) << "an off-screen candle does not refit";
    update(t1 + 5 * minute, 90'500, 99'000, 2); // revealed by the drag (after the committed end)
    EXPECT_EQ(view->getViewportVersion() - v, 1u) << "a revealed candle refits";
    EXPECT_GT(view->getMaxPrice(), 99'000);
    ugr->view()->endPanAt();
    EXPECT_EQ(view->getVisibleTimeStart(), t0 + 10 * minute);
    EXPECT_GT(view->getMaxPrice(), 99'000);
    // A cancelled drag keeps the time: the price fits the committed window again.
    const double lo1 = view->getMinPrice(), hi1 = view->getMaxPrice();
    ugr->view()->beginPanAt(320, 160);
    ugr->view()->updatePanAt(600, 160); // reveals older, lower candles
    EXPECT_LT(view->getMinPrice(), lo1);
    view->handlePanEnd(false);
    EXPECT_DOUBLE_EQ(view->getMinPrice(), lo1);
    EXPECT_DOUBLE_EQ(view->getMaxPrice(), hi1);
    ugr->setCandleBuffer(nullptr);
}

// POST /api/v1/viewport resolves its flags and final window first
// and commits once; explicit price bounds (even the current ones) turn the auto price
// scale off; a fit that cannot happen changes nothing (the A toggle still arms).
TEST_F(UgrGpu, ViewportRequestsResolveFlagsAndCommitOnce) {
    gpuOn();
    CandleSeriesBuffer buffer;
    const auto bars = risingBars(viewLo - 4 * kHourMs, epoch + 5 * kHourMs, minute, 90'000);
    buffer.applyHistory("BTC-USD", 60000, bars);
    ugr->setCandleBuffer(&buffer);
    auto *view = ugr->getViewState();
    using Request = chart::ViewportRequest;
    ugr->view()->setAutoPriceScale(true);
    Request equal;
    equal.priceMin = view->getMinPrice();
    equal.priceMax = view->getMaxPrice();
    uint64_t v = view->getViewportVersion();
    EXPECT_EQ(ugr->view()->controller().commands().applyViewportRequest(equal), QString());
    EXPECT_FALSE(ugr->view()->autoPriceScale()) << "explicit bounds equal to the current ones still turn it off";
    EXPECT_EQ(view->getViewportVersion(), v);
    // autoScale + followLive: one change at the live edge, fitted.
    Request both;
    both.autoScale = true;
    both.followLive = true;
    v = view->getViewportVersion();
    EXPECT_EQ(ugr->view()->controller().commands().applyViewportRequest(both), QString());
    EXPECT_EQ(view->getViewportVersion() - v, 1u) << "flags resolved first, one commit";
    EXPECT_TRUE(ugr->view()->autoPriceScale());
    EXPECT_TRUE(ugr->view()->autoScrollEnabled());
    const int64_t anchor = layer().liveAnchorMs();
    EXPECT_EQ(view->getVisibleTimeEnd(), anchor + std::max<int64_t>(minute, int64_t(timeSpan() * 0.08)));
    {
        const auto [lo, hi] = expectedFit(bars, drawnWindow().first, drawnWindow().second);
        EXPECT_NEAR(view->getMinPrice(), lo, 1e-6);
        EXPECT_NEAR(view->getMaxPrice(), hi, 1e-6);
    }
    // Time bounds with autoScale: one change, landed fitted, follow off.
    Request time;
    time.startMs = viewLo;
    time.endMs = viewHi;
    time.autoScale = true;
    v = view->getViewportVersion();
    EXPECT_EQ(ugr->view()->controller().commands().applyViewportRequest(time), QString());
    EXPECT_EQ(view->getViewportVersion() - v, 1u);
    EXPECT_FALSE(ugr->view()->autoScrollEnabled());
    {
        const auto [lo, hi] = expectedFit(bars, viewLo, viewHi);
        EXPECT_NEAR(view->getMinPrice(), lo, 1e-6);
    }
    // A symbol with nothing known (no data, book, trade or candle): fits fail and
    // change nothing; the A toggle still arms (on, waiting for candles).
    Request off;
    off.autoScale = false;
    ugr->view()->controller().commands().applyViewportRequest(off);
    ugr->setActiveSymbol("ETH-USD");
    const double lo0 = view->getMinPrice();
    Request fitPrice;
    fitPrice.fit = "price";
    v = view->getViewportVersion();
    EXPECT_EQ(ugr->view()->controller().commands().applyViewportRequest(fitPrice), QString("fit_unavailable"));
    EXPECT_FALSE(ugr->view()->autoPriceScale()) << "a failed fit leaves the auto price scale off";
    Request reset;
    reset.fit = "default";
    EXPECT_EQ(ugr->view()->controller().commands().applyViewportRequest(reset), QString("fit_unavailable")) << "no live anchor for ETH-USD";
    EXPECT_FALSE(ugr->view()->autoScrollEnabled());
    EXPECT_FALSE(ugr->view()->autoPriceScale());
    EXPECT_EQ(view->getViewportVersion(), v);
    EXPECT_EQ(view->getMinPrice(), lo0);
    ugr->view()->setAutoPriceScale(true);
    EXPECT_TRUE(ugr->view()->autoPriceScale()) << "the toggle arms while there is nothing to fit";
    ugr->setCandleBuffer(nullptr);
}

// The auto-off carry across price scales and unpriced switches. The
// previous symbol's window must not be clamped by the new symbol's price limit before it
// is seeded or carried (TINY's $0.00003 would clamp a $2,000 BTC span); a symbol
// that never got a price keeps the earlier symbol's carry; unusable prices and a user
// price action before the price arrives are handled.
TEST_F(UgrGpu, SymbolSwitchCarryAcrossPriceScalesAndUnpricedSwitches) {
    gpuOn();
    auto manual = brightSettings();

    manual.manualTick = 1000; // $10 on BTC: the price limit is the price's, not the tick's
    ugr->setHeatmapChartSettings(manual, true);
    ASSERT_TRUE(settle()) << error.toStdString();
    auto *view = ugr->getViewState();
    ugr->setLiveBook(bookWithTop(99'999, 100'001));
    ASSERT_DOUBLE_EQ(view->maxPriceSpan(), 262'144);
    const int64_t t0 = view->getVisibleTimeStart(), t1 = view->getVisibleTimeEnd();
    auto expectCarried = [&](double mid, const char *what) {
        const double span = mid * 0.015; // 1,500 / 100,000
        EXPECT_NEAR(view->getMaxPrice() - view->getMinPrice(), span, span * 1e-6) << what;
        EXPECT_NEAR(view->getMinPrice(), mid - 0.25 * span, span * 1e-6) << what;
        EXPECT_EQ(view->getVisibleTimeStart(), t0) << what;
        EXPECT_EQ(view->getVisibleTimeEnd(), t1) << what;
    };
    ugr->view()->setViewport(t0, t1, 99'625, 101'125); // auto off; the book a quarter up
    ugr->setLiveBook(bookWithTop(99'999, 100'001));
    // BTC -> TINY (price scale 1e10, recorded).
    auto tinyMemory = layer().tickMemory();
    ASSERT_TRUE(tinyMemory.set("TINY-USD", 60000, 1000));
    ugr->setHeatmapTickMemory(tinyMemory);
    ugr->setActiveSymbol("TINY-USD");
    EXPECT_FALSE(layer().priceScaleCurrent());
    EXPECT_EQ(view->maxPriceSpan(), 0.0) << "TINY's limits are unknown, not BTC's";
    ugr->setLiveBook(bookWithTop(0, 0));             // unusable tops do not consume the carry
    ugr->setLiveBook(bookWithTop(0.0000099, 0.0000101));
    expectCarried(0.00001, "TINY before its snapshot");
    ASSERT_TRUE(pump(30'000, [&] { return layer().priceScaleCurrent() && view->maxPriceSpan() > 0; }))
        << "TINY's snapshot never arrived: current=" << layer().priceScaleCurrent() << " max=" << view->maxPriceSpan()
        << " avail=" << bool(lab::LabData::instance().service().availability("TINY-USD")) << " scale=" << layer().priceScale();
    EXPECT_DOUBLE_EQ(view->maxPriceSpan(), 2 * std::ldexp(1.0, -16)) << "TINY's own price limit";
    expectCarried(0.00001, "TINY after its snapshot");
    // TINY -> ETH (not recorded): the controller publishes ETH snapshots before any ETH
    // availability, still at TINY's price scale; they must not size ETH's limits (a
    // $0.000016 Manual limit would clamp the carried $45).
    ugr->setActiveSymbol("ETH-USD");
    ugr->setLiveBook(bookWithTop(2'999, 3'001));
    expectCarried(3'000, "ETH before its first snapshot");
    ASSERT_TRUE(pump(30'000, [&] {
        const auto snapshot = layer().snapshot();
        return snapshot && snapshot->symbol == "ETH-USD";
    }));
    ASSERT_TRUE(frames(3)) << error.toStdString(); // its limitsChanged delivered
    EXPECT_FALSE(layer().priceScaleCurrent()) << "ETH's price scale is unknown";
    EXPECT_EQ(view->maxPriceSpan(), 0.0) << "the carry still waits for ETH's scale: no limit yet";
    expectCarried(3'000, "ETH after its first snapshot");
    // ETH -> BTC: ETH's snapshot is still the newest; no limit from it clamps BTC.
    ugr->setActiveSymbol("BTC-USD");
    EXPECT_EQ(view->maxPriceSpan(), 0.0);
    ugr->setLiveBook(bookWithTop(99'999, 100'001));
    expectCarried(100'000, "BTC before its snapshot");
    ASSERT_TRUE(pump(30'000, [&] { return layer().priceScaleCurrent() && view->maxPriceSpan() == 262'144; }));
    expectCarried(100'000, "BTC after its snapshot");
    // BTC -> ETH (no price this time; candles at $3,000 held) -> TINY: BTC's carry, not
    // one computed from ETH's candles against BTC-priced bounds.
    CandleSeriesBuffer buffer;
    buffer.applyHistory("ETH-USD", 60000, risingBars(t0, t1, minute, 3'000, 0));
    ugr->setCandleBuffer(&buffer);
    ugr->setActiveSymbol("ETH-USD");
    ugr->setActiveSymbol("TINY-USD");
    ugr->setLiveBook(bookWithTop(0.0000099, 0.0000101));
    expectCarried(0.00001, "TINY after an unpriced ETH");
    // A user price action before the new symbol's price cancels the pending carry.
    ugr->setActiveSymbol("BTC-USD");
    ugr->view()->zoomPriceClicks(-1, 160); // a zoom-out (TINY's window is far below BTC's zoom-in floor)
    ugr->setLiveBook(bookWithTop(99'999, 100'001));
    EXPECT_GT(std::abs((view->getMaxPrice() - view->getMinPrice()) - 2'000), 100) << "the default seed, no carry";
    EXPECT_NEAR((view->getMaxPrice() + view->getMinPrice()) / 2, 100'000, 1e-6);
    ugr->setCandleBuffer(nullptr);
}

// The footprint bins its rows on the drawn tick. With the heatmap layer off and only
// the footprint on, a switch to a symbol on another native grid must still choose that
// symbol's tick: the previous symbol's tick is no multiple of the new rows, so every
// bar would be skipped and the cells never load (owner, ETH after BTC).
TEST_F(UgrGpu, FootprintWithoutTheHeatmapLoadsAfterASymbolSwitch) {
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    const double btcTick = layer().tickPrice();
    ASSERT_GT(btcTick, 0);
    ugr->layers()->setFootprintEnabled(true);
    ugr->layers()->setHeatmapEnabled(false);
    GoldenFlowSource source;
    ugr->agentPort().bindFlowSource(source);
    ASSERT_TRUE(frames(2)) << error.toStdString();
    ugr->setActiveSymbol("ALT-USD");
    ugr->setLiveBook(bookWithTop(100'099.9, 100'100.2));
    ugr->view()->setViewport(viewLo, viewHi, 99'900, 100'300);
    ASSERT_TRUE(frames(2)) << error.toStdString();
    source.deliver(viewLo, 12, 100'040.0, 16, "ALT-USD", 4);
    const auto &coverage = ugr->footprintPresentation()->coverage;
    const bool loaded = pump(15'000, [&] { return coverage.barCount == 12; });
    const double tick = drawn().tick;
    EXPECT_TRUE(loaded) << "footprint bars drawn=" << coverage.barCount << " drawn tick=" << tick
                        << " BTC tick=" << btcTick;
    EXPECT_NEAR(std::remainder(tick, 4.0), 0, 1e-9) << "the drawn tick is on ALT's rows: " << tick;
    EXPECT_FALSE(ugr->layers()->heatmapEnabled());
}

// A fit is all or nothing. Before any snapshot (no book, trade or
// candle: no price) the time part fits but the price part cannot, so "both" changes
// nothing and reports the failure; "time" alone still works.
TEST_F(UgrGpu, FitRequestsAreAllOrNothing) {
    gpuOn();
    auto *view = ugr->getViewState();
    ASSERT_GT(layer().liveAnchorMs(), 0) << "the time part can fit";
    ASSERT_FALSE(layer().snapshot());
    const int64_t t0 = view->getVisibleTimeStart(), t1 = view->getVisibleTimeEnd();
    const uint64_t v = view->getViewportVersion();
    chart::ViewportRequest both;
    both.fit = "both";
    EXPECT_EQ(ugr->view()->controller().commands().applyViewportRequest(both), QString("fit_unavailable"));
    EXPECT_EQ(view->getViewportVersion(), v) << "nothing changed";
    EXPECT_EQ(view->getVisibleTimeStart(), t0);
    EXPECT_EQ(view->getVisibleTimeEnd(), t1);
    EXPECT_FALSE(ugr->view()->autoPriceScale());
    chart::ViewportRequest time;
    time.fit = "time";
    EXPECT_EQ(ugr->view()->controller().commands().applyViewportRequest(time), QString());
    EXPECT_NE(view->getVisibleTimeStart(), t0);
}

// A switch before any snapshot exists. The fallback scale (100) is
// nobody's: the carry stays pending and is applied again from the then current price
// once the new symbol's recorded scale arrives.
TEST_F(UgrGpu, CarryWaitsForTheScaleWhenNoSnapshotExistsYet) {
    gpuOn();
    auto manual = brightSettings();

    manual.manualTick = 1000;
    ugr->setHeatmapChartSettings(manual, true);
    auto *view = ugr->getViewState();
    ASSERT_FALSE(layer().snapshot());
    EXPECT_FALSE(layer().priceScaleCurrent());
    EXPECT_EQ(view->maxPriceSpan(), 0.0) << "no snapshot: the limits are unknown";
    const int64_t t0 = view->getVisibleTimeStart(), t1 = view->getVisibleTimeEnd();
    ugr->view()->setViewport(t0, t1, 99'500, 101'500);
    ugr->setLiveBook(bookWithTop(99'999, 100'001));
    auto tinyMemory = layer().tickMemory();
    ASSERT_TRUE(tinyMemory.set("TINY-USD", 60000, 1000));
    ugr->setHeatmapTickMemory(tinyMemory);
    ugr->setActiveSymbol("TINY-USD");
    ugr->setLiveBook(bookWithTop(0.0000099, 0.0000101));
    auto expectCarried = [&](double mid, const char *what) {
        const double span = mid * 0.02;
        EXPECT_NEAR(view->getMaxPrice() - view->getMinPrice(), span, span * 1e-6) << what;
        EXPECT_NEAR(view->getMinPrice(), mid - 0.25 * span, span * 1e-6) << what;
    };
    expectCarried(0.00001, "at the first price");
    ugr->setLiveBook(bookWithTop(0.0000109, 0.0000111)); // the price moves before the scale is known
    ASSERT_TRUE(pump(30'000, [&] { return layer().priceScaleCurrent() && view->maxPriceSpan() > 0; }));
    ASSERT_TRUE(frames(3)) << error.toStdString();
    expectCarried(0.000011, "applied again once TINY's scale is known");
}

// A live-only symbol (no recorded availability) never gets a price
// scale. kCarryLiveOnlyWaitMs after its first price the carry is applied from the live
// price and consumed; its price limit follows its own price.
TEST_F(UgrGpu, LiveOnlySymbolCarryAppliesAfterTheWait) {
    gpuOn();
    auto manual = brightSettings();

    manual.manualTick = 1000;
    ugr->setHeatmapChartSettings(manual, true);
    auto *view = ugr->getViewState();
    const int64_t t0 = view->getVisibleTimeStart(), t1 = view->getVisibleTimeEnd();
    ugr->view()->setViewport(t0, t1, 99'500, 101'500);
    ugr->setLiveBook(bookWithTop(99'999, 100'001));
    ugr->setActiveSymbol("ETH-USD"); // not recorded
    ugr->setLiveBook(bookWithTop(2'999, 3'001));
    auto expectCarried = [&](double mid, const char *what) {
        const double span = mid * 0.02;
        EXPECT_NEAR(view->getMaxPrice() - view->getMinPrice(), span, span * 1e-6) << what;
        EXPECT_NEAR(view->getMinPrice(), mid - 0.25 * span, span * 1e-6) << what;
    };
    expectCarried(3'000, "at the first price (pending)");
    ugr->setLiveBook(bookWithTop(3'099, 3'101));
    auto wait = [&](int ms) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < ms) QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    };
    wait(chart::PriceCarryPolicy::kCarryLiveOnlyWaitMs + 600);
    EXPECT_FALSE(layer().priceScaleCurrent()) << "no recorded scale for ETH-USD";
    expectCarried(3'100, "applied from the live price after the wait");
    EXPECT_DOUBLE_EQ(view->maxPriceSpan(), 8192) << "the limit follows ETH's own price";
    // Consumed: later prices do not move the view.
    ugr->setLiveBook(bookWithTop(3'199, 3'201));
    wait(chart::PriceCarryPolicy::kCarryLiveOnlyWaitMs + 600);
    expectCarried(3'100, "consumed");
}

// The Now column (the live bucket) keeps its screen x and the bar width stays across
// timeframe and symbol switches (a view that is not following live, Now in view).
TEST_F(UgrGpu, NowColumnStaysPutAcrossTimeframeAndSymbolSwitches) {
    gpuOn();
    const auto *view = ugr->getViewState();
    const int64_t anchor = layer().liveAnchorMs();
    ASSERT_EQ(anchor, epoch + 4 * kHourMs);
    // 40 one-minute bars with the Now centre at 70% of the width.
    const int64_t start = anchor - minute / 2 - 28 * minute;
    ugr->view()->setViewport(start, start + 40 * minute, 99'900, 100'300);
    ASSERT_FALSE(ugr->view()->autoScrollEnabled());
    auto nowX = [&](int64_t tf) {
        const double centre = double((anchor + tf - 1) / tf * tf) - double(tf) / 2;
        return (centre - double(view->getVisibleTimeStart())) / timeSpan() * ugr->width();
    };
    auto barPx = [&](int64_t tf) { return ugr->width() * double(tf) / timeSpan(); };
    const double x0 = nowX(minute), bar0 = barPx(minute);
    EXPECT_NEAR(x0, 0.7 * 640, 1e-6);
    for (const int64_t tf : {5 * minute, 15 * minute, 60 * minute, minute}) {
        ugr->view()->setTimeframe(int(tf));
        EXPECT_NEAR(nowX(tf), x0, 0.5) << "Now column at tf " << tf;
        EXPECT_NEAR(barPx(tf), bar0, 1e-6) << "bar width at tf " << tf;
    }
    const int64_t s0 = view->getVisibleTimeStart(), e0 = view->getVisibleTimeEnd();
    ugr->setActiveSymbol("ETH-USD");
    EXPECT_EQ(view->getVisibleTimeStart(), s0) << "a symbol switch keeps the time window";
    EXPECT_EQ(view->getVisibleTimeEnd(), e0);
    ugr->setActiveSymbol("BTC-USD");
    EXPECT_EQ(view->getVisibleTimeStart(), s0);
}

// The time-axis double-click: the default view (initial span ending one padding past
// the live bucket, follow-live and auto price scale on) in one viewport change, from
// anywhere.
TEST_F(UgrGpu, TimeAxisResetGoesToTheDefaultView) {
    gpuOn(); // history, auto price scale off
    const auto *view = ugr->getViewState();
    const int64_t anchor = layer().liveAnchorMs();
    ASSERT_GT(anchor, 0);
    uint64_t v = view->getViewportVersion();
    ASSERT_TRUE(ugr->view()->resetView());
    EXPECT_EQ(view->getViewportVersion() - v, 1u);
    EXPECT_TRUE(ugr->view()->autoScrollEnabled());
    EXPECT_TRUE(ugr->view()->autoPriceScale());
    const double span = timeSpan();
    EXPECT_EQ(view->getVisibleTimeEnd(), anchor + std::max<int64_t>(minute, int64_t(span * 0.08)));
    // From a different zoom in the future: the same default view.
    ugr->view()->setViewport(epoch + 10 * kHourMs, epoch + 10 * kHourMs + 300 * minute, 99'000, 99'100);
    ASSERT_TRUE(ugr->view()->resetView());
    EXPECT_EQ(timeSpan(), span);
    EXPECT_EQ(view->getVisibleTimeEnd(), anchor + std::max<int64_t>(minute, int64_t(span * 0.08)));
}

// With auto fit enabled, the candle that starts before
// the view start and ends inside it is drawn (it was dropped: the slice selected by bar
// start, and the filter cut at the view start).
TEST_F(UgrGpu, CandleUnderTheLeftEdgeIsDrawn) {
    ugr->layers()->setHeatmapEnabled(false); // black background: only the candles draw
    // 40 columns of 16 px from the middle of a candle: half of the first is visible.
    const int64_t lo = viewLo + minute / 2;
    ugr->view()->setViewport(lo, lo + 40 * minute, 99'900, 100'300);
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int64_t t = viewLo; t < lo + 41 * minute; t += minute)
        bars.push_back({t, t + minute, 99'800, 100'400, 99'800, 100'400, 1.0, true, 0, false});
    buffer.applyHistory("BTC-USD", 60000, bars);
    ASSERT_TRUE(frames(3)) << error.toStdString(); // the chart publishes its mapping first
    auto *candles = new CandlestickOverlayItem(scene->window()->contentItem());
    candles->setSize(ugr->size());
    candles->setMappingProvider(ugr);
    candles->setCandleBuffer(&buffer);
    candles->setSymbol("BTC-USD");
    candles->setTimeframeMs(60000);
    ASSERT_TRUE(frames(5)) << error.toStdString();
    int lit = 0;
    for (int x = 0; x < 4; ++x) lit += image.pixel(x, 160) != qRgb(0, 0, 0);
    EXPECT_EQ(lit, 4) << "the left-edge candle's visible half is drawn";
    int second = 0;
    for (int x = 12; x < 20; ++x) second += image.pixel(x, 160) != qRgb(0, 0, 0);
    EXPECT_GT(second, 0) << "the next candle too (sanity)";
    delete candles;
}

// Recording availability only (no book, no trade, no API
// viewport): a time-only view from availability, the price from decoded data.
TEST_F(UgrGpu, ColdStartFromTheRecordingAlone) {
    ASSERT_TRUE(pumpOnRequest(15'000, [&] { return layer().settled(); })) << "never drew: " << error.toStdString();
    EXPECT_GT(ugr->getViewState()->getMinPrice(), 99'000);
    EXPECT_LT(ugr->getViewState()->getMaxPrice(), 101'000);
    EXPECT_GT(ugr->getViewState()->getVisibleTimeEnd(), epoch + 4 * kHourMs) << "at the recording's end";
}

// Heatmap gamma/contrast/floor reach the GPU palette.
TEST_F(UgrGpu, ToneChangesReachTheGpuPicture) {
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    ASSERT_TRUE(frames(2)) << error.toStdString();
    const QImage before = image;
    ugr->candles()->setHeatmapContrast(3.0);
    ugr->candles()->setHeatmapGamma(0.5);
    ASSERT_TRUE(frames(3)) << error.toStdString();
    int changed = 0;
    for (int y = 2; y < 320; y += 4)
        for (int x = 2; x < 640; x += 4) changed += image.pixel(x, y) != before.pixel(x, y);
    EXPECT_GT(changed, 1000) << "the tone mapping changed the picture";
}

// ---------------------------------------------------------------- smooth zoom (A2)
// Acceptance 1: every mouse wheel click changes the drawn zoom, in and out, from 16 px
// columns down to one column per pixel (the former zoom used x1.06 per notch: at 1-3 px
// cells 2-3 clicks stayed inside the step band and drew nothing). Price zooms with
// it (auto price scale off): every click moves the drawn rows as well.
TEST_F(UgrGpu, EveryWheelClickChangesTheDrawnZoom) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    ugr->getViewState()->setAutoPriceScale(false);
    ASSERT_TRUE(settle()) << error.toStdString();
    const double minCol = std::ceil(640.0 * minute / layer().maxTimeSpanMs() - 1e-9);
    int clicks = 0;
    for (const int direction : {+1, -1}) {
        for (int i = 0; i < (direction > 0 ? 4 : 14); ++i) {
            const auto before = drawn();
            ASSERT_FALSE(before.free);
            if (direction < 0 && before.colPx <= minCol) break; // one column per pixel
            notch(direction, {320, 160});
            EXPECT_TRUE(ugr->zoomGliding()) << "click " << clicks << ": the click starts a glide";
            ASSERT_TRUE(settle()) << error.toStdString();
            const auto after = drawn();
            SCOPED_TRACE(testing::Message() << "click " << clicks++ << " direction " << direction << " col "
                                            << before.colPx << " -> " << after.colPx << " row " << before.rowPx
                                            << "@" << before.tick << " -> " << after.rowPx << "@" << after.tick);
            EXPECT_FALSE(after.free) << "landed at rest";
            EXPECT_EQ(direction > 0, after.colPx > before.colPx);
            EXPECT_NE(after.colPx, before.colPx) << "every click changes the drawn columns";
            EXPECT_NE(after.pxPerPrice(), before.pxPerPrice()) << "and the drawn rows";
            EXPECT_EQ(direction > 0, after.pxPerPrice() > before.pxPerPrice());
            EXPECT_TRUE(whole(after.heightDev * after.tick / priceSpan())) << "the stored view is a whole-row rung";
            EXPECT_NEAR(640.0 * minute / timeSpan(), after.colPx, 1e-3) << "and a whole-column rung (whole ms)";
        }
    }
    EXPECT_GE(clicks, 12);
    EXPECT_EQ(drawn().colPx, int(minCol)) << "the zoom-out reached one column per pixel";
}

// Acceptance 2: the glide draws fractional frames with coverage and lands on whole
// rows and columns, edges on pixel edges; the landing frame is byte-identical to a rest
// render of the target view reached without a glide.
TEST_F(UgrGpu, AGlideLandsOnTheRestFrameOfItsTarget) {
    noLabels();
    manualZoomClock();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    auto *view = ugr->getViewState();
    view->setAutoPriceScale(false);
    ASSERT_TRUE(settle()) << error.toStdString();
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (qint64 t = viewLo - 20 * minute; t < viewHi + 20 * minute; t += minute)
        bars.push_back({t, t + minute, 100'000, 100'130, 99'980, 100'100, 1, true, 0, false});
    buffer.applyHistory("BTC-USD", 60000, bars);
    auto* candles = new CandlestickOverlayItem(scene->window()->contentItem());
    candles->setSize(ugr->size());
    candles->setMappingProvider(ugr);
    candles->setCandleBuffer(&buffer);
    candles->setSymbol("BTC-USD");
    candles->setTimeframeMs(60000);
    ASSERT_TRUE(frames(2)) << error.toStdString();
    const auto start = drawn();
    const qint64 s0 = view->getVisibleTimeStart(), e0 = view->getVisibleTimeEnd();
    const double p0 = view->getMinPrice(), p1 = view->getMaxPrice();
    const auto anchor0 = view->rasterAnchor();
    const QPointF at(211, 97);
    // The target, rendered at rest: the same click, its glide cut short by a view set.
    notch(1, at);
    const qint64 ts = view->getVisibleTimeStart(), te = view->getVisibleTimeEnd();
    const double tlo = view->getMinPrice(), thi = view->getMaxPrice();
    ugr->view()->setViewport(ts, te, tlo, thi); // lands at once (no glide)
    ASSERT_FALSE(ugr->zoomGliding());
    ASSERT_TRUE(settle()) << error.toStdString();
    const auto target = drawn();
    const QImage rest = image;
    ASSERT_FALSE(target.free);
    ASSERT_EQ(target.tick, start.tick) << "the fixture keeps the tick (no crossfade at the landing)";
    // Back to the start, then the same click with its glide.
    view->setRasterAnchor(anchor0.fracX, anchor0.fracY);
    ugr->view()->setViewport(s0, e0, p0, p1);
    ASSERT_TRUE(settle()) << error.toStdString();
    ASSERT_EQ(drawn().leftColIndex, start.leftColIndex);
    ASSERT_EQ(drawn().topRowIndex, start.topRowIndex);
    const qint64 t0 = clockMs;
    notch(1, at);
    ASSERT_EQ(view->getVisibleTimeStart(), ts) << "the same target";
    ASSERT_EQ(view->getMaxPrice(), thi);
    int blended = 0;
    for (qint64 ms = 0; ms < chart_raster::kZoomGlideMs; ms += 13) {
        ASSERT_TRUE(frameAt(t0 + ms)) << error.toStdString();
        const auto cam = drawn();
        EXPECT_TRUE(cam.free) << ms << " ms: a transition frame";
        EXPECT_TRUE(layer().tileStats().coverageBlend.load()) << ms << " ms: drawn with coverage";
        const auto* root = paintRoot(candles);
        ASSERT_TRUE(root);
        const auto* g = static_cast<const QSGGeometryNode*>(root->lastChild())->geometry();
        const auto* v = g->vertexDataAsColoredPoint2D();
        ASSERT_GT(g->vertexCount(), 0);
        const auto frame = ugr->currentFrameContext();
        const auto& mapping = frame.mapping;
        for (int i = 0; i < g->vertexCount(); i += 6) {
            const double bodyCentre = (double(v[i].x) + v[i+2].x) * 0.5;
            const qint64 t = std::llround((mapping.screenXToTime(bodyCentre) - minute * 0.5) / minute) * minute;
            const auto expected = bodyForFrame(frame, t, 100'000, 100'100);
            EXPECT_NEAR(v[i].x, expected.x.lo, 1e-4);
            EXPECT_NEAR(v[i+2].x, expected.x.hi, 1e-4);
            EXPECT_NEAR(v[i].y, expected.y.lo, 1e-4);
            EXPECT_NEAR(v[i+1].y, expected.y.hi, 1e-4);
        }
        blended += !whole(cam.colPxF) && !whole(cam.rowPxF);
    }
    EXPECT_GE(blended, 8) << "fractional rows and columns during the glide";
    ASSERT_TRUE(landGlide()) << error.toStdString();
    EXPECT_FALSE(ugr->zoomGliding()) << "landed";
    const auto landed = drawn();
    EXPECT_FALSE(landed.free) << "the landing frame is the rest camera";
    EXPECT_FALSE(layer().tileStats().coverageBlend.load()) << "floor() from the landing frame";
    EXPECT_EQ(landed.colPx, target.colPx);
    EXPECT_EQ(landed.rowPx, target.rowPx);
    EXPECT_EQ(landed.leftColIndex, target.leftColIndex) << "edges on the target's pixel edges";
    EXPECT_EQ(landed.topRowIndex, target.topRowIndex);
    EXPECT_EQ(landed.drawnStartMs, target.drawnStartMs);
    EXPECT_EQ(landed.drawnMaxPrice, target.drawnMaxPrice);
    EXPECT_TRUE(image == rest) << "the landing frame with candles is byte-identical to the rest render";
    delete candles;
}

// Acceptance 4: the content under the cursor stays within half a device pixel of it on
// every glide frame, zooming in and out, at several cursor positions.
TEST_F(UgrGpu, TheCursorAnchorHoldsOnEveryGlideFrame) {
    noLabels();
    manualZoomClock();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    ugr->getViewState()->setAutoPriceScale(false);
    ASSERT_TRUE(settle()) << error.toStdString();
    int checked = 0;
    for (const auto &[clicks, at] : {std::pair{1, QPointF(211, 97)}, {2, QPointF(37.5, 290)}, {-1, QPointF(600, 12)},
                                     {-2, QPointF(320, 160)}, {1, QPointF(5, 5)}}) {
        SCOPED_TRACE(testing::Message() << "clicks " << clicks << " at " << at.x() << "," << at.y());
        const auto before = ugr->currentTimeAxisMapping();
        const double t = before.screenXToTime(at.x()), p = before.screenYToPrice(at.y());
        const qint64 t0 = clockMs;
        notch(clicks, at);
        ASSERT_TRUE(ugr->zoomGliding());
        for (qint64 ms = 0; ms <= chart_raster::kZoomGlideMs + 1; ms += 10) {
            ASSERT_TRUE(frameAt(t0 + ms)) << error.toStdString();
            const auto mapping = ugr->currentTimeAxisMapping();
            const double dpr = drawn().dpr;
            EXPECT_LE(std::abs(mapping.timeToScreenX(t) - at.x()) * dpr, 0.5 + 1e-6) << ms << " ms: time";
            EXPECT_LE(std::abs(mapping.priceToScreenY(p) - at.y()) * dpr, 0.5 + 1e-6) << ms << " ms: price";
            ++checked;
        }
        ASSERT_FALSE(ugr->zoomGliding());
        ASSERT_TRUE(settle()) << error.toStdString();
    }
    EXPECT_EQ(checked, 5 * 14);
}

// Acceptance 5: clicks during a glide retarget it from what is drawn: the drawn scale
// only grows (no reverse jump), no frame repeats the previous one (no stall), and the
// glide lands three rungs on.
TEST_F(UgrGpu, RapidClicksRetargetMonotonically) {
    noLabels();
    manualZoomClock();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    ugr->getViewState()->setAutoPriceScale(false);
    ASSERT_TRUE(settle()) << error.toStdString();
    const auto start = drawn();
    const qint64 t0 = clockMs;
    std::vector<double> cols, rows;
    auto record = [&] {
        cols.push_back(drawn().colPxF);
        rows.push_back(drawn().pxPerPrice());
    };
    notch(1, {200, 100});
    for (qint64 ms = 0; ms <= 300; ms += 10) {
        if (ms == 40 || ms == 80) notch(1, {200, 100}); // two more clicks mid-glide
        ASSERT_TRUE(frameAt(t0 + ms)) << error.toStdString();
        record();
    }
    ASSERT_FALSE(ugr->zoomGliding());
    for (size_t i = 1; i < cols.size(); ++i) {
        EXPECT_GE(cols[i], cols[i - 1]) << "frame " << i << ": columns never shrink";
        EXPECT_GE(rows[i], rows[i - 1]) << "frame " << i << ": rows never shrink";
    }
    for (size_t i = 1; i < 18; ++i) EXPECT_GT(cols[i], cols[i - 1]) << "frame " << i << ": no stall while gliding";
    EXPECT_EQ(drawn().colPx, chart_raster::columnRung(start.colPx, 3, 1, 0)) << "three rungs on";
    EXPECT_FALSE(drawn().free);
}

// Acceptance 6: a trackpad pinch (the macOS native zoom gesture) zooms continuously
// while the fingers move, drawn with coverage; its end eases to the nearest rung. The
// same for a trackpad scroll (pixel deltas with scroll phases).
TEST_F(UgrGpu, APinchZoomsContinuouslyAndSettlesOnARung) {
    noLabels();
    manualZoomClock();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    ugr->getViewState()->setAutoPriceScale(false);
    ASSERT_TRUE(settle()) << error.toStdString();
    for (const bool native : {true, false}) {
        SCOPED_TRACE(native ? "native pinch" : "trackpad scroll");
        const QPointF at(250, 120);
        if (native) pinch(Qt::BeginNativeGesture, 0, at);
        else scroll(0, Qt::ScrollBegin, at);
        double last = drawn().colPxF, lastRows = drawn().pxPerPrice();
        int fractional = 0;
        for (int i = 0; i < 9; ++i) {
            const double step = native ? 0.037 : 48 * 0.0005; // a scroll: 0.0005 per angle unit
            if (native) pinch(Qt::ZoomNativeGesture, 0.037, at);
            else scroll(48, Qt::ScrollUpdate, at);
            ASSERT_TRUE(ugr->zoomGesturing());
            ASSERT_TRUE(frameAt(clockMs + 8)) << error.toStdString();
            const auto cam = drawn();
            EXPECT_TRUE(cam.free) << "event " << i << ": continuous";
            EXPECT_NEAR(cam.colPxF / last, 1 + step, 0.004) << "event " << i << ": the columns follow the fingers";
            EXPECT_NEAR(cam.pxPerPrice() / lastRows, 1 + step, 0.004) << "event " << i << ": and the rows";
            fractional += !whole(cam.colPxF);
            last = cam.colPxF;
            lastRows = cam.pxPerPrice();
        }
        EXPECT_GE(fractional, 8) << "fractional sizes while the fingers move";
        if (native) pinch(Qt::EndNativeGesture, 0, at);
        else scroll(0, Qt::ScrollEnd, at);
        EXPECT_FALSE(ugr->zoomGesturing());
        ASSERT_TRUE(ugr->zoomGliding()) << "the end eases to a rung";
        ASSERT_TRUE(landGlide()) << error.toStdString();
        EXPECT_FALSE(ugr->zoomGliding());
        const auto landed = drawn();
        EXPECT_FALSE(landed.free);
        EXPECT_LE(std::abs(landed.colPx - last), 0.5 + 1e-9) << "the nearest column rung";
        EXPECT_LE(std::abs(std::log(landed.pxPerPrice() / lastRows)), std::log((landed.rowPx + 1.0) / landed.rowPx))
            << "a nearby whole-row rung";
        EXPECT_NEAR(640.0 * minute / timeSpan(), landed.colPx, 1e-3);
        EXPECT_TRUE(whole(landed.heightDev * landed.tick / priceSpan()));
        ASSERT_TRUE(settle()) << error.toStdString();
    }
}

// Acceptance 7: a zoom-out click glide bins its whole extent once, at its start: the
// tiles of the start and target windows are the node's slots from the first glide
// frame on (no tile joins later) and bin work happens on at most one frame. The
// target's data is resident (the wider view was shown before), so only the extent
// decides when bins are needed.
TEST_F(UgrGpu, AClickGlideBinsItsExtentOnce) {
    noLabels();
    manualZoomClock();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    auto *view = ugr->getViewState();
    view->setAutoPriceScale(false);
    ASSERT_TRUE(settle()) << error.toStdString();
    const QPointF at(160, 160); // a quarter across: the zoom-out reaches a tile to the right
    const qint64 s0 = view->getVisibleTimeStart(), e0 = view->getVisibleTimeEnd();
    const double p0 = view->getMinPrice(), p1 = view->getMaxPrice();
    const auto anchor0 = view->rasterAnchor();
    const auto &st = layer().tileStats();
    const uint32_t startSlots = st.slotCount.load();
    // Warm the target's data: the zoomed-out view, then back.
    notch(-4, at);
    ASSERT_TRUE(settle()) << error.toStdString();
    const uint32_t targetSlots = st.slotCount.load();
    ASSERT_GT(targetSlots, startSlots) << "the target reaches more tiles than the start";
    view->setRasterAnchor(anchor0.fracX, anchor0.fracY);
    ugr->view()->setViewport(s0, e0, p0, p1);
    ASSERT_TRUE(settle()) << error.toStdString();
    ASSERT_EQ(st.slotCount.load(), startSlots);
    const uint64_t rebins0 = st.rebins.load(), made0 = st.binsMade.load();
    int framesThatBinned = 0;
    uint64_t lastRebins = rebins0, lastMade = made0;
    const qint64 t0 = clockMs;
    notch(-4, at);
    for (qint64 ms = 0; ms <= chart_raster::kZoomGlideMs + 1; ms += 10) {
        ASSERT_TRUE(frameAt(t0 + ms)) << error.toStdString();
        if (ugr->zoomGliding()) EXPECT_EQ(st.slotCount.load(), targetSlots) << ms << " ms: the glide's whole extent";
        const uint64_t r = st.rebins.load(), m = st.binsMade.load();
        framesThatBinned += (r != lastRebins || m != lastMade);
        lastRebins = r;
        lastMade = m;
    }
    ASSERT_FALSE(ugr->zoomGliding());
    EXPECT_LE(framesThatBinned, 1) << "rebins " << lastRebins - rebins0 << " bins made " << lastMade - made0;
    EXPECT_EQ(st.slotCount.load(), targetSlots);
}

// After a glide, rest frames use the reference shader: no coverage, the drawn
// camera of the rest view, and a click in and a click out about the same point return
// the same view byte for byte.
TEST_F(UgrGpu, RestFramesAfterAGlideAreTheRestRender) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    auto *view = ugr->getViewState();
    view->setAutoPriceScale(false);
    ASSERT_TRUE(settle()) << error.toStdString();
    const QPointF at(400, 200);
    notch(1, at); // the anchor at the cursor (a rest view about it)
    ASSERT_TRUE(settle()) << error.toStdString();
    const auto rest = drawn();
    const QImage before = image;
    const qint64 s = view->getVisibleTimeStart();
    const double hi = view->getMaxPrice();
    notch(1, at);
    ASSERT_TRUE(settle()) << error.toStdString();
    notch(-1, at);
    ASSERT_TRUE(settle()) << error.toStdString();
    ASSERT_TRUE(frames(3)) << error.toStdString();
    EXPECT_FALSE(layer().tileStats().coverageBlend.load()) << "no coverage at rest";
    const auto after = drawn();
    EXPECT_FALSE(after.free);
    EXPECT_EQ(after.colPx, rest.colPx);
    EXPECT_EQ(after.rowPx, rest.rowPx);
    EXPECT_EQ(after.leftColIndex, rest.leftColIndex);
    EXPECT_EQ(after.topRowIndex, rest.topRowIndex);
    EXPECT_LE(std::abs(view->getVisibleTimeStart() - s), 1) << "the same stored view (whole ms)";
    EXPECT_NEAR(view->getMaxPrice(), hi, 1e-9 * hi);
    EXPECT_TRUE(image == before) << "byte-identical to the rest render before the glides";
}

// Following live at
// DPR 1, 640 px, a 1m view of 5,303,573 ms (C = 7, the padding a hair under 49.5 px):
// the switch to 5m keeps the Now column exactly where it was drawn (0 px).
TEST_F(UgrGpu, FollowLiveTimeframeSwitchKeepsTheNowColumnExactly) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(pump(10'000, [&] { return layer().liveAnchorMs() > 0; })) << "the recording's availability";
    const int64_t anchor = layer().liveAnchorMs();
    const int64_t span = 5'303'573, liveEnd = (anchor + minute - 1) / minute * minute;
    const int64_t end = liveEnd + int64_t(double(span) * 0.08); // the follow-live padding (424,285 ms)
    ASSERT_EQ(end - liveEnd, 424'285);
    ugr->getViewState()->setRasterAnchor(1.0, 0.5);
    ugr->view()->setViewport(end - span, end, 99'900, 100'300);
    ugr->view()->enableAutoScroll(true);
    ASSERT_TRUE(frames(3)) << error.toStdString();
    ASSERT_TRUE(ugr->view()->autoScrollEnabled());
    ASSERT_EQ(drawn().colPx, 7);
    ASSERT_EQ(drawn().dpr, 1.0);
    auto nowCentre = [&](int64_t tf) { return double((anchor + tf - 1) / tf * tf) - double(tf) / 2; };
    const double x = ugr->currentTimeAxisMapping().timeToScreenX(nowCentre(minute));
    EXPECT_EQ(x, 587.5) << "W - C/2 - round(49.4999 px)";
    ugr->view()->setTimeframe(int(5 * minute));
    ASSERT_TRUE(frames(2)) << error.toStdString();
    EXPECT_TRUE(ugr->view()->autoScrollEnabled());
    ASSERT_EQ(drawn().colPx, 7);
    EXPECT_EQ(ugr->currentTimeAxisMapping().timeToScreenX(nowCentre(5 * minute)), x) << "the Now column moved";
    // Follow-live honors that end: no snap at the next update; a live step of one bucket
    // moves the picture by exactly one column.
    ugr->followLiveForTest(anchor);
    ASSERT_TRUE(frames(1)) << error.toStdString();
    EXPECT_EQ(ugr->currentTimeAxisMapping().timeToScreenX(nowCentre(5 * minute)), x) << "a follow update snapped";
    const double before = ugr->currentTimeAxisMapping().timeToScreenX(nowCentre(5 * minute));
    ugr->followLiveForTest(anchor + 5 * minute);
    ASSERT_TRUE(frames(1)) << error.toStdString();
    EXPECT_EQ(ugr->currentTimeAxisMapping().timeToScreenX(nowCentre(5 * minute)), before - 7) << "one column";
}

// Contract D: the kept end is a follow-live padding that later updates honor. A view
// whose end sat one drawn pixel behind the nominal padding (allowed while following)
// keeps its Now column across 1m -> 5m (C = 51 both), and the next follow update does
// not shift it (the nominal 5m padding is 8,229 ms more, beyond one drawn pixel).
TEST_F(UgrGpu, AKeptFollowLivePaddingIsHonoredByTheNextUpdate) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(pump(10'000, [&] { return layer().liveAnchorMs() > 0; })) << "the recording's availability";
    const int64_t anchor = layer().liveAnchorMs();
    const int64_t span = 754'735, liveEnd = (anchor + minute - 1) / minute * minute;
    const int64_t end = liveEnd + int64_t(double(span) * 0.08) - 1'177; // one drawn pixel behind
    ugr->view()->setViewport(end - span, end, 99'900, 100'300);
    ugr->view()->enableAutoScroll(true); // returns to the nominal live end
    ugr->getViewState()->setRasterAnchor(1.0, 0.5);
    ugr->getViewState()->setViewport(end - span, end, 99'900, 100'300); // following, one drawn pixel behind
    ASSERT_TRUE(ugr->view()->autoScrollEnabled());
    ASSERT_TRUE(frames(3)) << error.toStdString();
    ASSERT_EQ(drawn().colPx, 51);
    ugr->followLiveForTest(anchor);
    ASSERT_EQ(ugr->getViewState()->getVisibleTimeEnd(), end) << "follow-live keeps it (within one drawn pixel)";
    auto nowCentre = [&](int64_t tf) { return double((anchor + tf - 1) / tf * tf) - double(tf) / 2; };
    const double x = ugr->currentTimeAxisMapping().timeToScreenX(nowCentre(minute));
    ugr->view()->setTimeframe(int(5 * minute));
    ASSERT_TRUE(frames(2)) << error.toStdString();
    ASSERT_EQ(drawn().colPx, 51);
    EXPECT_EQ(ugr->currentTimeAxisMapping().timeToScreenX(nowCentre(5 * minute)), x) << "Now kept";
    const int64_t kept = ugr->getViewState()->getVisibleTimeEnd();
    ugr->followLiveForTest(anchor);
    ASSERT_TRUE(frames(1)) << error.toStdString();
    EXPECT_EQ(ugr->getViewState()->getVisibleTimeEnd(), kept) << "the next follow update shifted the kept end";
    EXPECT_EQ(ugr->currentTimeAxisMapping().timeToScreenX(nowCentre(5 * minute)), x);
}

// A price-only zoom keeps its stored time bounds and lands on whole rows of the
// explicit Manual $1 tick. Its 22 px drawn columns reach outside the stored minutes;
// the extra deep-only column cannot build $1 and is veiled, without changing the tick.
// ZoomTest.PriceOnlyPredictionUsesStoredTime checks the oracle's exact time bounds.
TEST_F(UgrGpu, APriceOnlyZoomPredictsTheTickOverTheStoredTime) {
    noLabels();
    auto manual = brightSettings();
    manual.showLabels = false;
    manual.manualTick = 100;
    ugr->setHeatmapChartSettings(manual, true);
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    auto *view = ugr->getViewState();
    view->setAutoPriceScale(false);
    const int64_t s = epoch + 120 * minute, e = epoch + 149 * minute;
    const double lo = 100'080.5, hi = lo + 320.0 / 35; // 35 px rows at $1
    for (const bool gesture : {false, true}) {
        SCOPED_TRACE(gesture ? "price axis drag" : "price axis click");
        view->setRasterAnchor(1.0, 0.5);
        ugr->view()->setViewport(s, e, lo, hi);
        ASSERT_TRUE(settle()) << error.toStdString();
        const auto before = drawn();
        ASSERT_EQ(before.colPx, 22);
        ASSERT_LT(before.drawnStartMs, double(s)) << "the drawn columns reach minute 119";
        ASSERT_EQ(layer().tickUnits(), 100) << "the explicit Manual tick is $1";
        ASSERT_EQ(layer().predictTickUnits({before.drawnStartMs, before.drawnEndMs, lo, hi}), 100)
            << "an unbuildable edge keeps the Manual tick";
        if (gesture) {
            for (int i = 0; i < 3; ++i) {
                ugr->view()->zoomPriceDrag(240, 160);
                ASSERT_TRUE(frames(1)) << error.toStdString();
            }
            ugr->view()->endZoomGesture();
        } else {
            ugr->view()->zoomPriceClicks(1, 160);
        }
        ASSERT_TRUE(settle()) << error.toStdString();
        const auto after = drawn();
        EXPECT_EQ(view->getVisibleTimeStart(), s) << "time did not zoom: its stored bounds stay";
        EXPECT_EQ(view->getVisibleTimeEnd(), e);
        EXPECT_EQ(after.tick, 1.0);
        EXPECT_GT(after.pxPerPrice(), before.pxPerPrice()) << "the click zoomed in";
        EXPECT_TRUE(whole(320.0 * after.tick / priceSpan())) << 320.0 * after.tick / priceSpan()
                                                             << " px rows: a rung at the tick drawn";
    }
}

// Glide contract: the glide's end is fixed at the click, at the tick and
// rung the click chose; the Manual floor tick for it commits only after the first frame
// proposed it. With the first frame 50, 60, 100, 130 or 200 ms after the click the
// drawn scale only grows, never passes the rung's, and lands on the rung (a first frame
// after the glide's end holds the end until the tick commits).
TEST_F(UgrGpu, AManualFloorCommitMidGlideKeepsTheGlideMonotonic) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    auto *view = ugr->getViewState();
    view->setAutoPriceScale(false);
    // Request $0.50 explicitly, including its normal veil on the recording's $1 grid.
    // Its floor can move $2.50 -> $2, whose non-integral ratio exposes the overshoot.
    auto manual = brightSettings();
    manual.showLabels = false;
    manual.manualTick = 50;
    ugr->setHeatmapChartSettings(manual, true);
    const int64_t s = epoch + 120 * minute, e = s + 4 * minute;
    auto wide = [&] { // a coarse Manual floor, then the start view
        view->setRasterAnchor(1.0, 0.5);
        ugr->view()->setViewport(s, e, 99'000, 101'000);
        return settle();
    };
    ASSERT_TRUE(wide()) << error.toStdString();
    view->setRasterAnchor(1.0, 0.5);
    ugr->view()->setViewport(s, e, 99'680, 100'320);
    ASSERT_TRUE(settle()) << error.toStdString();
    // Click in until the next click's rung changes the tick and the old tick would draw
    // the target with a larger scale than the rung's (the overshoot that reverses).
    chart_raster::RowRung target;
    double startLo = 0, startHi = 0, oldTick = 0;
    bool found = false;
    for (int i = 0; i < 16 && !found; ++i) {
        const auto cam = drawn();
        const double ap = cam.priceAtYDev(160 * cam.dpr);
        const chart_raster::RowRung current{cam.tick, cam.rowPx};
        target = chart_raster::rowRung(current, 1, cam.heightDev, view->minPriceSpan(), view->maxPriceSpan(),
                                       tickOver(view->getVisibleTimeStart(), view->getVisibleTimeEnd(), ap, 0.5));
        if (target.tick != current.tick && target.tick > 0) {
            const double span = cam.heightDev * target.tick / target.rowPx;
            const int oldRows = chart_raster::stepPixels(cam.heightDev * current.tick / span, current.rowPx);
            if (oldRows / current.tick > target.rowPx / target.tick * (1 + 1e-9)) {
                found = true;
                startLo = view->getMinPrice();
                startHi = view->getMaxPrice();
                oldTick = current.tick;
                break;
            }
        }
        ugr->view()->zoomPriceClicks(1, 160);
        ASSERT_TRUE(settle()) << error.toStdString();
    }
    ASSERT_TRUE(found) << "no zoom-in whose Manual floor change overshoots at the old tick";
    const double targetScale = target.rowPx / target.tick;
    manualZoomClock();
    for (const qint64 delay : {50, 60, 100, 130, 200}) {
        SCOPED_TRACE(testing::Message() << "first frame " << delay << " ms after the click");
        ASSERT_TRUE(wide()) << error.toStdString();
        view->setRasterAnchor(1.0, 0.5);
        ugr->view()->setViewport(s, e, startLo, startHi);
        ASSERT_TRUE(settle()) << error.toStdString();
        ASSERT_EQ(drawn().tick, oldTick);
        const qint64 t0 = clockMs;
        ugr->view()->zoomPriceClicks(1, 160);
        std::vector<double> scales;
        bool sawOldTick = false;
        for (qint64 ms = delay; ms <= delay + 3 * chart_raster::kZoomGlideMs; ms += 10) {
            ASSERT_TRUE(frameAt(t0 + ms)) << error.toStdString();
            scales.push_back(drawn().pxPerPrice());
            sawOldTick = sawOldTick || drawn().tick == oldTick;
            EXPECT_LE(scales.back(), targetScale * (1 + 1e-9)) << ms << " ms: past the rung";
            if (!ugr->priceGliding()) break;
        }
        ASSERT_FALSE(ugr->priceGliding()) << "landed";
        EXPECT_TRUE(sawOldTick) << "the first frame drew the old tick (the commit came later)";
        for (size_t i = 1; i < scales.size(); ++i)
            EXPECT_GE(scales[i], scales[i - 1] * (1 - 1e-12)) << "frame " << i << ": the drawn scale moved back";
        EXPECT_EQ(drawn().tick, target.tick);
        EXPECT_EQ(drawn().rowPx, target.rowPx);
        EXPECT_FALSE(drawn().free);
        EXPECT_LE(clockMs - t0, 2 * chart_raster::kZoomGlideMs + std::max<qint64>(delay, 10))
            << "landed by the cap (or the first frame after it)";
    }
}

// A move to a screen of another device pixel ratio mid-glide. The glide's
// start camera is put on the new surface: the content under the cursor stays within
// half a device pixel of it on every frame, before and after the change.
TEST_F(UgrGpu, ADevicePixelRatioChangeMidGlideKeepsTheAnchor) {
    noLabels();
    manualZoomClock();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    ugr->getViewState()->setAutoPriceScale(false);
    ASSERT_TRUE(settle()) << error.toStdString();
    const QPointF at(211, 97);
    const auto before = ugr->currentTimeAxisMapping();
    const double t = before.screenXToTime(at.x()), p = before.screenYToPrice(at.y());
    const qint64 t0 = clockMs;
    notch(1, at);
    int checked = 0;
    for (qint64 ms = 0; ms <= 3 * chart_raster::kZoomGlideMs; ms += 10) {
        if (ms == 40) {
            ASSERT_TRUE(scene->setDevicePixelRatio(2.0, &error)) << error.toStdString();
            emit scene->window()->screenChanged(scene->window()->screen());
            ASSERT_EQ(scene->window()->effectiveDevicePixelRatio(), 2.0);
        }
        ASSERT_TRUE(frameAt(t0 + ms)) << error.toStdString();
        const auto mapping = ugr->currentTimeAxisMapping();
        const double dpr = drawn().dpr;
        EXPECT_EQ(dpr, ms < 40 ? 1.0 : 2.0);
        EXPECT_LE(std::abs(mapping.timeToScreenX(t) - at.x()) * dpr, 0.5 + 1e-6) << ms << " ms: time";
        EXPECT_LE(std::abs(mapping.priceToScreenY(p) - at.y()) * dpr, 0.5 + 1e-6) << ms << " ms: price";
        ++checked;
        if (!ugr->zoomGliding()) break;
    }
    EXPECT_FALSE(ugr->zoomGliding());
    EXPECT_FALSE(drawn().free);
    EXPECT_GE(checked, 10);
}

// One wheel event applies at most four clicks and carries only a partial
// notch: eight notches, then one more, then one back is +4, +1, -1 (not +4, +4, +3). A
// partial notch carries only on its route and axes, and not across a reversal.
TEST_F(UgrGpu, TheWheelCarriesOnlyAPartialNotchPerRoute) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString(); // auto price scale off: the chart wheel zooms time and price
    auto *view = ugr->getViewState();
    const QPointF at(320, 160);
    const int c0 = drawn().colPx;
    wheelAngle(960, at); // eight notches in one event
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_EQ(drawn().colPx, chart_raster::columnRung(c0, 4, 1, 0)) << "four clicks";
    const int c01 = drawn().colPx;
    wheelAngle(120, at);
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_EQ(drawn().colPx, chart_raster::columnRung(c01, 1, 1, 0)) << "then one click, nothing left over";
    const int c1 = drawn().colPx;
    wheelAngle(-120, at);
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_EQ(drawn().colPx, chart_raster::columnRung(c1, -1, 1, 0)) << "then one click out, not three in";
    // Half notches on different routes and axes do not add up.
    uint64_t v = view->getViewportVersion();
    ugr->view()->zoomPriceWheel(60, 0, 0, 160); // the price axis
    wheelAngle(60, at);                 // the chart
    ugr->view()->zoomTimeWheel(60, 0, 0, 320);  // the time axis
    wheelAngle(60, at);                 // the chart again: one half notch carried
    EXPECT_EQ(view->getViewportVersion(), v) << "no click from half notches of other routes";
    // A reversal drops the partial notch: a full notch back is one click.
    const int c2 = drawn().colPx;
    wheelAngle(-120, at);
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_EQ(drawn().colPx, chart_raster::columnRung(c2, -1, 1, 0)) << "a full notch back after a half notch in";
}

// Batched notches walk the same rungs as single clicks (at small cells the
// one-pixel rule matters on every click).
TEST_F(UgrGpu, BatchedNotchesLandOnTheSingleClickRungs) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    auto *view = ugr->getViewState();
    view->setAutoPriceScale(false);
    auto manual = brightSettings();
    manual.showLabels = false;

    manual.manualTick = 1000; // $10: rows of a fixed tick
    ugr->setHeatmapChartSettings(manual, true);
    ASSERT_TRUE(settle()) << error.toStdString();
    const QPointF at(320, 160);
    for (const auto &[startCols, startRows, clicks] : {std::tuple{320.0, 2.0, 4}, {160.0, 1.0, 3}, {80.0, 3.0, 2}}) {
        SCOPED_TRACE(testing::Message() << startCols << " columns, " << startRows << " px rows, " << clicks << " clicks");
        auto reset = [&] {
            const double span = 320.0 * 10 / startRows;
            view->setRasterAnchor(0.5, 0.5);
            ugr->view()->setViewport(viewLo, viewLo + int64_t(startCols) * minute, 100'000 - span / 2, 100'000 + span / 2);
            return settle();
        };
        ASSERT_TRUE(reset()) << error.toStdString();
        const auto start = drawn();
        for (int i = 0; i < clicks; ++i) {
            notch(1, at);
            ASSERT_TRUE(settle()) << error.toStdString();
        }
        const auto single = drawn();
        ASSERT_TRUE(reset()) << error.toStdString();
        ASSERT_EQ(drawn().colPx, start.colPx);
        ASSERT_EQ(drawn().rowPx, start.rowPx);
        notch(clicks, at);
        ASSERT_TRUE(settle()) << error.toStdString();
        EXPECT_EQ(drawn().colPx, single.colPx) << "batched columns";
        EXPECT_EQ(drawn().rowPx, single.rowPx) << "batched rows";
        EXPECT_GT(single.colPx, start.colPx + clicks - 1) << "every click at least a pixel";
    }
}

// Contract D: following live, a timeframe switch whose 1 ms/px or 1 px/column cap
// changes the column width re-lays out at the nominal live end of the new timeframe
// (no preservation), and follow-live does not shift right after. Astra's cases at
// 8,000 device px: 4 columns of 1m (C = 2,000) to 1s (C capped to 1,000), and back.
TEST_F(UgrGpu, FollowLiveSwitchThatChangesTheColumnWidthLaysOutAtTheNominalEnd) {
    noLabels();
    ugr->setSize(QSizeF(8000, 320)); // wider than the scene: only the mapping matters here
    gpuOn();
    ASSERT_TRUE(pump(10'000, [&] { return layer().liveAnchorMs() > 0; })) << "the recording's availability";
    const int64_t anchor = layer().liveAnchorMs();
    const int64_t tradeMs = anchor - minute + 17321;
    liveTradeAt(tradeMs);
    auto liveEnd = [&](int64_t tf) {
        return tf < minute ? chart::LiveEdge::bucketEnd(tradeMs, tf) : (anchor + tf - 1) / tf * tf;
    };
    auto nominalEnd = [&](int64_t tf, int64_t span) {
        return liveEnd(tf) + std::max<int64_t>(tf, int64_t(double(span) * 0.08));
    };
    auto nowX = [&](int64_t tf) {
        return ugr->currentTimeAxisMapping().timeToScreenX(double(liveEnd(tf)) - double(tf) / 2);
    };
    const int64_t second = 1000;
    for (const auto &[fromTf, toTf, fromC, toC] : {std::tuple{minute, second, 2000, 1000},
                                                    {second, minute, 1000, 2000}}) {
        SCOPED_TRACE(testing::Message() << fromTf << " ms -> " << toTf << " ms");
        ugr->view()->setTimeframe(int(fromTf));
        const int64_t span = 4 * fromTf;
        ugr->getViewState()->setRasterAnchor(1.0, 0.5);
        ugr->view()->setViewport(nominalEnd(fromTf, span) - span, nominalEnd(fromTf, span), 99'900, 100'300);
        ugr->view()->enableAutoScroll(true);
        ASSERT_TRUE(frames(3)) << error.toStdString();
        ASSERT_TRUE(ugr->view()->autoScrollEnabled());
        ASSERT_EQ(drawn().colPx, fromC);
        ugr->view()->setTimeframe(int(toTf));
        ASSERT_TRUE(frames(2)) << error.toStdString();
        ASSERT_EQ(drawn().colPx, toC) << "the cap changed the column width";
        const int64_t toSpan = timeSpan();
        const int64_t end = ugr->getViewState()->getVisibleTimeEnd();
        EXPECT_EQ(end, nominalEnd(toTf, toSpan)) << "the nominal live end of the new timeframe";
        const double padPx = double(end - liveEnd(toTf)) * toC / double(toTf);
        EXPECT_EQ(nowX(toTf), 8000.0 - padPx - toC / 2.0) << "Now at the nominal placement";
        if (toTf == second) liveTradeAt(tradeMs + 1); // accepted, but the same trade bucket
        else ugr->followLiveForTest(anchor);
        EXPECT_EQ(ugr->getViewState()->getVisibleTimeEnd(), end) << "no follow-live shift right after";
    }
}

TEST_F(UgrGpu, NoTradeMinuteToSecondKeepsEndUntilTheFirstTrade) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(pump(10'000, [&] { return layer().liveAnchorMs() > 0; })) << "the recording's availability";
    const int64_t anchor = layer().liveAnchorMs();
    const int64_t minuteEnd = anchor + minute;
    ugr->view()->setViewport(minuteEnd - 4 * minute, minuteEnd, 99'900, 100'300);
    ugr->view()->enableAutoScroll(true);
    ugr->view()->setTimeframe(1000);
    ASSERT_TRUE(frames(2)) << error.toStdString();
    EXPECT_EQ(ugr->getViewState()->getVisibleTimeEnd(), minuteEnd);
    const int64_t span = timeSpan(), tradeMs = anchor - minute + 17321;
    liveTradeAt(tradeMs);
    ASSERT_TRUE(frames(2)) << error.toStdString();
    const int64_t expectedEnd = chart::LiveEdge::bucketEnd(tradeMs, 1000) +
                               std::max<int64_t>(1000, int64_t(double(span) * 0.08));
    EXPECT_EQ(ugr->getViewState()->getVisibleTimeEnd(), expectedEnd);
    EXPECT_EQ(timeSpan(), span);
    liveTradeAt(tradeMs + 1);
    EXPECT_EQ(ugr->getViewState()->getVisibleTimeEnd(), expectedEnd);
}

// A drag released before the target's Manual floor tick commits. The price
// glide's end is at the predicted tick ($2 rows) while the frame still draws the old one;
// the pan commit is solved against that end, so the landed view is the undragged one
// moved by exactly the dragged 160 device px, with no rebase and the same landing time.
TEST_F(UgrGpu, APanReleasedBeforeThePredictedTickCommitsMovesTheEndExactly) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    auto *view = ugr->getViewState();
    view->setAutoPriceScale(false);
    auto manual = brightSettings();
    manual.showLabels = false;
    manual.manualTick = 50; // $0.50; the Manual floor changes independently of the reference default
    ugr->setHeatmapChartSettings(manual, true);
    const int64_t s = epoch + 120 * minute, e = s + 4 * minute;
    auto wide = [&] {
        view->setRasterAnchor(1.0, 0.5);
        ugr->view()->setViewport(s, e, 99'000, 101'000);
        return settle();
    };
    // $0.50 is below one pixel in this window. The floor holds $2.50 (1 px),
    // then a click targets $2 (2 px). The old tick would round that target to 3 px,
    // overshooting its scale until the tick commits. A pan must translate the end.
    const double startLo = 99'680, startHi = 100'320, oldTick = 2.5, clickY = 310;
    ASSERT_TRUE(wide()) << error.toStdString();
    view->setRasterAnchor(1.0, 0.5);
    ugr->view()->setViewport(s, e, startLo, startHi);
    ASSERT_TRUE(settle()) << error.toStdString();
    ASSERT_EQ(drawn().tick, oldTick);
    ASSERT_EQ(drawn().rowPx, 1);
    const auto cam0 = drawn();
    const chart_raster::RowRung target = chart_raster::rowRung(
        {cam0.tick, cam0.rowPx}, 1, cam0.heightDev, view->minPriceSpan(), view->maxPriceSpan(),
        tickOver(s, e, cam0.priceAtYDev(clickY * cam0.dpr), clickY / 320));
    ASSERT_EQ(target, (chart_raster::RowRung{2.0, 2}));
    ASSERT_EQ(chart_raster::stepPixels(320.0 * oldTick / (320.0 * 2 / 2), 1), 3)
        << "the old tick draws the target at 3 px (1.2 px/$), past the target's 1 px/$";
    manualZoomClock();
    struct Landed { chart_raster::RasterCamera cam; qint64 ms = -1; int rebases = 0; };
    auto run = [&](bool drag) {
        Landed out;
        if (!wide()) return out;
        view->setRasterAnchor(1.0, 0.5);
        ugr->view()->setViewport(s, e, startLo, startHi);
        if (!settle() || drawn().tick != oldTick) return out;
        const qint64 t0 = clockMs;
        const int rebases = ugr->glideRebasesForTest();
        ugr->view()->zoomPriceClicks(1, clickY);
        if (drag) { // before any frame: the predicted tick is pending
            ugr->view()->beginPanAt(320, 60);
            ugr->view()->updatePanAt(320, 220); // 160 px down
            ugr->view()->endPanAt();
        }
        for (qint64 ms = 50; ms <= 400; ms += 10) {
            if (!frameAt(t0 + ms)) return out;
            if (!ugr->priceGliding()) {
                out.ms = ms;
                break;
            }
        }
        out.cam = drawn();
        out.rebases = ugr->glideRebasesForTest() - rebases;
        return out;
    };
    const Landed plain = run(false), dragged = run(true);
    ASSERT_GE(plain.ms, 0) << error.toStdString();
    ASSERT_GE(dragged.ms, 0) << error.toStdString();
    EXPECT_EQ(dragged.cam.tick, target.tick);
    EXPECT_EQ(dragged.cam.rowPx, target.rowPx);
    EXPECT_EQ(dragged.cam.topRowIndex, plain.cam.topRowIndex + 160) << "the end moved by exactly the dragged 160 px";
    EXPECT_EQ(dragged.rebases, 0) << "the release is a translation, not a retarget";
    EXPECT_EQ(dragged.ms, plain.ms) << "the glide timing is unchanged";
}

// The padding a timeframe switch kept lives only as long as its
// placement. 1m, 4 columns (C = 160) following at the nominal padding; one Right step
// (24 s, still following); 5m keeps the Now column (420 s of padding); follow off and on
// returns to the nominal end (300 s), and the next unchanged live update leaves it there
// (the kept 420 s would have shifted it by a whole bucket, 160 px).
TEST_F(UgrGpu, AReturnToLiveEndsTheKeptFollowPadding) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(pump(10'000, [&] { return layer().liveAnchorMs() > 0; })) << "the recording's availability";
    const int64_t anchor = layer().liveAnchorMs();
    const int64_t liveEnd = (anchor + minute - 1) / minute * minute;
    ugr->getViewState()->setRasterAnchor(1.0, 0.5);
    ugr->view()->setViewport(liveEnd + minute - 4 * minute, liveEnd + minute, 99'900, 100'300);
    ugr->view()->enableAutoScroll(true);
    ASSERT_TRUE(frames(3)) << error.toStdString();
    ASSERT_EQ(drawn().colPx, 160);
    ugr->view()->panRight();
    ASSERT_TRUE(ugr->view()->autoScrollEnabled()) << "a Right step keeps following";
    ASSERT_EQ(ugr->getViewState()->getVisibleTimeEnd(), liveEnd + minute + 24'000);
    ugr->view()->setTimeframe(int(5 * minute));
    ASSERT_TRUE(frames(2)) << error.toStdString();
    ASSERT_EQ(drawn().colPx, 160);
    const int64_t liveEnd5 = (anchor + 5 * minute - 1) / (5 * minute) * (5 * minute);
    ASSERT_EQ(ugr->getViewState()->getVisibleTimeEnd() - liveEnd5, 420'000) << "the Now column kept";
    ugr->view()->enableAutoScroll(false);
    ugr->view()->enableAutoScroll(true);
    const int64_t nominal = ugr->getViewState()->getVisibleTimeEnd();
    ASSERT_EQ(nominal - liveEnd5, 5 * minute) << "back at the nominal live end";
    ugr->followLiveForTest(anchor);
    EXPECT_EQ(ugr->getViewState()->getVisibleTimeEnd(), nominal) << "the next live update moved it";
}

TEST_F(UgrGpu, AutoPriceFitGlidesStraightToItsSolvedRange) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    CandleSeriesBuffer buffer;
    const int64_t centre = epoch + 2 * kHourMs + 15 * minute;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int i = -60; i < 60; ++i) {
        const double r = 8 + 7 * std::max(std::abs(i), std::abs(i + 1));
        const int64_t t = centre + i * minute;
        bars.push_back({t, t + minute, 100150, 100150 + r, 100150 - r, 100150, 1, true, 0, false});
    }
    buffer.applyHistory("BTC-USD", 60000, bars);
    ugr->setCandleBuffer(&buffer);
    ugr->view()->setViewport(centre - 2 * minute, centre + 2 * minute, 100120, 100180);
    ugr->view()->setAutoPriceScale(true);
    ASSERT_TRUE(settle()) << error.toStdString();
    manualZoomClock();
    auto* v = ugr->getViewState();
    for (int i = 0; i < 18; ++i) {
        SCOPED_TRACE(i);
        if (i < 16) ugr->view()->zoomClicks(i < 8 ? -1 : 1, 320, 160);
        else {
            ugr->view()->zoomContinuous(i == 16 ? .2 : 5.0, 320, 160, true, false);
            ugr->view()->endZoomGesture();
        }
        const auto version = v->getViewportVersion();
        const double lo = v->getMinPrice(), hi = v->getMaxPrice();
        const auto predicted = layer().predictTickUnits({double(v->getVisibleTimeStart()),
                                                        double(v->getVisibleTimeEnd()), lo, hi});
        const int rebases = ugr->glideRebasesForTest();
        const qint64 startClock = clockMs;
        for (int ms = 10; ms <= 300; ms += 10) {
            ASSERT_TRUE(frameAt(startClock + ms)) << error.toStdString();
            EXPECT_EQ(v->getViewportVersion(), version);
            EXPECT_DOUBLE_EQ(v->getMinPrice(), lo);
            EXPECT_DOUBLE_EQ(v->getMaxPrice(), hi);
        }
        EXPECT_FALSE(ugr->zoomGliding());
        EXPECT_EQ(ugr->glideRebasesForTest(), rebases);
        EXPECT_EQ(layer().tickUnits(), predicted);
        EXPECT_NEAR(drawn().drawnMinPrice, lo, 1e-8);
        EXPECT_NEAR(drawn().drawnMaxPrice, hi, 1e-8);
    }
    // New extrema at rest and in flight must use that same raw-basis decision.
    int revision = 0;
    for (bool inFlight : {false, true}) {
        if (inFlight) {
            // Restore the deep candle window so the click changes the price end,
            // not just time: the revision must exercise an active price glide.
            buffer.applyUpdate("BTC-USD", 60000,
                {centre, centre + minute, 100150, 100165, 100143, 100150, 1, false, 0, false}, ++revision, false);
            ugr->view()->setViewport(centre - 2 * minute, centre + 2 * minute, v->getMinPrice(), v->getMaxPrice());
            const auto resetClock = clockMs;
            for (int ms = 10; ms <= 300; ms += 10) ASSERT_TRUE(frameAt(resetClock + ms));
            ugr->view()->zoomClicks(-1, 320, 160);
            ASSERT_TRUE(ugr->priceGliding());
        }
        const auto version = v->getViewportVersion();
        const int rebases = ugr->glideRebasesForTest();
        const double high = inFlight ? 100650 : 100350;
        buffer.applyUpdate("BTC-USD", 60000,
            {centre, centre + minute, 100150, high, 100143, 100150, 1, false, 0, false}, ++revision, false);
        EXPECT_EQ(v->getViewportVersion(), version + 1);
        const double lo = v->getMinPrice(), hi = v->getMaxPrice();
        const qint64 startClock = clockMs;
        for (int ms = 10; ms <= 300; ms += 10) {
            ASSERT_TRUE(frameAt(startClock + ms)) << error.toStdString();
            EXPECT_EQ(v->getViewportVersion(), version + 1);
            EXPECT_EQ(v->getMinPrice(), lo);
            EXPECT_EQ(v->getMaxPrice(), hi);
        }
        EXPECT_EQ(ugr->glideRebasesForTest(), rebases + int(inFlight));
    }
    ugr->setCandleBuffer(nullptr);
}

// A3 / Astra r4: use a scripted availability edge so return-to-live actually
// lands on the IDENTICAL keyed window. This helper exercises production placement
// and follow code both without QRhi and in the native GPU fixture.
void identicalReturnToLive(UnifiedGridRenderer& chart, const std::function<void()>& frame) {
    FakeChunkTransport* transport = nullptr;
    heatmap::HeatmapDataService service([&](QObject*) -> heatmap::ChunkTransport* {
        transport = new FakeChunkTransport;
        return transport;
    }, heatmap::HeatmapBudgets{}, [](heatmap::ChunkTransport& t) { static_cast<FakeChunkTransport&>(t).goOnline(); });
    const int64_t L = (epoch + 4 * kHourMs) / (5 * minute) * (5 * minute);
    auto live = [&](int64_t end) {
        heatmap::ChunkAvailability a;
        a.symbol = "BTC-USD";
        a.chunkWireVersion = heatmap::kChunkWireVersion;
        for (const auto& source : heatmap::kChunkSources) {
            protocol::chunkwire::SourceInfo info;
            info.id = source.id;
            info.levels.push_back({minute, kHourMs, end, L - kHourMs, end - minute});
            a.sources.push_back(info);
        }
        service.onData([&] { transport->push(a); });
        service.onData([] {}); // drain the fetcher's queued availability callback
    };
    chart.setHeatmapService(&service);
    chart.setSize({640, 320});
    chart.view()->setTimeframe(int(minute));
    chart.setActiveSymbol("BTC-USD");
    live(L);
    chart.view()->setViewport(L + minute - 10 * minute, L + minute, 99900, 100300);
    chart.view()->enableAutoScroll(true);
    frame();
    auto* view = chart.getViewState();
    ASSERT_EQ(chart.rasterCameraNow(false).colPx, 64);
    chart.view()->panRight();
    ASSERT_EQ(view->getVisibleTimeEnd(), L + 2 * minute);
    ASSERT_TRUE(chart.view()->autoScrollEnabled());
    chart.view()->setTimeframe(int(5 * minute));
    frame();
    ASSERT_EQ(chart.rasterCameraNow(false).colPx, 64);
    ASSERT_EQ(view->getVisibleTimeEnd(), L + 10 * minute);
    const auto placement = view->placementVersion();
    const auto start = view->getVisibleTimeStart(), end = view->getVisibleTimeEnd();
    chart.view()->enableAutoScroll(false);
    live(L + 5 * minute);
    ASSERT_EQ(chart.gpuHeatmapLayer()->liveAnchorMs(), L + 5 * minute);
    chart.view()->enableAutoScroll(true);
    ASSERT_EQ(view->getVisibleTimeStart(), start);
    ASSERT_EQ(view->getVisibleTimeEnd(), end);
    EXPECT_GT(view->placementVersion(), placement);
    chart.followLiveForTest(L + 5 * minute);
    EXPECT_EQ(view->getVisibleTimeEnd(), end) << "stale 600s padding would jump 64px";
    chart.followLiveForTest(L + 10 * minute);
    EXPECT_EQ(view->getVisibleTimeEnd(), end + 5 * minute) << "next bucket uses nominal 300s padding";
    chart.setHeatmapService(nullptr);
}

TEST(HeatmapChartPortCpu, DetachedTickAuthorityIsSafe) {
    UnifiedGridRenderer chart;
    chart::HeatmapChartPort port{chart, *chart.gpuHeatmapLayer()};
    ASSERT_TRUE(port.attached());
    port.detach();
    ASSERT_FALSE(port.attached());
    port.chooseTickForView({1000, 2000, 100, 140});
    port.noteRaster(8, 20, 8.0);
    EXPECT_DOUBLE_EQ(port.tickPrice(), 0.0);
}

TEST(UgrPlacementCpu, AnIdenticalReturnToLiveInvalidatesKeptPadding) {
    UnifiedGridRenderer chart;
    identicalReturnToLive(chart, [] {});
}

TEST_F(UgrGpu, AnIdenticalReturnToLiveInvalidatesKeptPadding) {
    identicalReturnToLive(*ugr, [&] { EXPECT_TRUE(frames(2)) << error.toStdString(); });
}

// CPU integration uses the real chart, candle buffer, layer and asynchronous
// controller over the synthetic recording. Only QRhi drawing is absent.
class CpuZoomChart : public UnifiedGridRenderer {
public:
    using UnifiedGridRenderer::updatePaintNode;
    using UnifiedGridRenderer::updatePolish;
};
class CountingPriceAxisModel : public PriceAxisModel {
public:
    int calculations = 0;
protected:
    void calculateTicks() override {
        ++calculations;
        PriceAxisModel::calculateTicks();
    }
};

TEST(UgrCpu, CameraSourceSignalsRecalculateAxis) {
    CpuZoomChart chart;
    chart.setSize({640, 320});
    chart.view()->setViewport(1000, 2000, 100, 140);
    CountingPriceAxisModel axis;
    axis.setTarget(&chart);
    ASSERT_GT(axis.calculations, 0);
    const int initial = axis.calculations;
    chart.rasterChanged();
    EXPECT_EQ(axis.calculations, initial + 1);
    chart.view()->heatmapTickSizeChanged();
    EXPECT_EQ(axis.calculations, initial + 2);
}

class UgrZoomCpu : public testing::Test {
protected:
    CpuZoomChart chart;
    CandleSeriesBuffer candles;
    qint64 clock = 0;
    const int64_t centre = epoch + 2 * kHourMs + 15 * minute;
    void SetUp() override {
        chart.setSize({640, 320});
        chart.setHeatmapService(&lab::LabData::instance().service());
        chart.setActiveSymbol("BTC-USD");
        chart.view()->setTimeframe(int(minute));
        auto settings = brightSettings();
        settings.showLabels = false;
        settings.manualTick = 100; // $1; wide fits exercise the Manual one-pixel floor
        chart.setHeatmapChartSettings(settings, true);
        chart.setZoomClockForTest([&] { return clock; });
        std::vector<CandleSeriesBuffer::CandleBar> bars;
        for (int i = -60; i < 60; ++i) {
            const double radius = 8 + 7 * std::max(std::abs(i), std::abs(i + 1));
            const int64_t t = centre + i * minute;
            bars.push_back({t, t + minute, 100150, 100150 + radius, 100150 - radius, 100150, 1, true, 0, false});
        }
        candles.applyHistory("BTC-USD", 60000, bars);
        chart.setCandleBuffer(&candles);
        chart.view()->setViewport(centre - 20 * minute, centre + 20 * minute, 99800, 100500);
        ASSERT_TRUE(waitFor([&] {
            const auto snapshot = chart.gpuHeatmapLayer()->snapshot();
            return snapshot && !snapshot->resolution.columns.empty() && !snapshot->spans.empty() &&
                   std::all_of(snapshot->spans.begin(), snapshot->spans.end(),
                               [](const auto& span) { return span.complete; }) && chart.view()->heatmapTickSize() > 0;
        })) << "the tick policy must see loaded resolution, not a pending empty snapshot";
        chart.view()->setViewport(centre - 2 * minute, centre + 2 * minute, 100120, 100180);
        chart.view()->setAutoPriceScale(true);
        for (int i = 0; i < 6; ++i) frame();
    }
    void TearDown() override {
        chart.setCandleBuffer(nullptr);
        chart.setHeatmapService(nullptr);
    }
    void frame() {
        auto* v = chart.getViewState();
        chart.gpuHeatmapLayer()->chooseTickForView({double(v->getVisibleTimeStart()), double(v->getVisibleTimeEnd()),
                                                  v->getMinPrice(), v->getMaxPrice()});
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        clock += 10;
        chart.updatePolish();
    }
    bool waitFor(const std::function<bool()>& done) {
        QElapsedTimer timer;
        timer.start();
        do { frame(); } while (!done() && timer.elapsed() < 10000);
        return done();
    }
    void checkSettle() {
        auto* v = chart.getViewState();
        const auto version = v->getViewportVersion();
        const double lo = v->getMinPrice(), hi = v->getMaxPrice();
        const auto predicted = chart.gpuHeatmapLayer()->predictTickUnits(
            {double(v->getVisibleTimeStart()), double(v->getVisibleTimeEnd()), lo, hi});
        const int rebases = chart.glideRebasesForTest();
        ASSERT_TRUE(waitFor([&] { return !chart.zoomGliding(); }));
        EXPECT_EQ(chart.gpuHeatmapLayer()->tickUnits(), predicted);
        EXPECT_EQ(v->getViewportVersion(), version) << "commit must not refit the solved range";
        EXPECT_DOUBLE_EQ(v->getMinPrice(), lo);
        EXPECT_DOUBLE_EQ(v->getMaxPrice(), hi);
        EXPECT_EQ(chart.glideRebasesForTest(), rebases);
        const auto cam = chart.rasterCameraNow(false);
        EXPECT_NEAR(cam.drawnMinPrice, lo, 1e-8);
        EXPECT_NEAR(cam.drawnMaxPrice, hi, 1e-8);
        EXPECT_NEAR(320 * cam.tick / (hi - lo), cam.rowPx, 1e-8);
    }
};

TEST_F(UgrZoomCpu, LiveChangedFitsOnceAndRefitsWithoutFollowShift) {
    FakeChunkTransport *transport = nullptr;
    heatmap::HeatmapDataService service([&](QObject *) -> heatmap::ChunkTransport * { return transport = new FakeChunkTransport; }, {}, [](heatmap::ChunkTransport &t) { static_cast<FakeChunkTransport &>(t).goOnline(); });
    chart.setHeatmapService(&service);
    auto *v = chart.getViewState();
    v->setAutoPriceScale(false);
    v->setViewport(centre - 3 * minute, centre + minute, 100120, 100180);
    v->enableAutoScroll(false);
    heatmap::ChunkAvailability availability;
    availability.symbol = "BTC-USD";
    availability.chunkWireVersion = heatmap::kChunkWireVersion;
    protocol::chunkwire::SourceInfo source;
    source.id = "hmc2.deep";
    source.latestGrid = protocol::chunkwire::GridInfo{};
    source.latestGrid->priceScale = 100;
    source.levels.push_back({minute, kHourMs, centre, epoch, centre - minute});
    availability.sources.push_back(source);
    service.onData([&] { transport->push(availability); });
    auto *layer = chart.gpuHeatmapLayer();
    // Replacing the service clears the drawn tick but preserves Manual memory.
    // Deliver the new snapshot without rendering: a subscription can become ready
    // after a frame's tick selection, so it is not a tick-commit barrier.
    const auto ready = [&] {
        bool subscribed = false;
        service.onData([&] { subscribed = !transport->liveRequests.empty(); });
        return subscribed && layer->priceScaleCurrent();
    };
    QElapsedTimer startup;
    startup.start();
    while (!ready() && startup.elapsed() < 10'000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    ASSERT_TRUE(ready());
    ASSERT_EQ(layer->manualTickUnits(), 100);
    ASSERT_EQ(layer->tickUnits(), 0) << "the replacement service has not had a render sync yet";
    frame(); // Select from the new snapshot and deliver the queued tick commit.
    auto live = std::make_shared<heatmap::ChunkFrame>();
    live->kind = heatmap::ChunkKind::LiveColumn;
    live->key = {"BTC-USD", source.id, minute, centre / kHourMs * kHourMs};
    live->state = {false, centre, 1};
    live->columns = {"BTC-USD", "deep", minute, centre - 4 * minute, centre + minute, {}, {}};
    for (qint64 t = live->columns.startMs; t < live->columns.endMs; t += minute) {
        heatmap::NativeColumn column;
        column.grid = {1, 100, 100};
        column.baseRow = 99900;
        column.observedMs = minute;
        column.coverage[0] = {{99900, 100500, minute}};
        column.coverage[1] = column.coverage[0];
        column.entries = {{0, recording::encodeSize(3)}};
        live->columns.columns.push_back({t, minute, t >= centre ? recording::kProvisional : 0u, {std::move(column)}});
    }
    live->columns.scannedRanges = {{live->columns.startMs, live->columns.endMs}};
    EXPECT_FALSE(layer->hasCurrentResolution()) << "the fixture must still be waiting for live resolution";
    EXPECT_EQ(layer->tickUnits(), 100) << "the remembered Manual tick can draw before live resolution arrives";
    service.onData([&] { transport->replyLive(transport->liveRequests.back().id, live); });
    ASSERT_TRUE(waitFor([&] {
        return layer->liveOpenEndMs() == centre + minute && layer->hasCurrentResolution() && layer->tickUnits() > 0;
    }));
    v->setViewport(centre - 4 * minute, centre, 100120, 100180);
    // Prime the live revision while auto fit is off, then measure the actual connections.
    layer->liveChanged();
    v->enableAutoScroll(true);
    v->setAutoPriceScale(true);
    auto &fitter = chart.view()->controller().priceFitter();
    const auto before = fitter.autoPriceFitRevision();
    layer->liveChanged();
    EXPECT_EQ(fitter.autoPriceFitRevision() - before, 1);
    ASSERT_GT(v->getVisibleTimeEnd(), centre);
    const auto end = v->getVisibleTimeEnd();
    const double high = v->getMaxPrice();
    const bool blocked = candles.blockSignals(true);
    candles.applyUpdate("BTC-USD", 60000,
                        {centre, centre + minute, 100150, 100350, 100130, 100150, 1, false, 0, false}, 1, false);
    candles.blockSignals(blocked);
    const auto beforeRefit = fitter.autoPriceFitRevision();
    layer->liveChanged();
    EXPECT_EQ(fitter.autoPriceFitRevision() - beforeRefit, 1);
    EXPECT_EQ(v->getVisibleTimeEnd(), end);
    EXPECT_GT(v->getMaxPrice(), high);
    chart.setHeatmapService(nullptr);
}

TEST(UgrTickCpu, ManualTickCommitsFromFirstSnapshot) {
    heatmap::gpu::HeatmapGpuLayer layer;
    const heatmap::gpu::ViewWindow view{double(epoch + 2 * kHourMs), double(epoch + 3 * kHourMs),
                                        100120, 100180};
    layer.setSymbol("BTC-USD");
    layer.setTimeframeMs(minute);
    auto settings = layer.settings();

    settings.manualTick = 500;
    layer.setSettings(settings, true);
    std::vector<int64_t> committed;
    QObject::connect(&layer, &heatmap::gpu::HeatmapGpuLayer::tickChanged, &layer,
                     [&] { committed.push_back(layer.tickUnits()); });
    bool scripted = false;
    QObject::connect(&layer, &heatmap::gpu::HeatmapGpuLayer::snapshotChanged, &layer, [&] {
        if (scripted || !layer.hasCurrentResolution()) return;
        scripted = true;
        layer.chooseTickForView(view);
        QCoreApplication::sendPostedEvents(&layer, QEvent::MetaCall);
    });
    layer.setSurface(640, 320, 1);
    layer.setView(view, true);
    layer.setService(&lab::LabData::instance().service());
    layer.setActive(true);
    QElapsedTimer elapsed;
    elapsed.start();
    while ((!scripted || committed.empty()) && elapsed.elapsed() < 10'000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    ASSERT_TRUE(scripted);
    ASSERT_EQ(committed.size(), 1u);
    EXPECT_EQ(committed.front(), 500);
    layer.setService(nullptr);
}

TEST(UgrTickCpu, ManualTickNeverCarriesAcrossSymbolOrTimeframe) {
    heatmap::gpu::HeatmapGpuLayer layer;
    const heatmap::gpu::ViewWindow view{double(epoch + 2 * kHourMs), double(epoch + 3 * kHourMs),
                                        100120, 100180};
    layer.setSymbol("ETH-USD");
    layer.setTimeframeMs(minute);
    layer.setSurface(640, 320, 1);
    layer.setView(view, true);
    auto settings = layer.settings();

    settings.manualTick = 2000;
    layer.setSettings(settings);
    heatmap::ManualTickMemory memory;
    ASSERT_TRUE(memory.set("ETH-USD", minute, 500));
    layer.setTickMemory(memory);
    std::vector<int64_t> announced;
    QObject::connect(&layer, &heatmap::gpu::HeatmapGpuLayer::tickChanged, &layer,
                     [&] { announced.push_back(layer.tickUnits()); });
    layer.setService(&lab::LabData::instance().service());
    layer.setActive(true);
    const auto pump = [&](int64_t wantedTf) {
        QElapsedTimer elapsed;
        elapsed.start();
        while (!layer.hasCurrentResolution() && elapsed.elapsed() < 10'000)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (!layer.hasCurrentResolution()) return false;
        EXPECT_EQ(layer.tfMs(), wantedTf);
        layer.chooseTickForView(view);
        QCoreApplication::sendPostedEvents(&layer, QEvent::MetaCall);
        return true;
    };
    layer.setSymbol("BTC-USD");
    layer.setView(view, true);
    EXPECT_EQ(layer.manualTickUnits(), 0);
    EXPECT_EQ(layer.tickUnits(), 0);
    EXPECT_FALSE(layer.manualTickLocked());
    heatmap::gpu::HeatmapTileNode::Frame firstFallbackFrame;
    ASSERT_TRUE(layer.prepareFrame(firstFallbackFrame, QRectF(0, 0, 640, 320), view));
    EXPECT_EQ(firstFallbackFrame.tickUnits, 0);
    layer.setReferencePrice(100000);
    ASSERT_TRUE(pump(minute));
    const auto firstSnapshot = layer.snapshot();
    ASSERT_TRUE(firstSnapshot);
    const int64_t referencePreset = 1000; // referenceTickFor(100000) is $10
    ASSERT_GT(referencePreset, 0);
    EXPECT_EQ(layer.tickUnits(), referencePreset);
    EXPECT_FALSE(layer.tickMemory().get("BTC-USD", minute));
    EXPECT_TRUE(layer.manualTickLocked());
    const heatmap::gpu::ViewWindow zoomed{view.timeLoMs + minute, view.timeLoMs + 2 * minute, 100140, 100145};
    layer.chooseTickForView(zoomed);
    QCoreApplication::sendPostedEvents(&layer, QEvent::MetaCall);
    EXPECT_EQ(layer.tickUnits(), referencePreset);
    EXPECT_EQ(layer.predictTickUnits(zoomed), referencePreset);
    EXPECT_FALSE(layer.tickMemory().get("BTC-USD", minute));
    layer.setSettings(settings, true);
    layer.chooseTickForView(view);
    QCoreApplication::sendPostedEvents(&layer, QEvent::MetaCall);
    ASSERT_EQ(layer.tickUnits(), 2000);
    EXPECT_TRUE(layer.manualTickLocked());

    layer.setSymbol("ETH-USD");
    EXPECT_EQ(layer.manualTickUnits(), 500);
    EXPECT_EQ(layer.tickUnits(), 0);
    EXPECT_EQ(layer.predictTickUnits(view), 0);
    layer.chooseTickForView(view);
    EXPECT_EQ(layer.tickUnits(), 0);
    heatmap::gpu::HeatmapTileNode::Frame firstSymbolFrame;
    ASSERT_TRUE(layer.prepareFrame(firstSymbolFrame, QRectF(0, 0, 640, 320), view));
    EXPECT_EQ(firstSymbolFrame.tickUnits, 0);
    ASSERT_FALSE(announced.empty());
    EXPECT_EQ(announced.back(), 0);

    layer.setSymbol("BTC-USD");
    EXPECT_EQ(layer.manualTickUnits(), 2000);
    EXPECT_EQ(layer.tickUnits(), 0);
    layer.setView(view, true);
    ASSERT_TRUE(pump(minute));
    EXPECT_EQ(layer.tickUnits(), 2000);

    layer.setReferencePrice(100000);
    layer.setTimeframeMs(5 * minute);
    EXPECT_EQ(layer.manualTickUnits(), 0);
    EXPECT_EQ(layer.tickUnits(), 0);
    EXPECT_FALSE(layer.manualTickLocked());
    EXPECT_EQ(layer.predictTickUnits(view), 0);
    heatmap::gpu::HeatmapTileNode::Frame firstTimeframeFrame;
    ASSERT_TRUE(layer.prepareFrame(firstTimeframeFrame, QRectF(0, 0, 640, 320), view));
    EXPECT_EQ(firstTimeframeFrame.tickUnits, 0);
    ASSERT_TRUE(pump(5 * minute));
    const auto snapshot = layer.snapshot();
    ASSERT_TRUE(snapshot);
    const int64_t defaultPreset = 1000;
    ASSERT_GT(defaultPreset, 0);
    EXPECT_EQ(layer.tickUnits(), defaultPreset);
    EXPECT_EQ(layer.manualTickUnits(), defaultPreset);
    EXPECT_TRUE(layer.manualTickLocked());
    EXPECT_FALSE(layer.tickMemory().get("BTC-USD", 5 * minute));

    layer.setTimeframeMs(minute);
    EXPECT_EQ(layer.manualTickUnits(), 2000);
    EXPECT_EQ(layer.tickUnits(), 0);
    ASSERT_TRUE(pump(minute));
    EXPECT_EQ(layer.tickUnits(), 2000);
    layer.setService(nullptr);
}

TEST(UgrTickCpu, TinyWithoutMemoryHoldsItsReferenceTick) {
    heatmap::gpu::HeatmapGpuLayer layer;
    const heatmap::gpu::ViewWindow view{double(epoch + 2 * kHourMs), double(epoch + 3 * kHourMs),
                                        0.000009, 0.000011};
    layer.setSymbol("TINY-USD");
    layer.setReferencePrice(0.00001);
    layer.setTimeframeMs(minute);
    layer.setSurface(640, 320, 1);
    layer.setView(view, true);
    auto settings = layer.settings();

    layer.setSettings(settings);
    layer.setService(&lab::LabData::instance().service());
    layer.setActive(true);
    QElapsedTimer elapsed;
    elapsed.start();
    while (!layer.hasCurrentResolution() && elapsed.elapsed() < 10'000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    ASSERT_TRUE(layer.hasCurrentResolution());
    layer.chooseTickForView(view);
    QCoreApplication::sendPostedEvents(&layer, QEvent::MetaCall);
    const int64_t held = layer.tickUnits();
    ASSERT_GT(held, 0);
    EXPECT_TRUE(layer.manualTickLocked());
    EXPECT_FALSE(layer.tickMemory().get("TINY-USD", minute));
    const heatmap::gpu::ViewWindow zoomed{view.timeLoMs, view.timeLoMs + minute, 0.0000099, 0.0000101};
    layer.chooseTickForView(zoomed);
    QCoreApplication::sendPostedEvents(&layer, QEvent::MetaCall);
    EXPECT_EQ(layer.tickUnits(), held);
    EXPECT_EQ(layer.predictTickUnits(zoomed), held);
    layer.setService(nullptr);
}

TEST(UgrTickCpu, VisibleLiquidityUsesCurrentCellsOutsideTheColourWindow) {
    heatmap::gpu::HeatmapGpuLayer layer;
    const heatmap::gpu::ViewWindow view{double(epoch + 2 * kHourMs), double(epoch + 2 * kHourMs + 10 * minute),
                                        100'000, 100'180};
    layer.setSymbol("BTC-USD");
    layer.setTimeframeMs(minute);
    layer.setSurface(640, 320, 1);
    layer.setView(view, true);
    auto settings = layer.settings();

    settings.manualTick = 100;
    settings.sensitivityMin = 0.4;
    settings.sensitivityMax = 0.5;
    layer.setSettings(settings, true);
    layer.setService(&lab::LabData::instance().service());
    layer.setActive(true);
    QElapsedTimer elapsed;
    elapsed.start();
    while (!layer.visibleLiquidityRange().valid && elapsed.elapsed() < 10'000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (!layer.hasCurrentResolution()) continue;
        layer.chooseTickForView(view);
        QCoreApplication::sendPostedEvents(&layer, QEvent::MetaCall);
        if (layer.tickUnits() == 100) {
            heatmap::gpu::HeatmapTileNode::Frame frame;
            layer.prepareFrame(frame, QRectF(0, 0, 640, 320), view);
        }
    }
    const auto range = layer.visibleLiquidityRange();
    ASSERT_TRUE(range.valid);
    const auto labels = layer.controller()->cellQuery()->latestLabels();
    ASSERT_TRUE(labels);
    double expectedLo = std::numeric_limits<double>::infinity(), expectedHi = 0;
    const auto &key = labels->key;
    const double tick = heatmap::fromUnits(key.tickUnits, key.priceScale);
    for (uint32_t y = 0; y < key.rows; ++y) {
        const double bin = double(key.firstBin) + double(key.rows - 1 - y);
        if ((bin + 1) * tick <= view.priceLo || bin * tick >= view.priceHi) continue;
        for (uint32_t x = 0; x < key.columns; ++x) {
            const double bucket = double(key.firstBucket) + double(x);
            if ((bucket + 1) * minute <= view.timeLoMs || bucket * minute >= view.timeHiMs) continue;
            const auto &cell = labels->cells[size_t(y) * key.columns + x];
            if (heatmap::tiles::cellState(cell.word) != heatmap::tiles::kCellValid || cell.value <= 0) continue;
            expectedLo = std::min(expectedLo, cell.value);
            expectedHi = std::max(expectedHi, cell.value);
        }
    }
    EXPECT_DOUBLE_EQ(range.lo, expectedLo);
    EXPECT_DOUBLE_EQ(range.hi, expectedHi);
    EXPECT_LT(range.lo, settings.sensitivityMin);
    EXPECT_GT(range.hi, settings.sensitivityMax);
    // Tick brightness: the ends are at the reference tick (the sensitivity's terms). A
    // reference price of 5,000 makes Tref $0.5, so these $1 cells divide by 2^k.
    layer.setReferencePrice(5'000);
    ASSERT_DOUBLE_EQ(layer.referenceTick(), 0.5);
    const double factor = heatmap::gpu::tickSizeFactor(1.0, layer.drawStyle().tick);
    EXPECT_NEAR(factor, std::pow(2.0, heatmap::gpu::tickBrightnessExponent()), 1e-12);
    const auto scaled = layer.visibleLiquidityRange();
    ASSERT_TRUE(scaled.valid);
    EXPECT_DOUBLE_EQ(scaled.lo, expectedLo / factor);
    EXPECT_DOUBLE_EQ(scaled.hi, expectedHi / factor);
    layer.setSymbol("TINY-USD");
    EXPECT_FALSE(layer.visibleLiquidityRange().valid);
    layer.setService(nullptr);
}

// Exercise the chart QWheelEvent and the same C++ axis entries called by QML,
// without QRhi. Fixed Manual ticks make the one-rung assertion independent of Auto.
class UgrWheelCpu : public UgrZoomCpu {
protected:
    enum Route { Chart, TimeAxis, PriceAxis };
    void pointer(QEvent::Type type, QPointF at, quint64 stamp=0) {
        QMouseEvent e(type, at, at, type==QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                      type==QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
        e.setTimestamp(stamp);
        QCoreApplication::sendEvent(&chart,&e);
    }
    void resetWheelView() {
        auto settings = brightSettings();

        settings.manualTick = 1000; // $10
        chart.setHeatmapChartSettings(settings, true);
        chart.view()->setAutoPriceScale(false);
        chart.view()->setViewport(centre - 20 * minute, centre + 20 * minute, 99950, 100350);
        for (int i = 0; i < 6; ++i) frame();
        ASSERT_FALSE(chart.zoomGliding());
        ASSERT_FALSE(chart.zoomGesturing());
    }
    void wheel(Route route, int angle, int pixels = 0, Qt::ScrollPhase phase = Qt::NoScrollPhase,
               Qt::MouseEventSource source = Qt::MouseEventNotSynthesized,
               QInputDevice::DeviceType type = QInputDevice::DeviceType::Mouse) {
        if (route == Chart) {
            const QPointingDevice device("wheel test", 123, type, QPointingDevice::PointerType::Generic,
                                         QInputDevice::Capability::Position, 1, 0);
            QWheelEvent event({320, 160}, {320, 160}, {0, pixels}, {0, angle}, Qt::NoButton,
                              Qt::NoModifier, phase, false, source, &device);
            QCoreApplication::sendEvent(&chart, &event);
            EXPECT_TRUE(event.isAccepted());
        } else if (route == TimeAxis) {
            chart.view()->zoomTimeWheel(angle, pixels, int(phase), 320);
        } else {
            chart.view()->zoomPriceWheel(angle, pixels, int(phase), 160);
        }
    }
    void expectOneRung(Route route, int direction, const chart_raster::RasterCamera& before) {
        auto* v = chart.getViewState();
        const int col = route == PriceAxis ? before.colPx : chart_raster::columnRung(before.colPx, direction, 1, 0);
        const auto row = route == TimeAxis ? chart_raster::RowRung{before.tick, before.rowPx} :
            chart_raster::rowRung({before.tick, before.rowPx}, direction, 320,
                                 v->minPriceSpan(), v->maxPriceSpan(), [&](double) { return before.tick; });
        EXPECT_EQ(double(v->getVisibleTimeEnd() - v->getVisibleTimeStart()), 640.0 * minute / col);
        EXPECT_NEAR(v->getMaxPrice() - v->getMinPrice(), 320 * row.tick / row.rowPx, 1e-8);
        EXPECT_FALSE(chart.zoomGesturing());
        EXPECT_FALSE(chart.gestureSettlePending()) << "a notch must never arm the nearest-rung settle";
        EXPECT_TRUE(chart.zoomGliding());
        ASSERT_TRUE(waitFor([&] { return !chart.zoomGliding(); }));
        const auto landed = chart.rasterCameraNow(false);
        EXPECT_EQ(landed.colPx, col);
        EXPECT_EQ(landed.rowPx, row.rowPx);
        EXPECT_DOUBLE_EQ(landed.tick, row.tick);
    }
};

TEST_F(UgrWheelCpu, StrokeFollowsMovingCameraFromPressThroughCommit) {
    resetWheelView();
    std::unique_ptr<QSGNode> root(chart.updatePaintNode(nullptr,nullptr));
    auto* foreground = root->firstChild()->nextSibling();
    const int idle = foreground->childCount();
    const double start = chart.currentTimeAxisMapping().screenXToTime(160);
    pointer(QEvent::MouseButtonPress,{160,100});
    chart.view()->setViewport(centre - 18*minute,centre + 22*minute,99950,100350);
    ASSERT_TRUE(waitFor([&] {
        chart.updatePaintNode(root.get(),nullptr);
        return foreground->childCount()>idle;
    }));
    auto* mesh = dynamic_cast<QSGGeometryNode*>(foreground->firstChild());
    ASSERT_TRUE(mesh);
    const double origin = chart.currentTimeAxisMapping().timeToScreenX(start);
    ASSERT_GT(std::abs(origin-160),5);
    EXPECT_NEAR(mesh->geometry()->vertexDataAsColoredPoint2D()->x,origin-6,.01);
    pointer(QEvent::MouseMove,{250,100});
    chart.view()->setViewport(centre - 17*minute,centre + 23*minute,99950,100350);
    chart.updatePaintNode(root.get(),nullptr);
    const double expected = chart.currentTimeAxisMapping().timeToScreenX(start);
    EXPECT_NEAR(mesh->geometry()->vertexDataAsColoredPoint2D()->x,expected,.01);
    pointer(QEvent::MouseButtonRelease,{400,100});
    chart.updatePaintNode(root.get(),nullptr);
    EXPECT_NEAR(mesh->geometry()->vertexDataAsColoredPoint2D()->x,expected,.01);
    EXPECT_NEAR(mesh->geometry()->vertexDataAsColoredPoint2D()[2].x,400,.01);
}

TEST_F(UgrWheelCpu, QueuedEarlyMoveWinsOverAlreadyDisplayedHoldCue) {
    resetWheelView();
    std::unique_ptr<QSGNode> root(chart.updatePaintNode(nullptr,nullptr));
    auto* foreground = root->firstChild()->nextSibling();
    const int idle = foreground->childCount();
    pointer(QEvent::MouseButtonPress,{100,100},1000);
    ASSERT_TRUE(waitFor([&] {
        chart.updatePaintNode(root.get(),nullptr);
        return foreground->childCount()>idle;
    }));
    pointer(QEvent::MouseMove,{210,100},1020);
    EXPECT_TRUE(chart.getViewState()->isDragging());
    pointer(QEvent::MouseButtonRelease,{280,100},1080);
    EXPECT_FALSE(chart.getViewState()->isDragging());
}

TEST_F(UgrWheelCpu, WheelAndNativeEventsPreserveHeldPan) {
    resetWheelView();
    pointer(QEvent::MouseButtonPress,{100,100},1000);
    pointer(QEvent::MouseMove,{140,100},1020);
    auto* v = chart.getViewState();
    ASSERT_TRUE(v->isDragging());
    wheel(Chart,120);
    EXPECT_TRUE(v->isDragging());
    QNativeGestureEvent begin(Qt::BeginNativeGesture, QPointingDevice::primaryPointingDevice(),2,
                              {320,160},{320,160},{320,160},0,{},0);
    QCoreApplication::sendEvent(&chart,&begin);
    EXPECT_TRUE(v->isDragging());
    chart.view()->setTimeframe(int(5*minute));
    EXPECT_TRUE(v->isDragging());
    const auto before = v->getPanVisualOffset();
    pointer(QEvent::MouseMove,{280,100},1050);
    EXPECT_NE(v->getPanVisualOffset(),before);
    pointer(QEvent::MouseButtonRelease,{280,100},1080);
    EXPECT_FALSE(v->isDragging());
}

TEST_F(UgrWheelCpu, ReseedingPriceRejectsHeldStrokeEvenIfReadyBeforeRelease) {
    resetWheelView();
    std::unique_ptr<QSGNode> root(chart.updatePaintNode(nullptr,nullptr));
    auto* foreground = root->firstChild()->nextSibling();
    const int idle = foreground->childCount();
    auto& flags = chart.view()->controller().flags();
    flags.reseedPrice = true;
    pointer(QEvent::MouseButtonPress,{100,100},1000);
    flags.markPriceKnown();
    QElapsedTimer elapsed;
    elapsed.start();
    ASSERT_TRUE(waitFor([&] { return elapsed.elapsed()>340; }));
    pointer(QEvent::MouseMove,{210,100},1420);
    pointer(QEvent::MouseButtonRelease,{280,100},1480);
    chart.updatePaintNode(root.get(),nullptr);
    EXPECT_EQ(foreground->childCount(),idle);
}

TEST_F(UgrWheelCpu, DrawingDraftControlsReopenAndRollbackInterruptedDrag) {
    resetWheelView();
    std::unique_ptr<QSGNode> root(chart.updatePaintNode(nullptr,nullptr));
    auto* editor=qobject_cast<chart::DrawingEditor*>(chart.view()->drawings());
    ASSERT_TRUE(editor);
    pointer(QEvent::MouseButtonPress,{100,100},1000);
    pointer(QEvent::MouseMove,{260,100},1350);
    pointer(QEvent::MouseButtonRelease,{400,100},1400);
    ASSERT_TRUE(editor->state()["open"].toBool());
    ASSERT_GT(editor->remaining(),0);
    editor->hover(true);
    const auto fraction=editor->remaining();
    editor->advanceTime(1500);
    EXPECT_EQ(editor->remaining(),fraction);
    editor->hover(false);
    const auto panel=editor->panel();
    editor->invoke("choose",int(chart::DrawingTool::Ink));
    EXPECT_EQ(editor->panel(),panel);
    editor->invoke("choose",int(chart::DrawingTool::Line));
    editor->invoke("color",3);
    editor->invoke("weight");
    editor->invoke("favorite");
    EXPECT_NE(editor->state()["favorites"].toInt(),0);
    editor->invoke("accept");
    EXPECT_TRUE(editor->state().isEmpty());
    pointer(QEvent::MouseButtonPress,{250,100},1500);
    pointer(QEvent::MouseButtonRelease,{250,100},1530);
    EXPECT_TRUE(editor->state()["editing"].toBool());
    EXPECT_EQ(editor->remaining(),-1);
    EXPECT_EQ(editor->state()["color"].toInt(),3);
    EXPECT_TRUE(editor->state()["heavy"].toBool());
    const auto before=editor->state();
    pointer(QEvent::MouseButtonPress,{100,100},1700);
    pointer(QEvent::MouseMove,{150,150},1720);
    EXPECT_TRUE(editor->state().isEmpty());
    wheel(Chart,120);
    EXPECT_EQ(editor->state(),before);
    pointer(QEvent::MouseButtonRelease,{150,150},1750);
    EXPECT_EQ(editor->state(),before);
    editor->invoke("lock");
    editor->invoke("remove");
    EXPECT_TRUE(editor->state()["locked"].toBool());
    editor->invoke("cancel");
    EXPECT_TRUE(editor->state().isEmpty());
}

TEST_F(UgrWheelCpu, CandleMagnetReadsCurrentFeedAndOnlyResnapsCompletedHandles) {
    resetWheelView();
    std::unique_ptr<QSGNode> root(chart.updatePaintNode(nullptr,nullptr));
    auto* editor=qobject_cast<chart::DrawingEditor*>(chart.view()->drawings());
    ASSERT_TRUE(editor);
    const auto m=chart.currentTimeAxisMapping();
    ASSERT_EQ(m.appendMs,minute);
    const auto a=chart::projectDrawing(m,{double(centre-5*minute+minute/2),100150});
    const auto z=chart::projectDrawing(m,{double(centre+5*minute+minute/2),100150});
    QString notice;
    QObject::connect(editor,&chart::DrawingEditor::magnetResult,editor,[&](QString s){notice=s;});
    pointer(QEvent::MouseButtonPress,a+QPointF(0,4),1000);
    pointer(QEvent::MouseButtonRelease,z+QPointF(0,-4),1400);
    ASSERT_TRUE(editor->state()["open"].toBool());
    EXPECT_FALSE(editor->state()["magnet"].toBool());
    const auto original=editor->state();
    editor->invoke("accept");
    pointer(QEvent::MouseButtonPress,(a+z)/2,1500);
    pointer(QEvent::MouseButtonRelease,(a+z)/2,1510);
    ASSERT_TRUE(editor->state()["editing"].toBool());
    auto rejected=[&] {
        editor->invoke("magnet");
        EXPECT_TRUE(notice.contains("unavailable")) << notice.toStdString();
        EXPECT_TRUE(editor->state()["magnet"].toBool());
        EXPECT_EQ(editor->state()["move"],original["move"]);
        editor->invoke("magnet");
    };
    rejected(); // Layer hidden or line style.
    editor->setProperty("candleSymbol","ETH-USD");
    rejected();
    editor->setProperty("candleSymbol","BTC-USD");
    auto& controller=chart.view()->controller();
    controller.flags().reseedPrice=true;
    rejected();
    controller.flags().reseedPrice=false;
    chart.setCandleBuffer(nullptr);
    rejected();
    chart.setCandleBuffer(&candles);
    chart.view()->setTimeframe(300000);
    rejected(); // The last synchronized camera still describes one-minute bars.
    chart.view()->setTimeframe(int(minute));
    editor->invoke("magnet");
    ASSERT_TRUE(notice.contains("both")) << notice.toStdString();
    EXPECT_EQ(editor->state()["move"].toDouble(),0);
    editor->invoke("accept");
    const auto combo=QKeySequence(QKeySequence::Undo)[0];
    QKeyEvent undo(QEvent::KeyPress,combo.key(),combo.keyboardModifiers());
    ASSERT_TRUE(editor->key(undo));
    pointer(QEvent::MouseButtonPress,(a+z)/2,1700);
    pointer(QEvent::MouseButtonRelease,(a+z)/2,1710);
    EXPECT_FALSE(editor->state()["magnet"].toBool());
    EXPECT_EQ(editor->state()["move"],original["move"]);
    editor->invoke("magnet");
    notice.clear();
    pointer(QEvent::MouseButtonPress,a,1800);
    pointer(QEvent::MouseButtonRelease,a+QPointF(0,6),1810);
    EXPECT_TRUE(notice.contains("one")) << notice.toStdString();
    EXPECT_EQ(editor->state()["move"].toDouble(),0);
    notice.clear();
    pointer(QEvent::MouseButtonPress,(a+z)/2,1900);
    pointer(QEvent::MouseButtonRelease,(a+z)/2+QPointF(0,5),1910);
    EXPECT_TRUE(notice.isEmpty());
    editor->invoke("magnet");
    EXPECT_FALSE(editor->state()["magnet"].toBool());
    pointer(QEvent::MouseButtonPress,a+QPointF(0,5),2000);
    pointer(QEvent::MouseButtonRelease,a,2010);
    EXPECT_NE(editor->state()["move"].toDouble(),0);
}

TEST_F(UgrWheelCpu, SameBodyTapNeverCommitsNewOrLockedDraft) {
    resetWheelView();
    std::unique_ptr<QSGNode> root(chart.updatePaintNode(nullptr,nullptr));
    auto* editor=qobject_cast<chart::DrawingEditor*>(chart.view()->drawings());
    ASSERT_TRUE(editor);
    auto tap=[&] {
        pointer(QEvent::MouseButtonPress,{210,100},1600);
        pointer(QEvent::MouseButtonRelease,{210,100},1620);
    };
    pointer(QEvent::MouseButtonPress,{100,100},1000);
    pointer(QEvent::MouseButtonRelease,{400,100},1400);
    editor->advanceTime(1200);
    const auto remaining=editor->remaining();
    tap();
    EXPECT_EQ(editor->remaining(),remaining);
    editor->invoke("cancel");
    tap();
    EXPECT_TRUE(editor->state().isEmpty());
    pointer(QEvent::MouseButtonPress,{100,100},2000);
    pointer(QEvent::MouseButtonRelease,{400,100},2400);
    editor->invoke("accept");
    tap();
    editor->invoke("lock");
    tap();
    editor->invoke("cancel");
    tap();
    ASSERT_TRUE(editor->state()["editing"].toBool());
    EXPECT_FALSE(editor->state()["locked"].toBool());
}

TEST_F(UgrWheelCpu, PositionConversionClearsRiskInteriorOnlyAfterHoverEnds) {
    resetWheelView();
    std::unique_ptr<QSGNode> root(chart.updatePaintNode(nullptr,nullptr));
    chart::DrawingMailbox box;
    box.select("BTC-USD");
    box.camera=box.pressCamera=chart.currentTimeAxisMapping();
    box.preview={{{800,200},0},{{400,500},350}};
    box.finishStroke();
    ASSERT_TRUE(box.draft);
    QQuickItem item;
    item.setSize({1058,900});
    chart::DrawingEditor editor(item,box);
    editor.sync({400,500},true);
    const auto before=editor.panel();
    ASSERT_EQ(before.topLeft(),QPoint(412,512));
    editor.hover(true);
    editor.invoke("choose",int(chart::DrawingTool::Long));
    editor.tick();
    EXPECT_EQ(editor.panel(),before);
    editor.hover(false);
    editor.tick();
    EXPECT_FALSE(editor.panel().intersects(QRect(400,200,401,451)));
    const auto clear=editor.panel();
    editor.invoke("choose",int(chart::DrawingTool::Line));
    editor.tick();
    EXPECT_EQ(editor.panel(),clear);
}

TEST_F(UgrWheelCpu, DrawingStudiesRejectStaleSourcesAndTrackTheClosedVisibleRange) {
    resetWheelView();
    std::unique_ptr<QSGNode> root(chart.updatePaintNode(nullptr,nullptr));
    auto* editor=qobject_cast<chart::DrawingEditor*>(chart.view()->drawings());
    ASSERT_TRUE(editor);
    GoldenFlowSource first;
    editor->bindFlowSource(first);
    const auto m=chart.currentTimeAxisMapping();
    const auto start=centre-5*minute;
    pointer(QEvent::MouseButtonPress,{m.timeToScreenX(start+1000),90},1000);
    pointer(QEvent::MouseButtonRelease,{m.timeToScreenX(centre+1000),150},1400);
    editor->invoke("choose",int(chart::DrawingTool::Vwap));
    auto result=[&] { return editor->state()["result"].toString(); };
    ASSERT_TRUE(editor->state()["study"].toBool());
    auto batch=std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol="BTC-USD"; batch->timeframeMs=minute;
    for (auto t=start;t<centre+30*minute;t+=minute) {
        auto& record=batch->bars.emplace_back();
        record.complete=true;
        auto& b=record.bar;
        b.startMs=t; b.timeframeMs=minute;
        b.baseScale=b.priceScale=b.quoteScale=1;
        b.baseVolume=b.count=b.sellVol=1;
        b.quoteVolume=100150; b.nativeTick=1; b.lowRow=100150;
        b.rows={{0,1,0,1,0}};
    }
    emit first.flowBarsReceived(batch);
    ASSERT_TRUE(waitFor([&]{return result().startsWith("VWAP");})) << result().toStdString();
    editor->invoke("magnet");
    EXPECT_FALSE(editor->state()["magnet"].toBool());
    chart.view()->setViewport(centre,centre+60*minute,99950,100350);
    chart.updatePaintNode(root.get(),nullptr);
    ASSERT_TRUE(waitFor([&]{return result().contains("coverage");})) << result().toStdString();
    editor->invoke("choose",int(chart::DrawingTool::Profile));
    EXPECT_TRUE(result().startsWith("POC")) << result().toStdString();
    {
        GoldenFlowSource replacement;
        editor->bindFlowSource(replacement);
        EXPECT_FALSE(result().startsWith("POC"));
        emit first.flowBarsReceived(batch);
        editor->invoke("weight");
        EXPECT_FALSE(result().startsWith("POC"));
        emit replacement.flowBarsReceived(batch);
        ASSERT_TRUE(waitFor([&]{return result().startsWith("POC");}));
        auto empty=std::make_shared<SentinelStreamClient::FlowBatch>();
        empty->symbol=batch->symbol; empty->timeframeMs=minute;
        emit replacement.flowBarsReceived(empty);
        ASSERT_TRUE(waitFor([&]{return !result().startsWith("POC");}));
        emit replacement.flowBarsReceived(batch);
        ASSERT_TRUE(waitFor([&]{return result().startsWith("POC");}));
    }
    EXPECT_FALSE(result().startsWith("POC"));
    chart.setActiveSymbol("ETH-USD");
    EXPECT_TRUE(editor->state().isEmpty());
}

TEST_F(UgrWheelCpu, PositionStopBecomesReachableAfterLeavingHoveredToolPicker) {
    resetWheelView();
    std::unique_ptr<QSGNode> root(chart.updatePaintNode(nullptr,nullptr));
    chart::DrawingMailbox box;
    box.select("BTC-USD");
    box.camera=box.pressCamera=chart.currentTimeAxisMapping();
    box.preview={{{100,100},0},{{400,100},350}};
    box.finishStroke();
    ASSERT_TRUE(box.draft);
    QQuickItem item;
    item.setSize({800,600});
    chart::DrawingEditor editor(item,box);
    editor.sync({200,100},true);
    const auto before=editor.panel();
    editor.hover(true);
    editor.invoke("choose",int(chart::DrawingTool::Long));
    const auto stop=chart::drawingHandles(*box.draft,box.camera).points[2].toPoint();
    ASSERT_TRUE(before.contains(stop));
    editor.tick();
    EXPECT_EQ(editor.panel(),before);
    editor.hover(false);
    editor.tick();
    EXPECT_FALSE(editor.panel().adjusted(-9,-9,9,9).contains(stop));
    editor.invoke("magnet");
    EXPECT_FALSE(box.draft->magnet);
    editor.invoke("color",int(chart::DrawingTool::Short));
    EXPECT_EQ(box.draft->color,0);
    ASSERT_TRUE(box.startDrag(stop));
    box.dragTo(stop+QPoint(0,24));
    editor.completeDrag(stop+QPoint(0,24));
    EXPECT_DOUBLE_EQ(editor.state()["ratio"].toDouble(),1);
}

TEST_F(UgrWheelCpu, PickerTracksOnlyNewHandleObstructionsOutsideHover) {
    chart::DrawingMailbox box;
    box.select("BTC");
    auto& map=box.camera;
    map.valid=true;
    map.drawRect={0,0,800,600};
    map.srcRect={0,0,80,60};
    map.tickSize=2;
    map.appendMs=60000;
    map.dataStartMs=1.7e12;
    map.dataMaxPrice=100000;
    box.pressCamera=map;
    box.preview={{{100,100},0},{{500,100},350}};
    box.finishStroke();
    ASSERT_TRUE(box.draft);
    QQuickItem item;
    item.setSize({800,600});
    chart::DrawingEditor editor(item,box);
    editor.sync({500,100},true);
    const auto initial=editor.panel();
    editor.invoke("choose",int(chart::DrawingTool::Ink));
    map.dataMaxPrice+=8;
    editor.tick();
    EXPECT_EQ(editor.panel(),initial);
    map.dataMaxPrice-=8;
    editor.invoke("choose",int(chart::DrawingTool::Line));
    editor.hover(true);
    map.dataMaxPrice+=8;
    map.dataStartMs+=600000;
    const auto handle=chart::projectDrawing(map,box.draft->z).toPoint();
    ASSERT_TRUE(initial.contains(handle));
    editor.tick();
    EXPECT_EQ(editor.panel(),initial);
    editor.hover(false);
    editor.tick();
    EXPECT_FALSE(editor.panel().contains(handle));
}

TEST_F(UgrWheelCpu, NewDraftTimesOutOnceAndNeverExpiresAnotherSelection) {
    resetWheelView();
    std::unique_ptr<QSGNode> root(chart.updatePaintNode(nullptr,nullptr));
    auto* editor=qobject_cast<chart::DrawingEditor*>(chart.view()->drawings());
    ASSERT_TRUE(editor);
    pointer(QEvent::MouseButtonPress,{100,100},1000);
    pointer(QEvent::MouseButtonRelease,{400,100},1400);
    ASSERT_TRUE(editor->state()["open"].toBool());
    editor->hover(true);
    editor->advanceTime(8000);
    EXPECT_EQ(editor->remaining(),1);
    editor->hover(false);
    editor->interrupted(true);
    editor->advanceTime(8000);
    EXPECT_EQ(editor->remaining(),1);
    editor->interrupted(false);
    editor->advanceTime(5999);
    ASSERT_TRUE(editor->state()["open"].toBool());
    editor->advanceTime(1);
    EXPECT_TRUE(editor->state().isEmpty());
    pointer(QEvent::MouseButtonPress,{210,100},1600);
    pointer(QEvent::MouseButtonRelease,{210,100},1620);
    EXPECT_TRUE(editor->state()["editing"].toBool());
    editor->advanceTime(8000);
    ASSERT_TRUE(editor->state()["open"].toBool());
    editor->invoke("color",4);
    chart.setActiveSymbol("ETH-USD");
    EXPECT_TRUE(editor->state().isEmpty());
    editor->advanceTime(8000);
    EXPECT_TRUE(editor->state().isEmpty());
}

TEST_F(UgrWheelCpu, HeldStrokeCommitsWithoutPanningAndSurvivesTimeframeSwitch) {
    resetWheelView();
    chart.view()->enableAutoScroll(true);
    std::unique_ptr<QSGNode> root(chart.updatePaintNode(nullptr,nullptr));
    ASSERT_TRUE(root);
    auto* foreground = root->firstChild()->nextSibling();
    ASSERT_TRUE(foreground);
    const int idle = foreground->childCount();
    auto mouse = [&](QEvent::Type type, QPointF pt) {
        QMouseEvent e(type, pt, pt, type==QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                      type==QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&chart,&e);
    };
    mouse(QEvent::MouseButtonPress,{100,100});
    ASSERT_TRUE(waitFor([&] {
        chart.updatePaintNode(root.get(),nullptr);
        return foreground->childCount()>idle;
    }));
    mouse(QEvent::MouseMove,{250,100});
    mouse(QEvent::MouseButtonRelease,{400,100});
    EXPECT_TRUE(chart.view()->autoScrollEnabled());
    EXPECT_FALSE(chart.getViewState()->isDragging());
    chart.updatePaintNode(root.get(),nullptr);
    auto* mesh = dynamic_cast<QSGGeometryNode*>(foreground->firstChild());
    ASSERT_TRUE(mesh);
    const auto x = chart.currentTimeAxisMapping().screenXToTime(100);
    EXPECT_NEAR(mesh->geometry()->vertexDataAsColoredPoint2D()->x,100,.01);
    chart.view()->setTimeframe(int(5*minute));
    chart.updatePaintNode(root.get(),nullptr);
    const auto camera = chart.currentTimeAxisMapping();
    ASSERT_TRUE(camera.valid);
    EXPECT_NEAR(mesh->geometry()->vertexDataAsColoredPoint2D()->x,camera.timeToScreenX(x),.01);
}

TEST_F(UgrWheelCpu, InputRouterPressDoesNotRequestPaint) {
    resetWheelView();
    auto* item = QQuickItemPrivate::get(&chart);
    item->dirtyAttributes &= ~QQuickItemPrivate::Content;
    QMouseEvent press(QEvent::MouseButtonPress, {320, 160}, {320, 160},
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&chart, &press);
    EXPECT_TRUE(press.isAccepted());
    EXPECT_EQ(item->dirtyAttributes & QQuickItemPrivate::Content, 0u);
}

// Lock to mid through the real chart: native input (ChartInputRouter) keeps the lock
// on the chart routes (D1 drag: time only; D2 wheel and pinch: span about the
// locked centre) and the QML axis entries release it (D3).
TEST_F(UgrWheelCpu, LockToMidNativeChartRoutesKeepTheLockAxisRoutesRelease) {
    resetWheelView();
    auto* v = chart.getViewState();
    auto centre = [v] { return (v->getMinPrice() + v->getMaxPrice()) * 0.5; };
    const double pricePerDevPx = (v->getMaxPrice() - v->getMinPrice()) / 320;
    chart.view()->setLockToMid(true);
    ASSERT_TRUE(chart.view()->lockToMid());
    double before = centre(), span0 = v->getMaxPrice() - v->getMinPrice();
    const QPointingDevice device("lock test", 124, QInputDevice::DeviceType::Mouse, QPointingDevice::PointerType::Generic,
                                 QInputDevice::Capability::Position, 1, 0);
    QWheelEvent notch({320, 40}, {320, 40}, {}, {0, 120}, Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false,
                      Qt::MouseEventNotSynthesized, &device);
    QCoreApplication::sendEvent(&chart, &notch);
    EXPECT_TRUE(chart.view()->lockToMid()) << "D2 chart wheel";
    EXPECT_LT(v->getMaxPrice() - v->getMinPrice(), span0);
    EXPECT_NEAR(centre(), before, pricePerDevPx) << "about the locked centre, not the cursor (y=40)";
    ASSERT_TRUE(waitFor([&] { return !chart.zoomGliding(); }));
    before = centre();
    span0 = v->getMaxPrice() - v->getMinPrice();
    for (auto [type, value] : {std::pair{Qt::ZoomNativeGesture, 0.2}, std::pair{Qt::EndNativeGesture, 0.0}}) {
        QNativeGestureEvent pinch(type, QPointingDevice::primaryPointingDevice(), 2, {320, 280}, {320, 280}, {320, 280},
                                  value, QPointF());
        QCoreApplication::sendEvent(&chart, &pinch);
    }
    EXPECT_TRUE(chart.view()->lockToMid()) << "D2 pinch";
    EXPECT_LT(v->getMaxPrice() - v->getMinPrice(), span0);
    EXPECT_NEAR(centre(), before, 2 * pricePerDevPx);
    ASSERT_TRUE(waitFor([&] { return !chart.zoomGliding(); }));
    const double lo = v->getMinPrice(), hi = v->getMaxPrice();
    const qint64 start = v->getVisibleTimeStart();
    for (auto [type, at] : {std::pair{QEvent::MouseButtonPress, QPointF(320, 160)},
                            std::pair{QEvent::MouseMove, QPointF(400, 260)},
                            std::pair{QEvent::MouseButtonRelease, QPointF(400, 260)}}) {
        QMouseEvent event(type, at, at, Qt::LeftButton, type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton,
                          Qt::NoModifier);
        QCoreApplication::sendEvent(&chart, &event);
    }
    EXPECT_NE(v->getVisibleTimeStart(), start) << "D1 the drag pans time";
    EXPECT_EQ(v->getMinPrice(), lo);
    EXPECT_EQ(v->getMaxPrice(), hi);
    EXPECT_TRUE(chart.view()->lockToMid()) << "D1 chart drag";
    int unchecked = 0;
    QObject::connect(chart.view(), &chart::ChartViewQml::lockToMidChanged, &chart, [&] { ++unchecked; });
    wheel(PriceAxis, 120);
    EXPECT_FALSE(chart.view()->lockToMid()) << "D3 price-axis wheel";
    EXPECT_EQ(unchecked, 1) << "the QML toggle is told";
    chart.view()->setLockToMid(true);
    chart.view()->zoomPriceDrag(100, 160);
    chart.view()->endZoomGesture();
    EXPECT_FALSE(chart.view()->lockToMid()) << "D3 price-axis drag";
}

// The shell's polish loop runs while the spring moves and stops when it rests: no
// frame is requested and nothing is written at rest.
TEST_F(UgrWheelCpu, LockToMidPolishLoopRunsOnlyWhileMoving) {
    resetWheelView();
    auto* v = chart.getViewState();
    auto& controller = chart.view()->controller();
    auto pending = [&] {
        int n = 0;
        for (auto* timer : chart.findChildren<QTimer*>())
            n += timer->isActive() && timer->isSingleShot() && timer->interval() == 0;
        return n;
    };
    chart.view()->setLockToMid(true);
    const double target = (v->getMinPrice() + v->getMaxPrice()) * 0.5 + 40; // 32 device px at $10 per 8 px
    controller.livePlacement().setLiveBookTop(target - 5, target + 5);
    ASSERT_TRUE(controller.framePending());
    int frames = 0;
    for (; frames < 200 && controller.framePending(); ++frames) {
        clock += 16;
        chart.updatePolish();
        if (controller.framePending()) EXPECT_EQ(pending(), 1) << "frame " << frames << ": the next frame is asked for";
        QCoreApplication::processEvents(); // the zero-interval timer: polish() and update()
    }
    EXPECT_FALSE(controller.framePending());
    EXPECT_DOUBLE_EQ((v->getMinPrice() + v->getMaxPrice()) * 0.5, target);
    EXPECT_GT(frames, 3);
    const auto version = v->getViewportVersion();
    for (int i = 0; i < 5; ++i) {
        clock += 16;
        chart.updatePolish();
        EXPECT_EQ(pending(), 0) << "at rest no frame is asked for";
        QCoreApplication::processEvents();
    }
    EXPECT_EQ(v->getViewportVersion(), version);
    EXPECT_TRUE(chart.view()->lockToMid());
}

// The spring's frames through the production wiring (viewportChanged ->
// onViewportChanged -> syncGpuView -> HeatmapChartPort -> HeatmapGpuLayer::setView):
// a price-only move allocates nothing (no queued controller request).
TEST_F(UgrWheelCpu, LockToMidFramesAllocateNothingThroughTheViewportSink) {
    resetWheelView();
    auto* v = chart.getViewState();
    auto& controller = chart.view()->controller();
    chart.view()->setLockToMid(true);
    const double target = (v->getMinPrice() + v->getMaxPrice()) * 0.5 + 40;
    controller.livePlacement().setLiveBookTop(target - 5, target + 5);
    controller.advanceFrame(clock += 16); // the first frame outside the count
    QCoreApplication::processEvents();
    const auto version = v->getViewportVersion();
    int frames = 0;
    gAllocations = 0;
    gCountAllocations = true;
    while (controller.framePending() && frames < 200) {
        controller.advanceFrame(clock += 16);
        ++frames;
    }
    gCountAllocations = false;
    QCoreApplication::processEvents();
    EXPECT_GT(v->getViewportVersion(), version + 3) << "the frames wrote the window";
    EXPECT_EQ(gAllocations, 0u) << "over " << frames << " frames";
    EXPECT_DOUBLE_EQ((v->getMinPrice() + v->getMaxPrice()) * 0.5, target);
    std::printf("lock to mid connected frames: %d, allocations %zu\n", frames, gAllocations);
}

TEST_F(UgrWheelCpu, InputRouterMacNotchAndTrackpadRouteDifferently) {
    resetWheelView();
    const auto version = chart.getViewState()->getViewportVersion();
    wheel(Chart, 120, 2, Qt::NoScrollPhase, Qt::MouseEventNotSynthesized);
    EXPECT_EQ(chart.getViewState()->getViewportVersion(), version + 1);
    EXPECT_FALSE(chart.zoomGesturing());
    resetWheelView();
    wheel(Chart, 30, 15, Qt::ScrollUpdate, Qt::MouseEventSynthesizedBySystem,
          QInputDevice::DeviceType::TouchPad);
    EXPECT_TRUE(chart.zoomGesturing());
    EXPECT_TRUE(chart.gestureSettlePending());
}

TEST_F(UgrWheelCpu, InputRouterNativeZoomAndEndSettle) {
    resetWheelView();
    const auto version = chart.getViewState()->getViewportVersion();
    QNativeGestureEvent pan(Qt::PanNativeGesture, QPointingDevice::primaryPointingDevice(), 2,
                            {320, 160}, {320, 160}, {320, 160}, .2, {}, 0);
    QCoreApplication::sendEvent(&chart, &pan);
    EXPECT_FALSE(chart.zoomGesturing());
    EXPECT_EQ(chart.getViewState()->getViewportVersion(), version);
    QNativeGestureEvent zoom(Qt::ZoomNativeGesture, QPointingDevice::primaryPointingDevice(), 2,
                             {320, 160}, {320, 160}, {320, 160}, .2, {}, 1);
    QCoreApplication::sendEvent(&chart, &zoom);
    EXPECT_TRUE(zoom.isAccepted());
    EXPECT_TRUE(chart.zoomGesturing());
    QNativeGestureEvent end(Qt::EndNativeGesture, QPointingDevice::primaryPointingDevice(), 2,
                            {320, 160}, {320, 160}, {320, 160}, 0, {}, 2);
    QCoreApplication::sendEvent(&chart, &end);
    EXPECT_TRUE(end.isAccepted());
    EXPECT_FALSE(chart.zoomGesturing());
}

TEST_F(UgrWheelCpu, InputRouterNativePinchDuringAHeldAxisDragLeavesTheDragHeld) {
    resetWheelView();
    chart.view()->zoomPriceDrag(48, 160); // the button stays down
    ASSERT_TRUE(chart.zoomGesturing());
    QNativeGestureEvent begin(Qt::BeginNativeGesture, QPointingDevice::primaryPointingDevice(), 2,
                              {320, 160}, {320, 160}, {320, 160}, 0, {}, 0);
    QCoreApplication::sendEvent(&chart, &begin);
    QNativeGestureEvent zoom(Qt::ZoomNativeGesture, QPointingDevice::primaryPointingDevice(), 2,
                             {320, 160}, {320, 160}, {320, 160}, .2, {}, 1);
    QCoreApplication::sendEvent(&chart, &zoom);
    EXPECT_TRUE(chart.zoomGesturing());
    EXPECT_FALSE(chart.gestureSettlePending()) << "a pinch joining a held drag arms no settle";
    QNativeGestureEvent end(Qt::EndNativeGesture, QPointingDevice::primaryPointingDevice(), 2,
                            {320, 160}, {320, 160}, {320, 160}, 0, {}, 2);
    QCoreApplication::sendEvent(&chart, &end);
    EXPECT_TRUE(end.isAccepted());
    EXPECT_TRUE(chart.zoomGesturing()) << "the pinch end must not settle the held drag";
    EXPECT_FALSE(chart.zoomGliding());
    EXPECT_FALSE(chart.gestureSettlePending());
    chart.view()->endZoomGesture(); // release
    EXPECT_FALSE(chart.zoomGesturing());
}

TEST_F(UgrWheelCpu, MacMousePixelsStillMoveOneRungPerNotchOnEveryRoute) {
    for (const auto route : {Chart, TimeAxis, PriceAxis}) {
        SCOPED_TRACE(route);
        resetWheelView();
        for (const int direction : {1, 1, -1, -1}) {
            SCOPED_TRACE(direction);
            const auto before = chart.rasterCameraNow(false);
            const auto version = chart.getViewState()->getViewportVersion();
            wheel(route, direction * 120, direction > 0 ? 2 : -6);
            EXPECT_EQ(chart.getViewState()->getViewportVersion(), version + 1);
            expectOneRung(route, direction, before);
        }
    }
}

TEST_F(UgrWheelCpu, MouseNotchesOnAStickyTouchPadDeviceStillMoveOneRung) {
    for (const auto route : {Chart, TimeAxis, PriceAxis}) {
        SCOPED_TRACE(route);
        resetWheelView();
        wheel(route, 30, 15, Qt::ScrollUpdate, Qt::MouseEventSynthesizedBySystem, QInputDevice::DeviceType::TouchPad);
        wheel(route, 0, 0, Qt::ScrollEnd, Qt::MouseEventSynthesizedBySystem, QInputDevice::DeviceType::TouchPad);
        ASSERT_TRUE(waitFor([&] { return !chart.zoomGliding(); }));
        for (const int direction : {1, 1, -1, -1}) {
            SCOPED_TRACE(direction);
            const auto before = chart.rasterCameraNow(false);
            const auto version = chart.getViewState()->getViewportVersion();
            // Cocoa can report the same TouchPad-typed primary device for a plain
            // mouse after one precise scroll. The axes deliberately receive no type.
            wheel(route, direction * 120, direction > 0 ? 2 : -6, Qt::NoScrollPhase,
                  Qt::MouseEventNotSynthesized, QInputDevice::DeviceType::TouchPad);
            EXPECT_EQ(chart.getViewState()->getViewportVersion(), version + 1);
            expectOneRung(route, direction, before);
        }
    }
}

TEST_F(UgrWheelCpu, WindowsMouseNotchesAndPartialAngleCarryStayClicks) {
    for (const auto route : {Chart, TimeAxis, PriceAxis}) {
        SCOPED_TRACE(route);
        resetWheelView();
        auto before = chart.rasterCameraNow(false);
        wheel(route, 120);
        expectOneRung(route, 1, before);
        before = chart.rasterCameraNow(false);
        const auto version = chart.getViewState()->getViewportVersion();
        for (int i = 0; i < 3; ++i) {
            wheel(route, 30);
            EXPECT_EQ(chart.getViewState()->getViewportVersion(), version);
            EXPECT_FALSE(chart.zoomGesturing());
            EXPECT_FALSE(chart.gestureSettlePending());
        }
        wheel(route, 30);
        expectOneRung(route, 1, before);
        before = chart.rasterCameraNow(false);
        wheel(route, 30);
        wheel(route, -120); // reversal discards the partial positive notch
        expectOneRung(route, -1, before);
    }
}

TEST_F(UgrWheelCpu, PhasedPreciseScrollStaysContinuousAndSettlesOnEveryRoute) {
    for (const auto route : {Chart, TimeAxis, PriceAxis}) {
        SCOPED_TRACE(route);
        resetWheelView();
        const auto before = chart.rasterCameraNow(false);
        wheel(route, 0, 0, Qt::ScrollBegin, Qt::MouseEventSynthesizedBySystem, QInputDevice::DeviceType::TouchPad);
        wheel(route, 30, 15, Qt::ScrollUpdate, Qt::MouseEventSynthesizedBySystem, QInputDevice::DeviceType::TouchPad);
        EXPECT_TRUE(chart.zoomGesturing());
        EXPECT_TRUE(chart.gestureSettlePending());
        const auto during = chart.rasterCameraNow(false);
        if (route != PriceAxis) EXPECT_NEAR(during.colPxF, before.colPx * 1.015, 1e-6);
        if (route != TimeAxis) EXPECT_NEAR(during.rowPxF, before.rowPx * 1.015, 1e-6);
        wheel(route, 0, 0, Qt::ScrollEnd, Qt::MouseEventSynthesizedBySystem, QInputDevice::DeviceType::TouchPad);
        EXPECT_FALSE(chart.zoomGesturing());
        EXPECT_FALSE(chart.gestureSettlePending());
        ASSERT_TRUE(waitFor([&] { return !chart.zoomGliding(); }));
        // A precise stream whose end is lost still settles after the 160 ms pause.
        wheel(route, 30, 15, Qt::ScrollUpdate, Qt::MouseEventSynthesizedBySystem, QInputDevice::DeviceType::TouchPad);
        ASSERT_TRUE(waitFor([&] { return !chart.zoomGesturing() && !chart.zoomGliding(); }));
        EXPECT_FALSE(chart.gestureSettlePending());
    }
}

TEST_F(UgrWheelCpu, UnphasedSystemSourceAndPixelPartialAnglesStayContinuous) {
    // Only the chart sees source(). QML axes rely on phases for precise devices;
    // an unphased exact 120 cannot be vetoed by a sticky device type.
    for (const auto type : {QInputDevice::DeviceType::Mouse, QInputDevice::DeviceType::TouchPad}) {
        SCOPED_TRACE(int(type));
        for (const int pixels : {0, 60}) {
            resetWheelView();
            wheel(Chart, 120, pixels, Qt::NoScrollPhase, Qt::MouseEventSynthesizedBySystem, type);
            EXPECT_TRUE(chart.zoomGesturing());
            EXPECT_TRUE(chart.gestureSettlePending());
            chart.view()->endZoomGesture();
        }
    }
    for (const auto route : {Chart, TimeAxis, PriceAxis}) {
        SCOPED_TRACE(route);
        resetWheelView();
        wheel(route, 30, 2); // non-null partial deltas stay continuous without phase/source information
        EXPECT_TRUE(chart.zoomGesturing());
        EXPECT_TRUE(chart.gestureSettlePending());
        chart.view()->endZoomGesture();
    }
}

TEST_F(UgrZoomCpu, ManualFloorCommitsDoNotRetargetSixteenClicks) {
    // Zooming time out reveals enough candle range to cross the Manual one-pixel floor.
    candles.applyUpdate("BTC-USD", 60000,
        {centre + 8 * minute, centre + 9 * minute, 100150, 100550, 99750, 100150, 1, false, 0, false}, 1, false);
    int commits = 0;
    for (int i = 0; i < 16; ++i) {
        SCOPED_TRACE(i);
        const double tick = chart.view()->heatmapTickSize();
        const auto version = chart.getViewState()->getViewportVersion();
        chart.view()->zoomClicks(i < 8 ? -1 : 1, 320, 160);
        ASSERT_EQ(chart.getViewState()->getViewportVersion(), version + 1);
        checkSettle();
        commits += chart.view()->heatmapTickSize() != tick;
    }
    EXPECT_GT(commits, 0) << "must exercise an actual Manual floor commit";
}

TEST_F(UgrZoomCpu, PinchAndTrackpadSettleWithASolvedFit) {
    // Zooming time out reveals enough candle range to cross the Manual one-pixel floor.
    candles.applyUpdate("BTC-USD", 60000,
        {centre + 8 * minute, centre + 9 * minute, 100150, 100550, 99750, 100150, 1, false, 0, false}, 1, false);
    for (bool pinch : {false, true}) {
        chart.view()->setViewport(centre - 2 * minute, centre + 2 * minute, 100125, 100175);
        chart.view()->setAutoPriceScale(true);
        for (int i = 0; i < 6; ++i) frame();
        const double tickBefore = chart.view()->heatmapTickSize();
        if (pinch) {
            QNativeGestureEvent begin(Qt::BeginNativeGesture, QPointingDevice::primaryPointingDevice(), 2,
                                      {320, 160}, {320, 160}, {320, 160}, 0, {}, 1);
            QCoreApplication::sendEvent(&chart, &begin);
            QNativeGestureEvent zoom(Qt::ZoomNativeGesture, QPointingDevice::primaryPointingDevice(), 2,
                                     {320, 160}, {320, 160}, {320, 160}, -.8, {}, 2);
            QCoreApplication::sendEvent(&chart, &zoom);
            QNativeGestureEvent end(Qt::EndNativeGesture, QPointingDevice::primaryPointingDevice(), 2,
                                    {320, 160}, {320, 160}, {320, 160}, 0, {}, 3);
            QCoreApplication::sendEvent(&chart, &end);
        } else {
            for (int i = 0; i < 8; ++i) chart.view()->zoomTimeWheel(-400, -100, int(Qt::ScrollUpdate), 320);
            chart.view()->zoomTimeWheel(0, 0, int(Qt::ScrollEnd), 320);
        }
        EXPECT_FALSE(chart.zoomGesturing());
        checkSettle();
        EXPECT_NE(chart.view()->heatmapTickSize(), tickBefore) << "settle must exercise a Manual floor commit";
    }
}

TEST_F(UgrZoomCpu, AWidthChangeInvalidatesTheSolvedCandleWindow) {
    chart.view()->setViewport(centre - 4 * minute, centre + 4 * minute, 100100, 100200);
    chart.view()->setAutoPriceScale(true);
    for (int i = 0; i < 6; ++i) frame();
    chart.view()->zoomClicks(-1, 320, 160); // C80 -> C64, exactly ten minutes
    checkSettle();
    ASSERT_EQ(chart.rasterCameraNow(false).colPx, 64);
    auto* v = chart.getViewState();
    ASSERT_LT(v->getMaxPrice() - v->getMinPrice(), 112);
    chart.setWidth(641); // C stays 64: reveals the adjacent minute candles
    EXPECT_EQ(chart.rasterCameraNow(false).colPx, 64);
    EXPECT_LE(v->getMinPrice(), 100094);
    EXPECT_GE(v->getMaxPrice(), 100206);
}

TEST_F(UgrZoomCpu, SymbolSwitchBeforeFirstSnapshotPublishesRawBoundsSilently) {
    candles.applyHistory("A3-NO-SNAPSHOT", 60000,
        {{centre, centre + minute, 100150, 100170, 100130, 100150, 1, false, 0, false}});
    chart.setActiveSymbol("A3-NO-SNAPSHOT");
    auto* layer = chart.gpuHeatmapLayer();
    ASSERT_FALSE(layer->hasCurrentResolution());
    auto* v = chart.getViewState();
    for (int i = 1; i <= 16; ++i) {
        const double radius = 20 + i;
        candles.applyUpdate("A3-NO-SNAPSHOT", 60000,
            {centre, centre + minute, 100150, 100150 + radius, 100150 - radius, 100150,
             double(i), false, 0, false}, i, false);
        double lo = 100150 - radius * 1.12, hi = 100150 + radius * 1.12;
        EXPECT_EQ(v->getMinPrice(), lo);
        EXPECT_EQ(v->getMaxPrice(), hi);
        EXPECT_FALSE(layer->hasCurrentResolution());
    }
}

TEST_F(UgrZoomCpu, SinglePrintStaircaseFitsBothPricesWithMargin) {
    auto* v = chart.getViewState();
    const double span = v->getMaxPrice() - v->getMinPrice();
    const double low = 100150 - span, high = 100150 + span;
    CandleSeriesBuffer staircase;
    staircase.applyHistory("BTC-USD", 60000, {
        {centre - minute, centre, low, low, low, low, 1, false, 0, false},
        {centre, centre + minute, high, high, high, high, 1, false, 0, false}});
    chart.setCandleBuffer(&staircase);
    EXPECT_LE(v->getMinPrice(), low - 2 * span * UnifiedGridRenderer::kFitPriceMargin);
    EXPECT_GE(v->getMaxPrice(), high + 2 * span * UnifiedGridRenderer::kFitPriceMargin);
    EXPECT_GT(v->getMaxPrice() - v->getMinPrice(), 2 * span);
    checkSettle();
    chart.setCandleBuffer(&candles);
}

TEST_F(UgrZoomCpu, SymbolSwitchToOnePriceLeavesTheTickDecisionToTheFrame) {
    auto* layer = chart.gpuHeatmapLayer();
    const auto oldTick = layer->tickUnits();
    constexpr double price = .0010015;
    candles.applyHistory("TINY-USD", 60000,
        {{centre, centre + minute, price, price, price, price, 1, false, 0, false}});
    chart.setActiveSymbol("TINY-USD");
    ASSERT_TRUE(waitFor([&] { return layer->hasCurrentResolution(); }));
    auto* v = chart.getViewState();
    const auto expected = layer->predictTickUnits({double(v->getVisibleTimeStart()), double(v->getVisibleTimeEnd()),
                                                  v->getMinPrice(), v->getMaxPrice()});
    ASSERT_GT(expected, 0);
    EXPECT_NE(expected, oldTick); // the old symbol's tick must not be pinned
    // Queue the frame's Manual floor proposal, then refit before its queued commit runs.
    layer->chooseTickForView({double(v->getVisibleTimeStart()), double(v->getVisibleTimeEnd()),
                             v->getMinPrice(), v->getMaxPrice()});
    candles.applyUpdate("TINY-USD", 60000,
        {centre, centre + minute, price, price, price, price, 2, false, 0, false}, 1, false);
    QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    EXPECT_EQ(layer->tickUnits(), expected) << "the refit must not cancel the pending Manual floor proposal";
}

TEST_F(UgrZoomCpu, SixteenLiveRevisionsAfterClicksDoNotRefit) {
    for (int i = 0; i < 16; ++i) {
        chart.view()->zoomClicks(i < 8 ? -1 : 1, 320, 160);
        checkSettle();
    }
    auto* v = chart.getViewState();
    const double lo = v->getMinPrice(), hi = v->getMaxPrice();
    uint64_t version = v->getViewportVersion();
    int changes = 0;
    for (int i = 1; i <= 16; ++i) {
        candles.applyUpdate("BTC-USD", 60000,
            {centre, centre + minute, 100150, 100157 + .1 * i, 100143, 100150, 1, false, 0, false}, i, false);
        for (int j = 0; j < 3; ++j) frame();
        changes += v->getViewportVersion() != version;
        version = v->getViewportVersion();
        EXPECT_EQ(v->getMinPrice(), lo);
        EXPECT_EQ(v->getMaxPrice(), hi);
    }
    EXPECT_EQ(changes, 0);
    std::cout << "CPU LIVE REST after 16 clicks changed=" << changes << "/16 interior revisions\n";
}

TEST_F(UgrZoomCpu, NewExtremeDuringGlideRebasesOnceBeforeTickCommit) {
    chart.view()->zoomClicks(-1, 320, 160);
    ASSERT_TRUE(chart.zoomGliding());
    clock += 30;
    auto* v = chart.getViewState();
    const auto version = v->getViewportVersion();
    const int rebases = chart.glideRebasesForTest();
    const double tick = chart.view()->heatmapTickSize();
    // The widened fit crosses the Manual one-pixel floor.
    candles.applyUpdate("BTC-USD", 60000,
        {centre, centre + minute, 100150, 100450, 100143, 100150, 1, false, 0, false}, 1, false);
    EXPECT_EQ(v->getViewportVersion(), version + 1);
    chart.updatePolish(); // observe the revised end before the frame's tick proposal
    EXPECT_EQ(chart.glideRebasesForTest(), rebases + 1);
    EXPECT_GE(v->getMaxPrice(), 100450 + (100450 - 100121) * .06);
    checkSettle();
    EXPECT_NE(chart.view()->heatmapTickSize(), tick);
    const auto settled = v->getViewportVersion();
    candles.applyUpdate("BTC-USD", 60000,
        {centre, centre + minute, 100150, 100450, 100143, 100151, 2, false, 0, false}, 2, false);
    EXPECT_EQ(v->getViewportVersion(), settled);
    EXPECT_EQ(chart.glideRebasesForTest(), rebases + 1);
}

TEST_F(UgrZoomCpu, NewExtremeAtRestFitsOnceBeforeTickCommit) {
    chart.view()->zoomClicks(-1, 320, 160);
    checkSettle();
    auto* v = chart.getViewState();
    const auto version = v->getViewportVersion();
    const double tick = chart.view()->heatmapTickSize();
    // The widened fit crosses the Manual one-pixel floor.
    candles.applyUpdate("BTC-USD", 60000,
        {centre, centre + minute, 100150, 100450, 100143, 100150, 1, false, 0, false}, 1, false);
    EXPECT_EQ(v->getViewportVersion(), version + 1);
    EXPECT_GE(v->getMaxPrice(), 100450 + (100450 - 100121) * .06);
    checkSettle();
    EXPECT_NE(chart.view()->heatmapTickSize(), tick);
    EXPECT_EQ(v->getViewportVersion(), version + 1);
    std::cout << "CPU LIVE REST extreme changes=" << v->getViewportVersion() - version << "/1\n";
}

// The sources that can change a glide's end, one row each (the contracts are in
// docs/ARCHITECTURE.md, smooth zoom). The fixture for most: auto price off, a click in
// at (211, 97) that zooms both axes, the manual glide clock; `x/y` the drawn position of
// the content under the cursor.
class UgrGlide : public UgrGpu {
protected:
    const QPointF at{211, 97};
    double t = 0, p = 0; // the content under the cursor before the click
    qint64 t0 = 0;
    bool startBothAxes() {
        noLabels();
        manualZoomClock();
        gpuOn();
        if (!settle()) return false;
        ugr->getViewState()->setAutoPriceScale(false);
        if (!settle()) return false;
        const auto m = ugr->currentTimeAxisMapping();
        t = m.screenXToTime(at.x());
        p = m.screenYToPrice(at.y());
        t0 = clockMs;
        notch(1, at);
        return ugr->timeGliding() && ugr->priceGliding();
    }
    double x() const { return ugr->currentTimeAxisMapping().timeToScreenX(t); }
    double y() const { return ugr->currentTimeAxisMapping().priceToScreenY(p); }
    // Frames every 10 ms until both axes land (or `untilMs` after t0).
    bool glideOn(qint64 untilMs) {
        for (qint64 ms = clockMs - t0 + 10; ms <= untilMs; ms += 10) {
            if (!frameAt(t0 + ms)) return false;
            if (!ugr->zoomGliding()) return true;
        }
        return true;
    }
};

// Rule B, a drag and its pan commit during a glide: the picture moves 1:1 with the
// pointer, the release keeps it where the drag left it (no (1-e)*delta jump), and the
// glide lands on the dragged rest view.
TEST_F(UgrGlide, ADragAndItsCommitMoveTheGlideWithThePointer) {
    ASSERT_TRUE(startBothAxes()) << error.toStdString();
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    const double x0 = x(), y0 = y();
    ugr->view()->beginPanAt(320, 160);
    ugr->view()->updatePanAt(337, 151); // 17 px right, 9 px up
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    EXPECT_NEAR(x() - x0, 17, 1e-6) << "the drag moves the glide 1:1";
    EXPECT_NEAR(y() - y0, -9, 1e-6);
    ugr->view()->endPanAt();
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    EXPECT_NEAR(x() - x0, 17, 1e-6) << "the commit keeps the picture where the drag left it";
    EXPECT_NEAR(y() - y0, -9, 1e-6);
    ASSERT_TRUE(glideOn(400)) << error.toStdString();
    EXPECT_FALSE(ugr->zoomGliding());
    EXPECT_LE(std::abs(x() - at.x() - 17), 0.5 + 1e-6) << "landed with the content dragged by 17 px";
    EXPECT_FALSE(drawn().free);
}

// Rule B, a resize during a glide (another surface): the glide continues from what was
// drawn (the logical picture stays) and lands on the new rest view.
TEST_F(UgrGlide, AResizeRebasesTheGlide) {
    ASSERT_TRUE(startBothAxes()) << error.toStdString();
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    const double x0 = x(), y0 = y();
    ugr->setSize(QSizeF(600, 300));
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    EXPECT_TRUE(ugr->zoomGliding()) << "still gliding";
    EXPECT_NEAR(x(), x0, 1e-6) << "no jump at the resize";
    EXPECT_NEAR(y(), y0, 1e-6);
    ASSERT_TRUE(glideOn(400)) << error.toStdString();
    EXPECT_FALSE(ugr->zoomGliding());
    EXPECT_EQ(drawn().widthDev, 600);
    EXPECT_TRUE(drawn().free) << "the resized rows rest free on the stored window until the next zoom or fit";
}

// Rule B, a tick change the click did not predict (a Manual tick chosen mid-glide): the
// glide continues from what was drawn to the new tick's rows and lands well before the
// cap.
TEST_F(UgrGlide, ATickChangeMidGlideRebasesAndLands) {
    auto manual = brightSettings();
    manual.showLabels = false;

    manual.manualTick = 1000; // $10
    ugr->setHeatmapChartSettings(manual, true);
    ASSERT_TRUE(startBothAxes()) << error.toStdString();
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    const double y0 = y();
    manual.manualTick = 500; // $5
    ugr->setHeatmapChartSettings(manual, true);
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    EXPECT_NEAR(y(), y0, 1e-6) << "no jump at the change";
    ASSERT_TRUE(glideOn(2 * chart_raster::kZoomGlideMs - 20)) << error.toStdString();
    EXPECT_FALSE(ugr->priceGliding()) << "landed on the new rows before the cap";
    EXPECT_EQ(drawn().tick, 5.0);
    EXPECT_FALSE(drawn().free);
}

// Rule B, an end that changes on every frame (a stored price moved by one tick per
// frame, as repeated refits): every change rebases, and the glide still lands no later
// than its click + 2 * kZoomGlideMs, on the then current rest view.
TEST_F(UgrGlide, AnEndThatChangesEveryFrameLandsByTheCap) {
    ASSERT_TRUE(startBothAxes()) << error.toStdString();
    auto *view = ugr->getViewState();
    const double tick = layer().tickPrice();
    qint64 landedAt = -1;
    for (qint64 ms = 10; ms <= 3 * chart_raster::kZoomGlideMs; ms += 10) {
        view->setViewport(view->getVisibleTimeStart(), view->getVisibleTimeEnd(), view->getMinPrice() + tick,
                          view->getMaxPrice() + tick); // as a refit (GridViewState directly)
        ASSERT_TRUE(frameAt(t0 + ms)) << error.toStdString();
        if (!ugr->priceGliding()) {
            landedAt = ms;
            break;
        }
    }
    ASSERT_GE(landedAt, 0) << "the price glide never landed";
    EXPECT_LE(landedAt, 2 * chart_raster::kZoomGlideMs) << "landed by the cap";
    EXPECT_FALSE(drawn().free);
    EXPECT_EQ(drawn().topRowIndex, ugr->restCameraNow(false).topRowIndex) << "on the current rest view";
}

// Rule B, an auto price refit during a glide that keeps the scale and moves the window
// (a Manual $10 tick; new candles shifted by $230): the price glide continues from what
// was drawn (a frame at the same instant draws the same rows), then lands on the refit
// window at the glide's own end.
TEST_F(UgrGlide, AConstantScaleRefitMidGlideContinuesFromTheDrawnRows) {
    noLabels();
    manualZoomClock();
    auto manual = brightSettings();
    manual.showLabels = false;

    manual.manualTick = 1000; // $10: the refit keeps the tick
    ugr->setHeatmapChartSettings(manual, true);
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    CandleSeriesBuffer buffer;
    buffer.applyHistory("BTC-USD", 60000, risingBars(viewLo - kHourMs, viewHi + kHourMs, minute, 99'000, 4));
    ugr->setCandleBuffer(&buffer);
    ugr->view()->setAutoPriceScale(true);
    ASSERT_TRUE(settle()) << error.toStdString();
    t0 = clockMs;
    notch(2, at); // time zooms; the fit of the new window moves price too
    ASSERT_TRUE(ugr->timeGliding());
    ASSERT_TRUE(ugr->priceGliding()) << "the click's refit glides price";
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    const auto before = drawn();
    const auto restBefore = ugr->restCameraNow(false);
    uint64_t seq = 1;
    for (const auto &bar : risingBars(viewLo - kHourMs, viewHi + kHourMs, minute, 99'230, 4)) // every bar $230 up
        buffer.applyUpdate("BTC-USD", 60000, bar, seq++, false);
    const auto restAfter = ugr->restCameraNow(false);
    ASSERT_EQ(restAfter.tick, restBefore.tick);
    ASSERT_EQ(restAfter.rowPx, restBefore.rowPx) << "the refit keeps the scale";
    ASSERT_NE(restAfter.topRowIndex, restBefore.topRowIndex) << "and moves the window";
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    EXPECT_NEAR(drawn().drawnMaxPrice, before.drawnMaxPrice, 1e-9) << "the same instant draws the same rows";
    EXPECT_NEAR(drawn().pxPerPrice(), before.pxPerPrice(), 1e-12);
    // Then it moves on smoothly to the refit window: no frame moves the price under the
    // cursor by more than 40% of the way left, and it lands at the glide's own end.
    const double way = std::abs(restAfter.priceAtYDev(97) - drawn().priceAtYDev(97));
    ASSERT_GT(way, 0);
    double last = drawn().priceAtYDev(97), worst = 0;
    qint64 landedAt = -1;
    for (qint64 ms = 50; ms <= 3 * chart_raster::kZoomGlideMs; ms += 10) {
        ASSERT_TRUE(frameAt(t0 + ms)) << error.toStdString();
        const double now = drawn().priceAtYDev(97);
        worst = std::max(worst, std::abs(now - last));
        last = now;
        if (!ugr->priceGliding()) {
            landedAt = ms;
            break;
        }
    }
    EXPECT_LE(worst, 0.4 * way) << "a frame jumped " << worst << " of " << way;
    ASSERT_GE(landedAt, 0);
    EXPECT_LE(landedAt, chart_raster::kZoomGlideMs + 10) << "landed at the glide's end, not at the cap";
    ASSERT_TRUE(glideOn(400)) << error.toStdString();
    EXPECT_FALSE(ugr->zoomGliding());
    EXPECT_EQ(drawn().topRowIndex, ugr->restCameraNow(false).topRowIndex);
    ugr->setCandleBuffer(nullptr);
}

// Rule B, a follow-live step during a glide: both ends move by the same world shift, so
// the picture moves with the live data at once (no rebase).
TEST_F(UgrGlide, AFollowLiveStepMovesTheGlideByTheSameWorldShift) {
    ASSERT_TRUE(startBothAxes()) << error.toStdString();
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    const double x0 = x();
    auto *view = ugr->getViewState();
    const int64_t end = view->getVisibleTimeEnd();
    view->enableAutoScroll(true); // as following live (the zoom turned it off)
    ugr->followLiveForTest(end + 3 * minute);
    const int64_t shift = view->getVisibleTimeEnd() - end;
    ASSERT_GT(shift, 0);
    ASSERT_EQ(shift % minute, 0);
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    EXPECT_NEAR(ugr->currentTimeAxisMapping().timeToScreenX(t + double(shift)), x0, 1e-6)
        << "the content moved by the world shift";
    EXPECT_TRUE(ugr->timeGliding());
}

// Explicit re-layouts land a glide at once (as at rest): a timeframe switch and a symbol
// switch.
TEST_F(UgrGlide, ATimeframeOrSymbolSwitchLandsTheGlideAtOnce) {
    ASSERT_TRUE(startBothAxes()) << error.toStdString();
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    ugr->view()->setTimeframe(int(5 * minute));
    EXPECT_FALSE(ugr->zoomGliding()) << "timeframe switch";
    ASSERT_TRUE(frameAt(t0 + 50)) << error.toStdString();
    EXPECT_FALSE(drawn().free);
    t0 = clockMs;
    notch(1, at);
    ASSERT_TRUE(ugr->zoomGliding());
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    ugr->setActiveSymbol("TINY-USD");
    EXPECT_FALSE(ugr->zoomGliding()) << "symbol switch";
    ugr->setActiveSymbol("BTC-USD");
}

// Contract C, a click on one axis during a glide on the other: the running glide keeps
// its course and its end time.
TEST_F(UgrGlide, AClickOnOneAxisLeavesTheOtherAxisGlide) {
    noLabels();
    manualZoomClock();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    ugr->getViewState()->setAutoPriceScale(false);
    ASSERT_TRUE(settle()) << error.toStdString();
    t0 = clockMs;
    ugr->view()->zoomTimeClicks(1, 211);
    ASSERT_TRUE(ugr->timeGliding());
    ASSERT_FALSE(ugr->priceGliding());
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    const double c40 = drawn().colPxF;
    ugr->view()->zoomPriceClicks(1, 97);
    ASSERT_TRUE(ugr->priceGliding());
    ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
    EXPECT_EQ(drawn().colPxF, c40) << "the time glide did not restart";
    ASSERT_TRUE(frameAt(t0 + chart_raster::kZoomGlideMs - 10)) << error.toStdString();
    EXPECT_TRUE(ugr->timeGliding());
    ASSERT_TRUE(frameAt(t0 + chart_raster::kZoomGlideMs + 1)) << error.toStdString();
    EXPECT_FALSE(ugr->timeGliding()) << "the time glide landed at its own end";
    EXPECT_TRUE(ugr->priceGliding()) << "the price glide is later";
}

// Contract C, a gesture on one axis during a glide on both: the gesture starts from the
// drawn camera on its axis, the other axis keeps gliding (no snap to its end), in both
// directions; an axis at rest stays whole-pixel.
TEST_F(UgrGlide, AGestureOnOneAxisLeavesTheOtherAxisGlide) {
    for (const bool priceGesture : {true, false}) {
        SCOPED_TRACE(priceGesture ? "price axis drag during the glide" : "time axis drag during the glide");
        ASSERT_TRUE(startBothAxes()) << error.toStdString();
        ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
        const auto before = drawn();
        const int endCol = ugr->restCameraNow(false).colPx, endRows = ugr->restCameraNow(false).rowPx;
        if (priceGesture) ugr->view()->zoomPriceDrag(48, 160);
        else ugr->view()->zoomTimeDrag(48, 320);
        ASSERT_TRUE(ugr->zoomGesturing());
        ASSERT_TRUE(frameAt(t0 + 40)) << error.toStdString();
        const auto now = drawn();
        if (priceGesture) {
            EXPECT_TRUE(ugr->timeGliding()) << "time keeps gliding";
            EXPECT_FALSE(ugr->priceGliding());
            EXPECT_EQ(now.colPxF, before.colPxF) << "time did not snap to its end";
            EXPECT_NEAR(now.pxPerPrice(), before.pxPerPrice() * (1 + 48 * 0.0005), before.pxPerPrice() * 1e-9)
                << "price continues from the drawn rows";
        } else {
            EXPECT_TRUE(ugr->priceGliding()) << "price keeps gliding";
            EXPECT_FALSE(ugr->timeGliding());
            EXPECT_EQ(now.pxPerPrice(), before.pxPerPrice()) << "price did not snap to its end";
            EXPECT_NEAR(now.colPxF, before.colPxF * (1 + 48 * 0.0005), before.colPxF * 1e-6)
                << "time continues from the drawn columns";
        }
        ASSERT_TRUE(frameAt(t0 + chart_raster::kZoomGlideMs + 1)) << error.toStdString();
        if (priceGesture) {
            EXPECT_FALSE(ugr->timeGliding()) << "time landed at its own end";
            EXPECT_EQ(drawn().colPxF, double(endCol)) << "time at rest: whole pixels";
        } else {
            EXPECT_FALSE(ugr->priceGliding());
            EXPECT_EQ(drawn().rowPxF, double(endRows));
        }
        ugr->view()->endZoomGesture();
        ASSERT_TRUE(settle()) << error.toStdString();
        EXPECT_FALSE(drawn().free);
    }
}

// The zoom limits on the ladder and the gestures (spec rules 1, 2 and 9; ported from
// GridViewState's wheel handlers, superseded by the current zoom policy): from any start the clicks
// zoom out to exactly one column per pixel and, under Manual $10, one row per pixel;
// the clicks in stop at the minimum spans; a view already below them is not widened by
// a zoom-in; after an axis drag the clicks still zoom out to the max spans; an axis at
// its limit keeps its bounds exactly; the stored view changes once per click.
TEST_F(UgrGpu, ZoomClicksAndGesturesObeyTheLimits) {
    noLabels();
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    auto *view = ugr->getViewState();
    view->setAutoPriceScale(false);
    auto manual = brightSettings();
    manual.showLabels = false;

    manual.manualTick = 1000; // $10: no longer a price limit (it was $1,600 over 320 px)
    ugr->setHeatmapChartSettings(manual, true);
    ASSERT_TRUE(settle()) << error.toStdString();
    const double maxTime = 8192.0 * minute, maxPrice = view->maxPriceSpan();
    ASSERT_EQ(view->maxTimeSpanMs(), maxTime);
    ASSERT_DOUBLE_EQ(maxPrice, 262'144) << "twice the ~$100,000 price rounded up to a power of two";
    const QPointF at(250, 100);
    auto clicksOut = [&](int n) {
        for (int i = 0; i < n; ++i) {
            const uint64_t v = view->getViewportVersion();
            const double t = timeSpan(), p = priceSpan();
            notch(-1, at);
            const bool moved = timeSpan() != t || priceSpan() != p;
            EXPECT_EQ(view->getViewportVersion() - v, moved ? 1u : 0u) << "one stored change per click";
        }
        return settle();
    };
    for (const int64_t startMinutes : {2, 10, 60, 600}) {
        SCOPED_TRACE(testing::Message() << startMinutes << " min");
        const double centre = 100'100;
        ugr->view()->setViewport(viewLo, viewLo + startMinutes * minute, centre - startMinutes, centre + startMinutes);
        ASSERT_TRUE(settle()) << error.toStdString();
        ASSERT_TRUE(clicksOut(80)) << error.toStdString();
        // The camera reaches its cap while the heatmap releases its picture.
        EXPECT_TRUE(layer().densitySuspended());
        EXPECT_NEAR(drawn().colPxF, 640.0 / 8192, 1e-9);
        EXPECT_NEAR(drawn().drawnEndMs - drawn().drawnStartMs, maxTime, 1e-3) << "independent camera maximum";
        EXPECT_LE(timeSpan(), maxTime);
        EXPECT_DOUBLE_EQ(priceSpan(), maxPrice) << "the price limit";
        EXPECT_GE(drawn().pxPerPrice() * drawn().tick, 1.0 - 1e-9);
        EXPECT_EQ(layer().manualTickUnits(), 1000);
    }
    // At the price limit a click out keeps the price bounds exactly (time is at its
    // limit too: nothing moves); from a narrower time it zooms time only.
    ugr->view()->setViewport(viewLo, viewLo + 100 * minute, view->getMinPrice(), view->getMaxPrice());
    ASSERT_TRUE(settle()) << error.toStdString();
    const double lo = view->getMinPrice(), hi = view->getMaxPrice();
    notch(-1, at);
    EXPECT_GT(timeSpan(), 100.0 * minute);
    EXPECT_EQ(view->getMinPrice(), lo) << "the price at its limit stays exactly";
    EXPECT_EQ(view->getMaxPrice(), hi);
    ASSERT_TRUE(settle()) << error.toStdString();
    // Zoom-in stops at the minimum spans (the GPU floors: a few columns and rows).
    const double minTime = view->minTimeSpanMs(), minPrice = view->minPriceSpan();
    ASSERT_GT(minTime, 0);
    ASSERT_GT(minPrice, 0);
    for (int i = 0; i < 120; ++i) notch(1, at);
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_GE(timeSpan(), minTime);
    EXPECT_LT(timeSpan(), minTime * chart_raster::kZoomStepRatio * 1.3) << "and reaches the floor's rung";
    EXPECT_GE(priceSpan(), minPrice * (1 - 1e-12));
    EXPECT_LT(priceSpan(), minPrice * 2);
    // A view below the floors (e.g. the Agent API's) is not widened by a zoom-in; a
    // zoom-out works from there.
    ugr->view()->setViewport(viewLo, viewLo + minute, 100'000, 100'001);
    ASSERT_TRUE(settle()) << error.toStdString();
    const double t1 = timeSpan(), p1 = priceSpan();
    const uint64_t v1 = view->getViewportVersion();
    notch(1, at);
    EXPECT_EQ(view->getViewportVersion(), v1) << "a zoom-in never widens";
    EXPECT_EQ(timeSpan(), t1);
    EXPECT_EQ(priceSpan(), p1);
    notch(-1, at);
    EXPECT_GT(timeSpan(), t1) << "zoom-out works from there";
    ASSERT_TRUE(settle()) << error.toStdString();
    // After axis drags widen the view (continuous, then the nearest rung), the clicks
    // still zoom out to the max spans.
    for (int i = 0; i < 5; ++i) {
        ugr->view()->zoomTimeDrag(-240, 320);
        ugr->view()->zoomPriceDrag(-240, 160);
        ASSERT_TRUE(frames(1)) << error.toStdString();
    }
    ugr->view()->endZoomGesture();
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_FALSE(drawn().step().freePrice);
    ASSERT_TRUE(clicksOut(80)) << error.toStdString();
    EXPECT_TRUE(layer().densitySuspended());
    EXPECT_NEAR(drawn().colPxF, 640.0 / 8192, 1e-9);
    EXPECT_NEAR(drawn().drawnEndMs - drawn().drawnStartMs, maxTime, 1e-3);
    EXPECT_DOUBLE_EQ(priceSpan(), maxPrice);
    // Axis drags far past the limits stop at them too; the gesture settles price on the
    // nearest whole-row rung inside the limit (the limit itself is no whole-row view here).
    for (int i = 0; i < 100; ++i) {
        ugr->view()->zoomTimeDrag(-240, 320);
        ugr->view()->zoomPriceDrag(-240, 160);
    }
    ugr->view()->endZoomGesture();
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_EQ(timeSpan(), maxTime);
    EXPECT_LE(priceSpan(), maxPrice);
    EXPECT_GT(priceSpan(), maxPrice / 2.5);
    EXPECT_FALSE(drawn().step().freePrice) << "whole rows of the drawn tick";
}

// The input route on the real chart QML (DepthChartView.qml): a synthesized
// wheel reaches UnifiedGridRenderer and changes the viewport exactly once; the
// price axis WheelHandler zooms price only; a time-axis MouseArea drag obeys the
// independent 8192-interval camera maximum.
TEST(UgrInput, InputRouteReachesTheChartAndAxisAreasOncePerWheel) {
    QQuickView view;
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.rootContext()->setContextProperty("uiTheme", nullptr);
    view.rootContext()->setContextProperty("dataSource", nullptr);
    view.rootContext()->setContextProperty("chartModeController", nullptr);
    view.setSource(QUrl::fromLocalFile(testpaths::qsource("libs/gui/qml/DepthChartView.qml")));
    ASSERT_EQ(view.status(), QQuickView::Ready) << view.errors().value(0).toString().toStdString();
    view.resize(1000, 600);
    view.rootObject()->setSize(QSizeF(1000, 600)); // the view is never exposed: size the root directly
    QCoreApplication::processEvents();
    auto *ugr = view.rootObject()->findChild<UnifiedGridRenderer *>("unifiedGridRenderer");
    ASSERT_TRUE(ugr);
    ugr->setHeatmapService(&lab::LabData::instance().service());
    ugr->setActiveSymbol("BTC-USD");
    ugr->view()->setTimeframe(int(minute));
    const int64_t lo = epoch + kHourMs;
    ugr->view()->setViewport(lo, lo + 60 * minute, 99'900, 100'300);
    QCoreApplication::processEvents();
    int changes = 0;
    QObject::connect(ugr->getViewState(), &GridViewState::viewportChanged, ugr, [&] { ++changes; });
    AgentApi::InputDispatcher input;
    const QRectF chart = ugr->mapRectToScene(ugr->boundingRect());
    ASSERT_GT(chart.width(), 500);
    auto apply = [&](const char *kind, const char *target, double x, double y, int delta = 0) {
        AgentApi::InputCommand c{kind, target, x, y, delta, {}};
        return input.apply(&view, chart, c).status;
    };
    auto *state = ugr->getViewState();
    auto timeSpan = [&] { return double(state->getVisibleTimeEnd() - state->getVisibleTimeStart()); };
    auto priceSpan = [&] { return state->getMaxPrice() - state->getMinPrice(); };
    const double time0 = timeSpan(), price0 = priceSpan();
    ASSERT_EQ(apply("wheel", "chart", 300, 200, 120), 200);
    EXPECT_EQ(changes, 1) << "one wheel, one viewport change";
    EXPECT_LT(timeSpan(), time0);
    EXPECT_LT(priceSpan(), price0);
    const double time1 = timeSpan();
    ASSERT_EQ(apply("wheel", "priceAxis", 20, 200, 120), 200);
    EXPECT_EQ(changes, 2) << "the price axis WheelHandler: one change";
    EXPECT_EQ(timeSpan(), time1) << "price only";
    {
        // A trackpad scroll on the price axis: the WheelHandler passes the pixel delta
        // and the scroll phase through, so it zooms continuously (x1.02 for 40 angle
        // units, from the window the camera draws), not as a notch.
        auto *axis = view.rootObject()->findChild<QQuickItem *>("priceAxisControl");
        ASSERT_TRUE(axis);
        const QPointF axisAt = axis->mapToScene(QPointF(axis->width() / 2, axis->height() / 2));
        auto scroll = [&](Qt::ScrollPhase phase, int angle) {
            QWheelEvent e(axisAt, view.mapToGlobal(axisAt), {0, angle / 4}, {0, angle}, Qt::NoButton, Qt::NoModifier,
                          phase, false);
            QCoreApplication::sendEvent(&view, &e);
        };
        const auto cam0 = ugr->rasterCameraNow(false);
        const double before = cam0.valid ? cam0.drawnMaxPrice - cam0.drawnMinPrice : priceSpan();
        scroll(Qt::ScrollBegin, 0);
        scroll(Qt::ScrollUpdate, 40);
        const double during = priceSpan();
        scroll(Qt::ScrollEnd, 0);
        EXPECT_NEAR(during, before / 1.02, before * 1e-9) << "continuous, not a notch";
        EXPECT_FALSE(ugr->zoomGesturing()) << "ScrollEnd ends it";
        changes = 2;
    }
    // Time axis drag outward far past the clamp (MouseArea zoomTimeDrag, the release
    // settles on the nearest rung).
    ASSERT_EQ(apply("dragStart", "timeAxis", 500, 10), 200);
    for (int x = 480; x > 0; x -= 20) ASSERT_EQ(apply("dragMove", "timeAxis", x, 10), 200);
    ASSERT_EQ(apply("dragEnd", "timeAxis", 20, 10), 200);
    EXPECT_GT(changes, 2);
    const double dpr = view.effectiveDevicePixelRatio();
    EXPECT_DOUBLE_EQ(timeSpan(), 8192.0 * minute) << "the axis drag uses the independent camera maximum";
    const double timeSpanBefore = timeSpan();
    // A double-click on either axis (QML MouseArea onDoubleClicked) is one viewport
    // change. Price: auto price scale on, the visible candles fitted.
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int64_t t = epoch; t < epoch + 4 * kHourMs; t += minute)
        bars.push_back({t, t + minute, 101'000, 101'200, 100'800, 101'000, 1.0, true, 0, false});
    buffer.applyHistory("BTC-USD", 60000, bars);
    ugr->setCandleBuffer(&buffer);
    ASSERT_FALSE(ugr->view()->autoPriceScale()) << "the axis zooms turned it off";
    int before = changes;
    ASSERT_EQ(apply("doubleClick", "priceAxis", 20, 200), 200);
    EXPECT_EQ(changes - before, 1) << "price axis double-click: one change";
    EXPECT_TRUE(ugr->view()->autoPriceScale()) << "the price-axis double-click turns it on";
    // With resolution, the fit widens to whole rows at the Manual tick
    // or its one-pixel floor. Before resolution, the raw bounds are exact.
    auto checkPriceFit = [&] {
        auto* layer = ugr->gpuHeatmapLayer();
        const double rawLo = 100'800 - 400 * UnifiedGridRenderer::kFitPriceMargin;
        const double rawHi = 101'200 + 400 * UnifiedGridRenderer::kFitPriceMargin;
        if (layer->hasCurrentResolution()) {
            const auto predicted = layer->predictTickUnits({double(state->getVisibleTimeStart()),
                double(state->getVisibleTimeEnd()), state->getMinPrice(), state->getMaxPrice()});
            ASSERT_GT(predicted, 0);
            const double P = chart_raster::devicePixels(ugr->height(), dpr) *
                             double(predicted) / layer->priceScale() / priceSpan();
            EXPECT_NEAR(P, std::round(P), 1e-8);
            EXPECT_GE(P, 1);
            EXPECT_LE(state->getMinPrice(), rawLo);
            EXPECT_GE(state->getMaxPrice(), rawHi);
        } else {
            EXPECT_EQ(state->getMinPrice(), rawLo);
            EXPECT_EQ(state->getMaxPrice(), rawHi);
        }
    };
    checkPriceFit();
    // A price-axis drag turns it off.
    ASSERT_EQ(apply("dragStart", "priceAxis", 20, 200), 200);
    ASSERT_EQ(apply("dragMove", "priceAxis", 20, 260), 200);
    ASSERT_EQ(apply("dragEnd", "priceAxis", 20, 260), 200);
    EXPECT_FALSE(ugr->view()->autoPriceScale()) << "a price-axis drag turns it off";
    // The "A" toggle in the axis corner: a click turns it on (fitted), another off.
    auto *button = view.rootObject()->findChild<QQuickItem *>("autoPriceScaleButton");
    ASSERT_TRUE(button);
    EXPECT_TRUE(button->isVisible()) << "always shown (one renderer)";
    auto click = [&] {
        const QPointF at = button->mapToScene(QPointF(button->width() / 2, button->height() / 2));
        for (auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
            QMouseEvent event(type, at, at, view.mapToGlobal(at), Qt::LeftButton,
                              type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(&view, &event);
        }
    };
    before = changes;
    click();
    EXPECT_TRUE(ugr->view()->autoPriceScale()) << "the A toggle turns it on";
    EXPECT_EQ(changes - before, 1);
    checkPriceFit();
    QElapsedTimer pause; // not a double-click
    pause.start();
    while (pause.elapsed() < 600) QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    click();
    EXPECT_FALSE(ugr->view()->autoPriceScale()) << "and off";
    // Time: the default view (follow-live and auto price scale on).
    QElapsedTimer waited; // the reset needs the recording's availability (data thread)
    waited.start();
    while (ugr->gpuHeatmapLayer()->liveAnchorMs() <= 0 && waited.elapsed() < 10'000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    ASSERT_GT(ugr->gpuHeatmapLayer()->liveAnchorMs(), 0);
    before = changes;
    ASSERT_EQ(apply("doubleClick", "timeAxis", 500, 10), 200);
    EXPECT_EQ(changes - before, 1) << "time axis double-click: one change";
    EXPECT_TRUE(ugr->view()->autoScrollEnabled());
    EXPECT_TRUE(ugr->view()->autoPriceScale());
    const double span = double(state->getVisibleTimeEnd() - state->getVisibleTimeStart());
    EXPECT_EQ(state->getVisibleTimeEnd(),
              epoch + 4 * kHourMs + std::max<int64_t>(minute, int64_t(span * 0.08))) << "the live edge, padded";
    EXPECT_LT(span, 0.5 * timeSpanBefore) << "the default span, not the clamped zoom-out";
    ugr->setCandleBuffer(nullptr);
    ugr->setHeatmapService(nullptr); // its controller goes now
}
// Real QML delivery verifies that WheelHandler accepts both mouse and precise
// scrolls even when Cocoa reports a sticky TouchPad type on their shared device.
TEST(UgrInput, MacMouseAndPreciseScrollReachBothAxisWheelHandlers) {
    QQuickView view;
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.rootContext()->setContextProperty("uiTheme", nullptr);
    view.rootContext()->setContextProperty("dataSource", nullptr);
    view.rootContext()->setContextProperty("chartModeController", nullptr);
    view.setSource(QUrl::fromLocalFile(testpaths::qsource("libs/gui/qml/DepthChartView.qml")));
    ASSERT_EQ(view.status(), QQuickView::Ready) << view.errors().value(0).toString().toStdString();
    view.resize(1000, 600);
    view.rootObject()->setSize({1000, 600}); // never expose a native GUI window
    QCoreApplication::processEvents();
    auto* chart = view.rootObject()->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    ASSERT_TRUE(chart);
    chart->setHeatmapService(&lab::LabData::instance().service());
    chart->setActiveSymbol("BTC-USD");
    chart->view()->setTimeframe(int(minute));
    const QPointingDevice mouse("notched mouse", 124, QInputDevice::DeviceType::Mouse,
                                QPointingDevice::PointerType::Generic, QInputDevice::Capability::Position, 1, 0);
    const QPointingDevice pad("precise scroll", 125, QInputDevice::DeviceType::TouchPad,
                              QPointingDevice::PointerType::Finger,
                              QInputDevice::Capability::Position | QInputDevice::Capability::PixelScroll, 2, 0);
    for (const char* name : {"priceAxisControl", "timeAxisControl"}) {
        SCOPED_TRACE(name);
        auto* axis = view.rootObject()->findChild<QQuickItem*>(name);
        ASSERT_TRUE(axis);
        const auto at = axis->mapToScene({axis->width() / 2, axis->height() / 2});
        auto reset = [&] {
            chart->view()->endZoomGesture();
            chart->view()->setViewport(epoch + kHourMs, epoch + 2 * kHourMs, 99900, 100300);
            QCoreApplication::processEvents();
        };
        auto send = [&](int angle, int pixels, Qt::ScrollPhase phase, const QPointingDevice& device,
                        Qt::MouseEventSource source) {
            QWheelEvent event(at, view.mapToGlobal(at), {0, pixels}, {0, angle}, Qt::NoButton,
                              Qt::NoModifier, phase, false, source, &device);
            QCoreApplication::sendEvent(&view, &event);
        };
        for (const int direction : {1, -1}) {
            reset();
            const auto version = chart->getViewState()->getViewportVersion();
            send(direction * 120, direction > 0 ? 2 : -6, Qt::NoScrollPhase, mouse, Qt::MouseEventNotSynthesized);
            EXPECT_EQ(chart->getViewState()->getViewportVersion(), version + 1);
            EXPECT_FALSE(chart->zoomGesturing()) << "mouse pixels must route to a click";
            EXPECT_FALSE(chart->gestureSettlePending());
        }
        reset();
        send(0, 0, Qt::ScrollBegin, pad, Qt::MouseEventSynthesizedBySystem);
        const auto version = chart->getViewState()->getViewportVersion();
        send(30, 15, Qt::ScrollUpdate, pad, Qt::MouseEventSynthesizedBySystem);
        EXPECT_GT(chart->getViewState()->getViewportVersion(), version);
        EXPECT_TRUE(chart->zoomGesturing()) << "WheelHandler must accept a synthesized TouchPad scroll";
        send(0, 0, Qt::ScrollEnd, pad, Qt::MouseEventSynthesizedBySystem);
        EXPECT_FALSE(chart->zoomGesturing());
        // Reuse the very same TouchPad-typed device after the precise stream,
        // but now send ordinary mouse notches (Cocoa's shared deviceID 0).
        for (const int direction : {1, -1}) {
            reset();
            const auto afterScroll = chart->getViewState()->getViewportVersion();
            send(direction * 120, direction > 0 ? 2 : -6, Qt::NoScrollPhase, pad, Qt::MouseEventNotSynthesized);
            EXPECT_EQ(chart->getViewState()->getViewportVersion(), afterScroll + 1);
            EXPECT_FALSE(chart->zoomGesturing()) << "a sticky TouchPad type must not veto a mouse notch";
            EXPECT_FALSE(chart->gestureSettlePending());
        }
    }
    chart->view()->endZoomGesture();
    chart->setHeatmapService(nullptr);
}

// Use the same QML and independent layer toggle API as the running chart. No GPU is needed.
TEST(UgrInput, EveryLayerMixHasFieldsVolumeCandlesProfilesBubblesThenText) {
    QQuickView view;
    view.rootContext()->setContextProperty("uiTheme", nullptr);
    view.rootContext()->setContextProperty("dataSource", nullptr);
    view.rootContext()->setContextProperty("chartModeController", nullptr);
    view.setSource(QUrl::fromLocalFile(testpaths::qsource("libs/gui/qml/DepthChartView.qml")));
    ASSERT_EQ(view.status(), QQuickView::Ready) << view.errors().value(0).toString().toStdString();
    auto* candles = view.rootObject()->findChild<CandlestickOverlayItem*>();
    auto* volume = view.rootObject()->findChild<VolumeBarOverlayItem*>();
    auto* bubbles = view.rootObject()->findChild<TradeBubbleOverlayItem*>();
    auto* chart = view.rootObject()->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    auto* profiles = view.rootObject()->findChild<QQuickItem*>("chartProfiles");
    auto* text = view.rootObject()->findChild<QQuickItem*>("chartForeground");
    ASSERT_TRUE(volume && candles && bubbles && chart && profiles && text);
    for (auto* item : {static_cast<QQuickItem*>(volume), static_cast<QQuickItem*>(candles), static_cast<QQuickItem*>(bubbles), profiles, text})
        EXPECT_EQ(item->parentItem(), chart);
    const auto candleDepth = candles->z();
    const std::array<const char*, 3> names{"heatmap", "footprint", "profiles"};
    for (int mix = 0; mix < 8; ++mix) {
        SCOPED_TRACE(mix);
        for (int i = 0; i < names.size(); ++i) chart->layers()->setLayerEnabled(names[i], bool(mix & (1 << i)));
        EXPECT_EQ(chart->layers()->heatmapEnabled(), bool(mix & 1));
        EXPECT_EQ(chart->layers()->footprintEnabled(), bool(mix & 2));
        EXPECT_EQ(chart->layers()->profilesEnabled(), bool(mix & 4));
        for (bool above : {true, false}) {
            heatmap::HeatmapChartSettings settings;
            settings.tradesAboveCandles = above;
            chart->setHeatmapChartSettings(settings);
            EXPECT_EQ(candles->z(), candleDepth);
            EXPECT_EQ(volume->z(), chart::depth(chart::ChartDepth::Volume));
            EXPECT_GT(volume->z(), chart::depth(chart::ChartDepth::Fields));
            EXPECT_LT(volume->z(), candles->z());
            EXPECT_LT(volume->z(), bubbles->z());
            EXPECT_GT(candles->z(), chart::depth(chart::ChartDepth::Fields)); // the parent's field nodes draw first
            EXPECT_LT(candles->z(), profiles->z());
            EXPECT_LT(profiles->z(), text->z());
            EXPECT_LT(bubbles->z(), text->z());
            if (above) EXPECT_GT(bubbles->z(), profiles->z());
            else {
                EXPECT_GT(bubbles->z(), chart::depth(chart::ChartDepth::Fields));
                EXPECT_LT(bubbles->z(), candles->z());
            }
        }
    }
}
TEST(UgrInput, QmlStackingNeverDependsOnLayerEnableFlags) {
    QFile qml(testpaths::qsource("libs/gui/qml/DepthChartView.qml"));
    ASSERT_TRUE(qml.open(QIODevice::ReadOnly));
    const auto lines = QString::fromUtf8(qml.readAll()).split('\n');
    for (const auto& line : lines) {
        if (!line.trimmed().startsWith("z:")) continue;
        EXPECT_FALSE(line.contains("LayerEnabled") || line.contains("layers.")) << line.toStdString();
    }
}

TEST(UgrInput, LayerOutputLinksAreIsolatedAcrossWindows) {
    for (bool sourceFirst : {true, false}) {
        QQuickWindow first, second;
        QQuickItem host;
        host.setParentItem(first.contentItem());
        chart::LayerRegistry registry;
        registry.bindOutputs(host);
        std::unique_ptr<QSGNode> oldOwner(registry.createRoot(nullptr));
        std::unique_ptr<QSGNode> oldSurface(registry.createOutputRoot(chart::LayerPlane::Profiles));
        auto* oldContent = oldSurface->firstChild();
        host.setParentItem(second.contentItem());
        std::unique_ptr<QSGNode> owner(registry.createRoot(nullptr));
        std::unique_ptr<QSGNode> surface(registry.createOutputRoot(chart::LayerPlane::Profiles));
        auto* content = surface->firstChild();
        ASSERT_NE(content, oldContent);
        if (sourceFirst) { oldOwner.reset(); oldSurface.reset(); }
        else { oldSurface.reset(); oldOwner.reset(); }
        EXPECT_EQ(surface->firstChild(), content);
        EXPECT_EQ(content->parent(), surface.get());
    }
}

// DepthChartView's root `symbol` property shadowed the
// context property QmlSceneController set, so the candle overlay and the paper-trade
// model stayed on BTC-USD after a symbol switch.
TEST(UgrInput, CandlesFollowTheActiveSymbol) {
    QQuickView view;
    view.rootContext()->setContextProperty("uiTheme", nullptr);
    view.rootContext()->setContextProperty("dataSource", nullptr);
    view.rootContext()->setContextProperty("chartModeController", nullptr);
    view.setSource(QUrl::fromLocalFile(testpaths::qsource("libs/gui/qml/DepthChartView.qml")));
    ASSERT_EQ(view.status(), QQuickView::Ready) << view.errors().value(0).toString().toStdString();
    auto *candles = view.rootObject()->findChild<CandlestickOverlayItem *>();
    auto *paper = view.rootObject()->findChild<PaperTradeOverlayModel *>("paperTradeOverlayModel");
    ASSERT_TRUE(candles);
    ASSERT_TRUE(paper);
    QmlSceneController scene(&view);
    scene.updateSymbolInContext("ETH-USD");
    EXPECT_EQ(candles->symbol(), QString("ETH-USD")) << "the candles follow the active symbol";
    EXPECT_EQ(paper->symbol(), QString("ETH-USD"));
    scene.updateSymbolInContext("BTC-USD");
    EXPECT_EQ(candles->symbol(), QString("BTC-USD"));
}

// A std::runtime_error from a chunk build or an availability scan must become a
// failed request (the fetcher retries it), never leave the transport's Qt slot.
// This executable used to link vcpkg's libskia.a, whose private `typeinfo for
// std::exception` made `catch (const std::exception &)` miss a libc++-thrown
// std::runtime_error: before the catch (...) fix this test aborted in
// std::terminate (FM-145). skia is gone now (tests/link guards that); the test
// still pins the transport's own no-throw-out-of-slot behaviour.
TEST(LocalChunkTransportFaults, ARuntimeErrorBecomesAFailedReplyAndTheWorkerSurvives) {
    ASSERT_NE(fixtureDir, nullptr);
    std::atomic<int> builds{0}, scans{0};
    heatmap::LocalChunkTransport::TestHooks hooks;
    hooks.pollIntervalMs = 0;
    hooks.beforeAvailability = [&](recording::Hmc2Reader &, std::stop_token) {
        if (++scans == 2) throw std::runtime_error("scripted availability failure");
    };
    hooks.beforeBuild = [&](recording::Hmc2Reader &, std::stop_token) {
        if (++builds == 1) throw std::runtime_error("scripted build failure");
    };
    heatmap::LocalChunkTransport local(fixtureDir->path().toStdString(), hooks);
    QEventLoop loop;
    std::optional<heatmap::ChunkAvailability> available;
    std::vector<quint64> received;
    std::vector<std::pair<quint64, QString>> failures;
    int availabilityCount = 0;
    QObject::connect(&local, &heatmap::ChunkTransport::availability, &loop, [&](heatmap::ChunkAvailability a) {
        available = std::move(a); ++availabilityCount; loop.quit();
    }, Qt::QueuedConnection);
    QObject::connect(&local, &heatmap::ChunkTransport::received, &loop, [&](quint64 id, heatmap::ChunkFramePtr) {
        received.push_back(id); loop.quit();
    }, Qt::QueuedConnection);
    QObject::connect(&local, &heatmap::ChunkTransport::failed, &loop,
                     [&](quint64 id, heatmap::OptionalChunkKey, QString code, QString) {
        failures.emplace_back(id, code); loop.quit();
    }, Qt::QueuedConnection);
    auto await = [&](const std::function<bool()> &done) {
        QTimer watchdog;
        watchdog.setSingleShot(true);
        QObject::connect(&watchdog, &QTimer::timeout, &loop, &QEventLoop::quit);
        watchdog.start(10'000);
        while (!done() && watchdog.isActive()) loop.exec();
        return done();
    };
    local.start({lab::kSymbol});
    ASSERT_TRUE(await([&] { return available.has_value(); }));
    ASSERT_FALSE(available->sources.empty());
    const std::string source = available->sources.front().id;

    // The first build throws: an error reply for that request, and the process lives.
    const auto bad = local.request(lab::kSymbol, source, minute, {epoch}, {});
    ASSERT_TRUE(await([&] { return !failures.empty(); }));
    EXPECT_EQ(failures.front().first, bad);
    EXPECT_EQ(failures.front().second, QStringLiteral("build_failed"));
    EXPECT_TRUE(received.empty());

    // The worker is still serving: a later request for a valid key succeeds.
    const auto good = local.request(lab::kSymbol, source, minute, {epoch}, {});
    ASSERT_TRUE(await([&] { return !received.empty(); }));
    EXPECT_EQ(received.front(), good);

    // A throwing availability scan keeps the last snapshot (it has no request to fail)
    // and does not stop the worker: the next request is still answered.
    local.refreshAvailability(lab::kSymbol); // scan 2 throws
    const auto after = local.request(lab::kSymbol, source, minute, {epoch + kHourMs}, {});
    ASSERT_TRUE(await([&] { return received.size() == 2; }));
    EXPECT_EQ(received.back(), after);
    EXPECT_EQ(availabilityCount, 1);
    EXPECT_EQ(failures.size(), 1u);
}
} // namespace

int main(int argc, char **argv) {
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    lab::selectQuickSceneGraph(); // before any QQuickWindow: Qt fixes the backend at the first one
    Q_INIT_RESOURCE(sentinel_ui_fonts);
    qmlRegisterModule("Sentinel", 1, 0);
    qmlRegisterType<UnifiedGridRenderer>("Sentinel", 1, 0, "UnifiedGridRenderer");
    qmlRegisterType<TimeAxisModel>("Sentinel", 1, 0, "TimeAxisModel");
    qmlRegisterType<PriceAxisModel>("Sentinel", 1, 0, "PriceAxisModel");
    qmlRegisterType<AlgoOverlayRenderer>("Sentinel", 1, 0, "AlgoOverlayRenderer");
    qmlRegisterType<PaperTradeOverlayModel>("Sentinel", 1, 0, "PaperTradeOverlayModel");
    qmlRegisterType<PaperTradeOverlayRenderer>("Sentinel", 1, 0, "PaperTradeOverlayRenderer");
    registerSentinelChartsTypes();
    ::testing::InitGoogleTest(&argc, argv);
    std::cout << "[sentinel] " << lab::describeRhi().toStdString() << std::endl;
    configureFixture();
    return RUN_ALL_TESTS();
}

// Price overlays now receive the price pane's real surface; there is no secondary clip.
TEST(UgrCandleCpu, CandleGeometryUsesThePriceSurfaceAtEveryStyle) {
    CandleTickFrameProvider provider;
    auto& frame = provider.frame;
    frame.activeTimeframeMs = 1000; frame.viewportValid = true;
    frame.viewportTimeStart = 1000; frame.viewportTimeEnd = 4000;
    frame.surfaceDpr = 1;
    CandleSeriesBuffer buffer;
    buffer.applyHistory("BTC-USD", 1000, {{1000, 2000, 96, 103, 95, 97, 1}});
    CandleTickGeometryItem candles;
    candles.setSymbol("BTC-USD"); candles.setTimeframeMs(1000);
    candles.setCandleBuffer(&buffer); candles.setMappingProvider(&provider);
    std::unique_ptr<QSGNode> root;
    for (int height : {180, 100}) for (int style : {0, 1, 2}) {
        frame.surfaceBounds = {0, 0, 300, double(height)};
        frame.raster = chart_raster::computeRaster({1000, 4000, 95, 105, {}, 1000, 1, 300, double(height), 1}, {});
        frame.mapping = chart_raster::toMapping(frame.raster);
        candles.setSize({300, double(height)}); candles.setCandleStyle(style);
        root.reset(candles.updatePaintNode(root.release(), nullptr));
        ASSERT_EQ(root->childCount(), 2);
        EXPECT_EQ(root->firstChild()->type(), QSGNode::GeometryNodeType);
    }
}

namespace {
class PaneLifecycleProvider : public CandleTickFrameProvider {
public:
    PaneLifecycleProvider() {
        frame.activeTimeframeMs = 1000; frame.viewportValid = true;
        frame.viewportTimeStart = 1000; frame.viewportTimeEnd = 4000;
        frame.surfaceDpr = 1;
        frame.surfaceBounds = {0, 0, 300, 180};
        frame.raster = chart_raster::computeRaster({1000, 4000, 95, 105, {}, 1000, 1, 300, 180, 1}, {});
        frame.mapping = chart_raster::toMapping(frame.raster);
        tradeBubbleRenderFrame()->mapping = frame.mapping;
    }
};
class BubbleLifecycleItem : public TradeBubbleOverlayItem {
public:
    using TradeBubbleOverlayItem::updatePaintNode;
};
}

TEST(UgrCandleCpu, PaneLifecycleSurvivesAttachedItemWindowAndRendererTeardown) {
    for (bool volumeOnly : {false, true}) for (int repeat = 0; repeat < 4; ++repeat) for (int order = 0; order < 3; ++order) {
        SCOPED_TRACE(::testing::Message() << "repeat=" << repeat << " order=" << order);
        auto window = std::make_unique<QQuickWindow>();
        auto provider = std::make_unique<PaneLifecycleProvider>();
        auto candles = std::make_unique<CandleTickGeometryItem>(volumeOnly);
        auto bubbles = std::make_unique<BubbleLifecycleItem>();
        CandleSeriesBuffer buffer;
        buffer.applyHistory("BTC-USD", 1000, {{1000, 2000, 96, 103, 95, 97, 1}});
        candles->setSize({300, 180}); candles->setSymbol("BTC-USD"); candles->setTimeframeMs(1000);
        candles->setCandleBuffer(&buffer); candles->setMappingProvider(provider.get());
        bubbles->setRenderer(provider.get());
        candles->setParentItem(window->contentItem()); bubbles->setParentItem(window->contentItem());
        std::unique_ptr<QSGNode> candleRoot(candles->updatePaintNode(nullptr, nullptr));
        std::unique_ptr<QSGNode> bubbleRoot(bubbles->updatePaintNode(nullptr, nullptr));
        for (auto* embedded = bubbleRoot->firstChild()->firstChild(); embedded; embedded = embedded->firstChild())
            EXPECT_FALSE(embedded->flags().testFlag(QSGNode::OwnedByParent));
        for (bool enabled : {true, false, true}) {
            candles->setVisible(enabled);
            window->afterSynchronizing();
            EXPECT_EQ(candleRoot->childCount(), volumeOnly ? 3 : 2);
        }
        if (order == 0) {
            candles.reset(); candleRoot.reset(); // attached item dies before its window/root
            bubbles.reset(); bubbleRoot.reset();
            window->afterSynchronizing();
        } else if (order == 1) {
            window.reset(); // visual parent disappears while the items and roots remain
            candleRoot.reset(candles->updatePaintNode(candleRoot.release(), nullptr));
            bubbleRoot.reset(bubbles->updatePaintNode(bubbleRoot.release(), nullptr));
        } else {
            provider.reset(); // renderer dies before overlay items and their render roots
            window->afterSynchronizing();
            provider = std::make_unique<PaneLifecycleProvider>();
            candles->setMappingProvider(provider.get()); bubbles->setRenderer(provider.get());
            candleRoot.reset(); bubbleRoot.reset();
            window->afterSynchronizing(); // dead roots must have cleared both typed links
            candleRoot.reset(candles->updatePaintNode(nullptr, nullptr));
            bubbleRoot.reset(bubbles->updatePaintNode(nullptr, nullptr));
            window->afterSynchronizing();
        }
    }
}


namespace {
class VolumeGeometryItem : public VolumeBarOverlayItem {
public:
    using VolumeBarOverlayItem::updatePaintNode;
    int polishes = 0;
    void updatePolish() override { ++polishes; VolumeBarOverlayItem::updatePolish(); }
};
class VolumePaneGeometry : public ChartPaneItem {
public:
    void attach(VolumeGeometryItem& feed) {
        setKind(Volume);
        setSize({feed.width(), 64});
        setParentItem(feed.window()->contentItem());
        setMappingProvider(feed.mappingProvider());
        ASSERT_TRUE(feed.setProperty("paneActive", true));
        feed.setVisible(false);
    }
    void submit() { root.reset(updatePaintNode(root.release(), nullptr)); }
    QSGGeometry* geometry() const {
        return static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
    }
    uint64_t draws() const { return chart_panes::drawCount(root.get()); }
    std::unique_ptr<QSGNode> root;
};
class VolumeFrameProvider : public CandleTickFrameProvider {
public:
    mutable int reads = 0;
    MappingFrameContext currentFrameContext() const override { ++reads; return frame; }
    chart_raster::RasterCamera rasterCameraNow(bool = true) const override { ++reads; return frame.raster; }
    std::shared_ptr<PaneRenderSource> paneRenderSource() const override {
        ++reads;
        return CandleTickFrameProvider::paneRenderSource();
    }
    chart::FootprintPresentation* footprintPresentation() override {
        ++reads;
        return CandleTickFrameProvider::footprintPresentation();
    }
    void publish() { CandleTickFrameProvider::paneRenderSource()->mapping = frame; }
};
struct VolumeCpuScene {
    VolumeFrameProvider provider;
    CandleSeriesBuffer buffer;
    QQuickWindow window;
    VolumeGeometryItem volume;
    std::unique_ptr<QSGNode> root;
    VolumeCpuScene(int tf, double dpr, int column) {
        auto& f = provider.frame;
        f.activeTimeframeMs = tf; f.viewportValid = true;
        f.viewportTimeStart = tf; f.viewportTimeEnd = 4 * tf;
        f.surfaceDpr = dpr;
        const double width = column * 3 / dpr;
        f.surfaceBounds = {0, 0, width, 200};
        f.raster = chart_raster::computeRaster({tf, 4 * tf, 95, 105, {}, double(tf), 1, width, 200, dpr}, {});
        f.mapping = chart_raster::toMapping(f.raster);
        buffer.applyHistory("BTC-USD", tf, {{0, tf, 99, 103, 98, 102, 10000},
            {tf, 2 * tf, 99, 103, 98, 102, 2}, {2 * tf, 3 * tf, 102, 103, 98, 99, 4},
            {3 * tf, 4 * tf, 99, 103, 98, 102, 1}, {4 * tf, 5 * tf, 99, 103, 98, 102, 20000}});
        volume.setParentItem(window.contentItem());
        volume.setSize({width, 200}); volume.setSymbol("BTC-USD"); volume.setTimeframeMs(tf);
        volume.setCandleBuffer(&buffer); volume.setMappingProvider(&provider);
        update();
    }
    ~VolumeCpuScene() { root.reset(); volume.setParentItem(nullptr); }
    void paint() {
        root.reset(volume.updatePaintNode(root.release(), nullptr));
        provider.publish(); // The chart can submit after the overlay in the same sync.
        window.afterSynchronizing();
    }
    void update() { volume.updatePolish(); paint(); }
    QSGGeometryNode* barNode() {
        auto* content = root.get();
        if (content->firstChild()->type() == QSGNode::ClipNodeType) content = content->firstChild();
        return static_cast<QSGGeometryNode*>(content->lastChild());
    }
    QSGGeometry* geometry() { return barNode()->geometry(); }
    QSGGeometry* edges() { return static_cast<QSGGeometryNode*>(barNode()->firstChild())->geometry(); }
    void join(std::vector<CandleSeriesBuffer::CandleBar> bars) {
        ASSERT_TRUE(volume.setProperty("volumeConnected", true));
        buffer.replaceObserved(volume.symbol(), 1000, std::move(bars));
        update();
    }
};
// The device columns whose pixel centres carry a dark edge on one device row.
// A column appears once per edge over it, so ink that blends twice shows up.
std::vector<int> inkedColumns(const QSGGeometry* edges, double dpr, int columns, int row) {
    std::vector<int> result;
    const auto* v = edges->vertexDataAsColoredPoint2D();
    const double y = (row + .5) / dpr;
    for (int column = 0; column < columns; ++column) {
        const double x = (column + .5) / dpr;
        for (int i = 0; i < edges->vertexCount(); i += 6)
            if (v[i].x <= x && x < v[i + 2].x && v[i].y <= y && y < v[i + 1].y) result.push_back(column);
    }
    return result;
}
}
TEST(UgrCandleCpu, ConnectedVolumeSharesTimeEdgesButPreservesMissingAndShortSessions) {
    for (const double dpr : {1., 1.5, 2.}) {
        VolumeCpuScene scene(1000, dpr, 180);
        scene.volume.setMaxBodyPx(7);
        scene.volume.setBodyFraction(.4);
        ASSERT_TRUE(scene.volume.setProperty("volumeConnected", true));
        scene.update();
        ASSERT_EQ(scene.geometry()->vertexCount(), 18);
        const auto* v = scene.geometry()->vertexDataAsColoredPoint2D();
        for (int i = 0; i < 3; ++i) {
            EXPECT_FLOAT_EQ(v[i*6].x, float(i*180 / dpr));
            EXPECT_FLOAT_EQ(v[i*6+2].x, float((i+1)*180 / dpr));
        }
        EXPECT_FLOAT_EQ(v[2].x, v[6].x);
        EXPECT_FLOAT_EQ(v[8].x, v[12].x);
        ASSERT_TRUE(scene.volume.setProperty("volumeConnected", false));
        scene.update();
        v = scene.geometry()->vertexDataAsColoredPoint2D();
        EXPECT_LT(v[2].x, v[6].x);
        ASSERT_TRUE(scene.volume.setProperty("volumeConnected", true));
        scene.volume.setSymbol("EQ:AAPL");
        scene.buffer.replaceObserved("EQ:AAPL", 1000, {
            {1000, 1600, 1, 2, 1, 2, 7}, {1600, 1800, 2, 2, 1, 1, 4},
            {1800, 2300, 1, 2, 1, 2, 0}, {3100, 3750, 2, 2, 1, 1, 1}});
        scene.update();
        ASSERT_EQ(scene.geometry()->vertexCount(), 18);
        v = scene.geometry()->vertexDataAsColoredPoint2D();
        const auto& m = scene.provider.frame.mapping;
        EXPECT_FLOAT_EQ(v[2].x, m.timeToScreenX(1600));
        EXPECT_FLOAT_EQ(v[2].x, v[6].x);
        EXPECT_FLOAT_EQ(v[8].x, m.timeToScreenX(1800));
        EXPECT_FLOAT_EQ(v[12].x, m.timeToScreenX(3100));
        EXPECT_FLOAT_EQ(v[14].x, m.timeToScreenX(3750));
        EXPECT_LT(v[8].x, v[12].x);
    }
}
TEST(UgrCandleCpu, JoinedVolumeKeepsTheSharedBoundaryExactForAPartiallyVisibleBar) {
    VolumeCpuScene scene(1000, 1.5, 31);
    ASSERT_TRUE(scene.volume.setProperty("volumeConnected", true));
    auto& f = scene.provider.frame;
    // Leave two device pixels of the first column at the left of the plot.
    f.raster.free = true;
    f.raster.leftF += 29;
    f.mapping = chart_raster::toMapping(f.raster);
    scene.update();
    ASSERT_GE(scene.geometry()->vertexCount(), 12);
    const auto* v = scene.geometry()->vertexDataAsColoredPoint2D();
    ASSERT_LT(v[0].x, 0.f);
    EXPECT_FLOAT_EQ(v[6].x, 2.f / 1.5f);
    EXPECT_EQ(v[2].x, v[6].x);
    scene.join({{1000, 2000, 1, 2, 1, 2, 2}, {2000, 3000, 1, 2, 1, 2, 4}});
    const std::vector<int> seams{2, 32};
    EXPECT_EQ(inkedColumns(scene.edges(), 1.5, 93, 290), seams) << "the cut bar leaves the seam to its taller neighbour";
}

TEST(UgrCandleCpu, JoinedVolumeDrawsOneStraightSeamInsideTheTallerBar) {
    struct Case {
        std::array<double, 3> volume;
        std::vector<int> shared, above; // dark columns below and above the shorter bars' tops
    };
    const auto check = [](double dpr, int c, const Case& expected) {
        const auto& [volume, shared, above] = expected;
        SCOPED_TRACE(::testing::Message() << "dpr=" << dpr << " column=" << c << " volumes=" << volume[0] << ","
                                          << volume[1] << "," << volume[2]);
        VolumeCpuScene scene(1000, dpr, c);
        scene.join({{1000, 2000, 1, 2, 1, 2, volume[0]}, {2000, 3000, 2, 2, 1, 1, volume[1]},
                    {3000, 4000, 1, 2, 1, 2, volume[2]}});
        // The band is 44 logical pixels: volume 4 fills it and volume 2 fills half.
        const int bottom = qRound(200 * dpr), step = qRound(178 * dpr), top = qRound(156 * dpr);
        const auto inked = [&](int row) { return inkedColumns(scene.edges(), dpr, 3 * c, row); };
        for (int row = top + 1; row < bottom - 1; ++row)
            if (row != step) ASSERT_EQ(inked(row), row < step ? above : shared) << "device row " << row;
        // The horizontal rims must continue each tall side without a hole or a second coat.
        for (int row : {top, step, bottom - 1}) {
            const auto columns = inked(row);
            for (int side : above)
                ASSERT_EQ(std::count(columns.begin(), columns.end(), side), 1) << "row " << row << " side " << side;
        }
    };
    // Four device pixels is the narrowest bar with an edge. At 1.5x its logical width rounds just below 4 / 1.5.
    for (double dpr : {1., 1.5, 2.}) for (int c : {4, 40}) {
        check(dpr, c, {{2, 4, 2}, {0, c, 2*c - 1, 3*c - 1}, {c, 2*c - 1}});
        check(dpr, c, {{4, 2, 4}, {0, c - 1, 2*c, 3*c - 1}, {0, c - 1, 2*c, 3*c - 1}});
        check(dpr, c, {{2, 2, 4}, {0, c - 1, 2*c, 3*c - 1}, {2*c, 3*c - 1}});
        check(dpr, c, {{4, 4, 2}, {0, c - 1, 2*c - 1, 3*c - 1}, {0, c - 1, 2*c - 1}});
    }
}

TEST(UgrCandleCpu, JoinedVolumeKeepsItsOwnEdgeBesideThinBarsGapsAndTheGutter) {
    for (double dpr : {1., 1.5, 2.}) {
        SCOPED_TRACE(dpr);
        VolumeCpuScene scene(1000, dpr, 40); // 25 ms per device pixel
        scene.volume.setSymbol("EQ:AAPL");
        // Device columns 0-24, a three-pixel bar 24-27, 27-51, a gap, 60-84 and a four-pixel bar 84-88.
        scene.join({{1000, 1600, 1, 2, 1, 2, 2}, {1600, 1675, 1, 2, 1, 2, 4}, {1675, 2275, 1, 2, 1, 2, 4},
                    {2500, 3100, 1, 2, 1, 2, 2}, {3100, 3200, 1, 2, 1, 2, 4}});
        ASSERT_EQ(scene.geometry()->vertexCount(), 5 * 6);
        const std::vector<int> shared{0, 23, 27, 50, 60, 84, 87}, above{27, 50, 84, 87};
        EXPECT_EQ(inkedColumns(scene.edges(), dpr, 120, qRound(190 * dpr)), shared);
        EXPECT_EQ(inkedColumns(scene.edges(), dpr, 120, qRound(167 * dpr)), above);
    }
    for (double dpr : {1., 2.}) {
        SCOPED_TRACE(dpr);
        VolumeCpuScene scene(1000, dpr, 40);
        VolumePaneGeometry pane;
        pane.attach(scene.volume);
        pane.setGutterWidth(68);
        const auto cropped = [&](double plot) {
            pane.setWidth(plot / dpr + 68);
            pane.submit();
            scene.join({{1000, 2000, 1, 2, 1, 2, 2}, {2000, 3000, 1, 2, 1, 2, 2}, {3000, 4000, 1, 2, 1, 2, 4}});
            const auto* edges = static_cast<QSGGeometryNode*>(pane.root->firstChild()->firstChild())->geometry();
            return inkedColumns(edges, dpr, 120, qRound(54 * dpr));
        };
        const std::vector<int> partial{0, 39, 80}, hidden{0, 39, 79};
        EXPECT_EQ(cropped(100), partial) << "a cut bar owns its seam but gets no edge at the gutter";
        EXPECT_EQ(cropped(80), hidden) << "a bar wholly under the gutter cannot take the seam";
        for (double plot : {83.6, 83.995})
            EXPECT_EQ(cropped(plot), hidden) << "under four pixels remain left of the gutter at " << plot;
    }
}

TEST(UgrCandleCpu, VolumeEdgesNeedFourWholeDevicePixelsUnlessTheColumnIsSnapped) {
    for (double dpr : {1., 1.5, 2.}) {
        SCOPED_TRACE(dpr);
        // Heights are continuous, so a bar a hair under four device pixels stays a plain mark.
        VolumeCpuScene scene(1000, dpr, 40);
        const auto rim = [&](double devicePx) {
            const double volume = 4 * devicePx / dpr / 44; // volume 4 is 44 logical pixels tall
            scene.join({{1000, 2000, 1, 2, 1, 2, 4}, {2000, 3000, 1, 2, 1, 2, volume}, {3000, 4000, 1, 2, 1, 2, 4}});
            const auto columns = inkedColumns(scene.edges(), dpr, 120, qRound(200 * dpr) - 1);
            return std::count_if(columns.begin(), columns.end(), [](int c) { return c >= 40 && c < 80; });
        };
        EXPECT_EQ(rim(3.995), 0);
        EXPECT_EQ(rim(4.01), 40);
        // 99 ms is 3.96 device pixels: four whole columns at rest, but too narrow while the camera moves.
        scene.volume.setSymbol("EQ:AAPL");
        scene.join({{2000, 2099, 1, 2, 1, 2, 4}});
        EXPECT_EQ(scene.edges()->vertexCount(), 4 * 6);
        auto& f = scene.provider.frame;
        f.raster.free = true;
        f.raster.leftF += .25;
        f.mapping = chart_raster::toMapping(f.raster);
        scene.update();
        ASSERT_EQ(scene.geometry()->vertexCount(), 6);
        EXPECT_EQ(scene.edges()->vertexCount(), 0);
    }
}

TEST(UgrCandleCpu, InsetVolumeEdgesLeaveTheBarBoundsAndSmallMarksIntact) {
    for (const double dpr : {1., 1.5, 2.}) {
        VolumeCpuScene scene(1000, dpr, 40);
        auto* border = static_cast<QSGGeometryNode*>(scene.barNode()->firstChild());
        ASSERT_NE(border, nullptr);
        auto* geometry = border->geometry();
        ASSERT_EQ(geometry->vertexCount(), 3 * 4 * 6);
        const auto* bars = scene.geometry()->vertexDataAsColoredPoint2D();
        const auto* ink = geometry->vertexDataAsColoredPoint2D();
        for (int i = 0; i < 3; ++i) {
            const auto* body = bars + 6 * i;
            const double w = body[2].x - body[0].x, h = body[1].y - body[0].y;
            double area = 0;
            for (int j = 0; j < 4; ++j, ink += 6) {
                EXPECT_GE(ink[0].x, body[0].x); EXPECT_LE(ink[2].x, body[2].x);
                EXPECT_GE(ink[0].y, body[0].y); EXPECT_LE(ink[1].y, body[1].y);
                const double dx = ink[2].x - ink[0].x, dy = ink[1].y - ink[0].y;
                EXPECT_NEAR(std::min(dx, dy) * dpr, 1, .0001);
                EXPECT_EQ(ink[0].r + ink[0].g + ink[0].b, 0);
                EXPECT_GT(ink[0].a, 0); EXPECT_LT(ink[0].a, 255);
                area += dx * dy;
            }
            EXPECT_NEAR(area, w*h - (w-2/dpr)*(h-2/dpr), .005);
        }
        const auto* storage = geometry->vertexData();
        const auto alpha = geometry->vertexDataAsColoredPoint2D()->a;
        scene.volume.setVolumeOpacity(.1); scene.update();
        EXPECT_EQ(geometry->vertexData(), storage);
        EXPECT_LT(geometry->vertexDataAsColoredPoint2D()->a, alpha);
        scene.volume.setHeight(3);
        scene.provider.frame.surfaceBounds.setHeight(3);
        scene.update();
        EXPECT_EQ(geometry->vertexCount(), 0);
    }
    VolumeCpuScene thin(1000, 2, 3);
    EXPECT_EQ(thin.geometry()->vertexCount(), 18);
    auto* outline = static_cast<QSGGeometryNode*>(thin.barNode()->firstChild());
    EXPECT_TRUE(!outline || !outline->geometry()->vertexCount());
}

TEST(UgrCandleCpu, VolumeBarsMatchC1BodiesAndScaleOnlyVisibleVolumeAtEveryTimeframe) {
    for (int tf : {100, 1000, 60000}) for (double dpr : {1., 2.}) for (int column : {1, 2, 3, 7, 14, 100, 200}) {
        if (column > chart_raster::maxColumnPixels(tf)) continue; // camera guarantees at least 1 ms/device px
        SCOPED_TRACE(::testing::Message() << "tf=" << tf << " dpr=" << dpr << " column=" << column);
        VolumeCpuScene scene(tf, dpr, column);
        ASSERT_EQ(scene.geometry()->vertexCount(), 18);
        for (const auto [fraction, cap] : {std::pair{0.85, 71}, std::pair{0.6, 80}}) {
            scene.volume.setBodyFraction(fraction); scene.volume.setMaxBodyPx(cap); scene.update();
            const auto* vertices = scene.geometry()->vertexDataAsColoredPoint2D();
            const auto& f = scene.provider.frame;
            for (int i = 0; i < 3; ++i) {
                const auto body = candle_pixels::body(f.mapping.timeToScreenX((i + 1) * tf),
                    f.mapping.timeToScreenX((i + 2) * tf), 0, 0, dpr,
                    candle_pixels::axisSnap(f.raster).x, true, fraction, cap);
                EXPECT_FLOAT_EQ(vertices[i * 6].x, body.x.lo);
                EXPECT_FLOAT_EQ(vertices[i * 6 + 2].x, body.x.hi);
                EXPECT_FLOAT_EQ(vertices[i * 6 + 1].y, 200);
                const double ratio = i == 0 ? 0.5 : i == 1 ? 1 : 0.25;
                EXPECT_FLOAT_EQ(vertices[i * 6].y, 200 - 44 * ratio);
            }
        }
    }
}
TEST(UgrCandleCpu, VolumeBarsUsePremultipliedDirectionColoursAndIndependentOpacity) {
    VolumeCpuScene scene(1000, 2, 50);
    scene.volume.setUpColor(QColor("#80C040")); scene.volume.setDownColor(QColor("#E04080"));
    scene.volume.setVolumeOpacity(0.45); scene.volume.setBodyOpacity(0.1); scene.update();
    const auto* v = scene.geometry()->vertexDataAsColoredPoint2D();
    for (int i = 0; i < 3; ++i) {
        const QColor c = i == 1 ? QColor("#E04080") : QColor("#80C040");
        EXPECT_EQ(v[i * 6].a, 115);
        EXPECT_EQ(v[i * 6].r, c.red() * 115 / 255);
        EXPECT_EQ(v[i * 6].g, c.green() * 115 / 255);
        EXPECT_EQ(v[i * 6].b, c.blue() * 115 / 255);
    }
}
TEST(UgrCandleCpu, VolumeBarsFollowThePricePaneSurfaceWithoutNewCandles) {
    VolumeCpuScene scene(100, 2, 50);
    auto* geometry = scene.geometry();
    auto* storage = geometry->vertexData();
    for (double height : {200., 140., 80.}) {
        auto& frame = scene.provider.frame;
        frame.surfaceBounds.setHeight(height);
        frame.mapping.drawRect.setHeight(height);
        scene.volume.setHeight(height);
        scene.update();
        EXPECT_EQ(scene.geometry(), geometry);
        EXPECT_EQ(geometry->vertexData(), storage);
        ASSERT_EQ(geometry->vertexCount(), 18);
        const auto* v = geometry->vertexDataAsColoredPoint2D();
        EXPECT_FLOAT_EQ(v[7].y, height);
        EXPECT_FLOAT_EQ(v[6].y, height * 0.78);
    }
}
TEST(UgrCandleCpu, VolumeBarsRetainGeometryAndAllocateNothingAfterWarmup) {
    VolumeCpuScene scene(1000, 1, 50);
    auto* geometry = scene.geometry();
    auto* storage = geometry->vertexData();
    // Warm the item dirty path.
    scene.volume.setVolumeBandPercent(23); scene.update();
    gAllocations = 0; gCountAllocations = true;
    for (int i = 0; i < 100; ++i) {
        scene.update();
        scene.volume.setVolumeBandPercent(i % 2 ? 22 : 23); scene.update();
    }
    gCountAllocations = false;
    EXPECT_EQ(gAllocations, 0u);
    EXPECT_EQ(geometry->vertexData(), storage);
    std::printf("volume steady-state allocations: %zu over 100 unchanged and dirty frames\n", gAllocations);
}
TEST(UgrCandleCpu, VolumeBarsClearOnInvalidSelectionAndIgnoreNonpositiveVolume) {
    VolumeCpuScene scene(1000, 1, 50);
    scene.buffer.resetSeriesForSelection("BTC-USD", 1000);
    scene.buffer.applyHistory("BTC-USD", 1000, {{1000, 2000, 99, 103, 98, 102, 0},
        {2000, 3000, 102, 103, 98, 99, -4}, {3000, 4000, 99, 103, 98, 102, 1}});
    scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 6);
    EXPECT_FLOAT_EQ(scene.geometry()->vertexDataAsColoredPoint2D()[0].y, 156);
    scene.volume.setSymbol("ETH-USD"); scene.update();
    EXPECT_EQ(scene.geometry()->vertexCount(), 0);
    scene.volume.setSymbol("BTC-USD"); scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 6);
    scene.volume.setMappingProvider(nullptr); scene.update();
    EXPECT_EQ(scene.geometry()->vertexCount(), 0);
}

TEST(UgrCandleCpu, VolumeBarsKeepMovingC1EdgesContinuousAndUseTheNewVisibleMaximum) {
    VolumeCpuScene scene(1000, 2, 31);
    auto& f = scene.provider.frame;
    f.raster.free = true;
    f.raster.leftF += 0.25;
    f.raster.colPxF += 0.3;
    f.mapping = chart_raster::toMapping(f.raster);
    scene.update();
    auto* v = scene.geometry()->vertexDataAsColoredPoint2D();
    for (int i = 0; i < 3; ++i) {
        const auto x = candle_pixels::body(f.mapping.timeToScreenX((i + 1) * 1000),
            f.mapping.timeToScreenX((i + 2) * 1000), 0, 0, 2, false).x;
        EXPECT_FLOAT_EQ(v[i * 6].x, x.lo); EXPECT_FLOAT_EQ(v[i * 6 + 2].x, x.hi);
    }
    // The previous largest candle is now outside the visible window.
    f.viewportTimeStart = 3000; f.viewportTimeEnd = 4000;
    f.raster = chart_raster::computeRaster({3000, 4000, 95, 105, {}, 1000, 1, 46.5, 200, 2}, {});
    f.mapping = chart_raster::toMapping(f.raster);
    scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 6);
    v = scene.geometry()->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(v[0].y, 156); EXPECT_FLOAT_EQ(v[1].y, 200);
}

TEST(UgrCandleCpu, VolumeBarsPaintOnlyTheGuiCaptureThenRefreshLiveReplacement) {
    VolumeCpuScene scene(1000, 1, 40);
    scene.volume.setVolumeBandPercent(25);
    scene.volume.updatePolish();
    // A change between the two phases cannot mutate the already captured bars.
    scene.buffer.applyUpdate("BTC-USD", 1000, {1000, 2000, 102, 103, 98, 99, 8}, 1, false);
    const int reads = scene.provider.reads;
    scene.paint();
    EXPECT_EQ(scene.provider.reads, reads) << "render sync followed the GUI provider";
    ASSERT_EQ(scene.geometry()->vertexCount(), 18);
    auto* v = scene.geometry()->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(v[0].y, 175);
    EXPECT_FLOAT_EQ(v[6].y, 150);
    EXPECT_GT(v[0].g, v[0].r);
    scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 18);
    v = scene.geometry()->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(v[0].y, 150);
    EXPECT_FLOAT_EQ(v[6].y, 175);
    EXPECT_LT(v[0].g, v[0].r);
}

TEST(UgrCandleCpu, VolumeBarsCoalescePendingReplacementsAndReuseBothSnapshots) {
    VolumeCpuScene scene(1000, 1, 40);
    const auto& state = *scene.provider.paneRenderSource()->volume;
    const auto revision = state.revision();
    ASSERT_EQ(state.current().bars.size(), 3u);
    const auto* first = state.current().bars.data();
    const QString symbol = QStringLiteral("BTC-USD");
    const auto replace = [&](int seq, double volume) {
        scene.buffer.applyUpdate(symbol, 1000, {1000, 2000, 99, 103, 98, 102, volume}, seq, false);
        scene.volume.updatePolish();
    };
    replace(1, 8); replace(2, 16);
    EXPECT_EQ(state.current().bars.data(), first);
    EXPECT_DOUBLE_EQ(state.current().maximum, 4);
    EXPECT_EQ(state.revision(), revision);
    scene.paint();
    EXPECT_DOUBLE_EQ(state.current().maximum, 16);
    EXPECT_EQ(state.revision(), revision + 1);
    scene.volume.setVolumeOpacity(.7); scene.update();
    EXPECT_EQ(state.revision(), revision + 1);
    gAllocations = 0; gCountAllocations = true;
    for (int i = 3; i <= 103; ++i) { replace(i, i); scene.paint(); }
    gCountAllocations = false;
    EXPECT_EQ(gAllocations, 0u);
    EXPECT_EQ(state.current().bars.data(), first);
    EXPECT_DOUBLE_EQ(state.current().maximum, 103);
}

TEST(UgrCandleCpu, VolumeBarsRejectMismatchedOrInvalidPublishedFramesAndRebuildRoots) {
    VolumeCpuScene scene(1000, 1, 40);
    auto& f = scene.provider.frame;
    const auto valid = f;
    for (const auto change : {0, 1, 2, 3, 4, 5, 6, 7}) {
        SCOPED_TRACE(change);
        scene.volume.updatePolish();
        if (change == 0) f.activeTimeframeMs = 2000;
        if (change == 1) f.viewportValid = false;
        if (change == 2) f.viewportTimeEnd = f.viewportTimeStart;
        if (change == 3) f.mapping.valid = false;
        if (change == 4) {
            f.raster = chart_raster::shiftedRaster(f.raster, -40, 0);
            f.mapping = chart_raster::toMapping(f.raster);
        }
        if (change == 5) f.raster.valid = false;
        if (change == 6) f.raster.tfMs = 2000;
        if (change == 7) f.surfaceDpr = 0;
        scene.paint();
        EXPECT_EQ(scene.geometry()->vertexCount(), 0);
        f = valid;
        scene.update();
        ASSERT_EQ(scene.geometry()->vertexCount(), 18);
    }
    scene.root.reset();
    scene.paint();
    EXPECT_EQ(scene.geometry()->vertexCount(), 18);
    auto pane = paneFrame(f, {0, 0, 120, 64});
    EXPECT_TRUE(pane.context.viewport.valid);
    EXPECT_EQ(pane.context.viewport.timeStart, f.viewportTimeStart);
    EXPECT_EQ(pane.context.viewport.timeEnd, f.viewportTimeEnd);
    f.viewportValid = false;
    EXPECT_FALSE(paneFrame(f, {0, 0, 120, 64}).context.viewport.valid);
}

TEST(UgrCandleCpu, VolumeBarsDistinguishTheSelectedSeriesFromTheDrawnCadence) {
    // The Metal timeframe-switch scene keeps one-minute candles selected on a
    // fifteen-minute chart. Only a fresh capture for that camera may draw them.
    VolumeCpuScene scene(minute, 1, 40);
    constexpr qint64 begin = 15 * minute;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (qint64 t = begin; t < begin + 5 * minute; t += minute)
        bars.push_back({t, t + minute, 99, 103, 98, 102, 1});
    scene.buffer.applyHistory("BTC-USD", minute, bars);
    auto& f = scene.provider.frame;
    const auto camera = [&](qint64 tf) {
        f.activeTimeframeMs = tf;
        f.viewportTimeStart = begin; f.viewportTimeEnd = begin + 15 * minute;
        f.raster = chart_raster::computeRaster({begin, begin + 15 * minute, 95, 105, {}, double(tf), 1, 120, 200, 1}, {});
        f.mapping = chart_raster::toMapping(f.raster);
    };
    const auto edgeVertices = [&] {
        auto* edges = static_cast<QSGGeometryNode*>(scene.barNode()->firstChild());
        return edges ? edges->geometry()->vertexCount() : 0;
    };
    camera(minute); scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 30);
    EXPECT_GT(edgeVertices(), 0);
    camera(15 * minute); scene.paint();
    EXPECT_EQ(scene.geometry()->vertexCount(), 0);
    scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 30);
    EXPECT_EQ(edgeVertices(), 0) << "stacked one-minute edges would black out the fifteen-minute column";
    const auto body = bodyForFrame(f, begin + minute, 99, 102);
    const auto* v = scene.geometry()->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(v[6].x, body.x.lo);
    EXPECT_FLOAT_EQ(v[8].x, body.x.hi);
    ASSERT_TRUE(scene.volume.setProperty("volumeConnected", true));
    scene.update();
    EXPECT_EQ(scene.geometry()->vertexCount(), 30);
    EXPECT_EQ(edgeVertices(), 0) << "the same rule applies with joined bars";
    scene.buffer.applyHistory("BTC-USD", 15 * minute, {{begin, begin + 15 * minute, 99, 103, 98, 102, 1}});
    scene.volume.setTimeframeMs(15 * minute); scene.paint();
    EXPECT_EQ(scene.geometry()->vertexCount(), 0);
    scene.update();
    EXPECT_EQ(scene.geometry()->vertexCount(), 6);
    EXPECT_GT(edgeVertices(), 0) << "restore the edge on the matching series";
}

TEST(UgrCandleCpu, VolumeBarsRetainThePublishedHorizontalMappingOnTheSameRoot) {
    VolumeCpuScene scene(1000, 1, 40);
    auto& f = scene.provider.frame;
    for (const auto dpr : {1., 2.}) {
        f.surfaceDpr = dpr;
        f.raster = chart_raster::computeRaster({1000, 4000, 95, 105, {}, 1000, 1, 120, 200, dpr}, {});
        f.mapping = chart_raster::toMapping(f.raster);
        for (double left : {0., 5.}) {
            f.mapping.drawRect.setLeft(left);
            scene.update();
            ASSERT_EQ(scene.geometry()->vertexCount(), 18);
            const auto* v = scene.geometry()->vertexDataAsColoredPoint2D();
            const auto body = bodyForFrame(f, 1000, 99, 102);
            EXPECT_FLOAT_EQ(v[0].x, body.x.lo);
            EXPECT_FLOAT_EQ(v[2].x, body.x.hi);
        }
    }
}

TEST(UgrCandleCpu, VolumeBarsSelectPartialBucketsAndLiveChangesInTheDrawnWindow) {
    VolumeCpuScene scene(1000, 1, 40);
    auto& f = scene.provider.frame;
    // The committed view is still [1000,4000). The drag draws [5250,8250).
    f.raster = chart_raster::shiftedRaster(f.raster, -170, 0);
    f.mapping = chart_raster::toMapping(f.raster);
    ASSERT_DOUBLE_EQ(f.mapping.viewStartMs, 5250);
    scene.buffer.applyHistory("BTC-USD", 1000, {{5000, 6000, 99, 103, 98, 102, 2},
        {7000, 8000, 99, 103, 98, 102, 4}, {8000, 9000, 99, 103, 98, 102, 1},
        {9000, 10000, 99, 103, 98, 102, 10000}});
    scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 18); // no carry for the covered gap
    auto* v = scene.geometry()->vertexDataAsColoredPoint2D();
    EXPECT_LT(v[0].x, 0);
    EXPECT_FLOAT_EQ(v[0].y, 178);
    scene.buffer.applyUpdate("BTC-USD", 1000, {5000, 6000, 99, 103, 98, 102, 8}, 1, false);
    scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 18);
    v = scene.geometry()->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(v[0].y, 156);
    EXPECT_FLOAT_EQ(v[6].y, 178);
}

TEST(UgrCandleCpu, VolumeBarsFilterExplicitEquityEndsEvenWhenDraggedBeforeTheStoredView) {
    VolumeCpuScene scene(1000, 1, 40);
    scene.volume.setSymbol("EQ:AAPL");
    auto& f = scene.provider.frame;
    f.viewportTimeStart = 12000; f.viewportTimeEnd = 15000;
    scene.buffer.replaceObserved("EQ:AAPL", 1000, {
        {100, 800, 99, 103, 98, 102, 20000}, {900, 1500, 99, 103, 98, 102, 1},
        {2100, 2800, 102, 103, 98, 99, 4}, {3100, 3500, 99, 103, 98, 102, 0},
        {4000, 4900, 99, 103, 98, 102, 10000}});
    scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 12);
    const auto* v = scene.geometry()->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(v[0].y, 189);
    EXPECT_FLOAT_EQ(v[6].y, 156);
    scene.buffer.replaceObserved("EQ:AAPL", 1000, {});
    scene.update();
    EXPECT_EQ(scene.geometry()->vertexCount(), 0);
}

TEST(UgrCandleCpu, VolumeBarsDropTheVisibleMaximumEvictedByAnOffscreenAppend) {
    VolumeCpuScene scene(1000, 1, 40);
    // A complete three-slot ring, with its oldest bar still on screen.
    scene.buffer.replaceObserved("BTC-USD", 1000, {{1000, 2000, 99, 103, 98, 102, 8},
        {2000, 3000, 99, 103, 98, 102, 4}, {3000, 4000, 99, 103, 98, 102, 1}});
    scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 18);
    scene.buffer.applyUpdate("BTC-USD", 1000, {5000, 6000, 99, 103, 98, 102, 100}, 1, false);
    scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 12);
    EXPECT_FLOAT_EQ(scene.geometry()->vertexDataAsColoredPoint2D()[0].y, 156);
}

TEST(UgrCandleCpu, VolumeBarsWithdrawOnBufferDeathAndIgnoreRetiredProviders) {
    VolumeCpuScene scene(1000, 1, 40);
    auto buffer = std::make_unique<CandleSeriesBuffer>();
    buffer->applyHistory("BTC-USD", 1000, {{1000, 2000, 99, 103, 98, 102, 2}});
    scene.volume.setCandleBuffer(buffer.get()); scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 6);
    buffer.reset(); scene.update();
    EXPECT_EQ(scene.geometry()->vertexCount(), 0);
    scene.volume.setCandleBuffer(&scene.buffer);
    auto replacement = std::make_unique<VolumeFrameProvider>();
    replacement->frame = scene.provider.frame;
    replacement->frame.raster = chart_raster::shiftedRaster(replacement->frame.raster, -80, 0);
    replacement->frame.mapping = chart_raster::toMapping(replacement->frame.raster);
    replacement->publish();
    scene.volume.setMappingProvider(replacement.get()); scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 12);
    scene.volume.setMappingProvider(&scene.provider);
    replacement.reset(); scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 18);
    auto active = std::make_unique<VolumeFrameProvider>();
    active->frame = scene.provider.frame;
    active->publish();
    scene.volume.setMappingProvider(active.get()); scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 18);
    active.reset(); scene.update();
    EXPECT_EQ(scene.volume.mappingProvider(), nullptr);
    EXPECT_EQ(scene.geometry()->vertexCount(), 0);
}

TEST(UgrCandleCpu, VolumeBarsSurviveHiddenUpdatesAndLateRootDestructionAcrossWindows) {
    VolumeCpuScene scene(1000, 1, 40);
    scene.volume.setVisible(false); scene.update();
    EXPECT_EQ(scene.geometry()->vertexCount(), 0);
    scene.buffer.applyUpdate("BTC-USD", 1000, {1000, 2000, 99, 103, 98, 102, 8}, 1, false);
    scene.volume.setVisible(true); scene.update();
    ASSERT_EQ(scene.geometry()->vertexCount(), 18);
    EXPECT_FLOAT_EQ(scene.geometry()->vertexDataAsColoredPoint2D()[0].y, 156);
    auto oldRoot = std::move(scene.root);
    QQuickWindow other;
    scene.volume.setParentItem(other.contentItem());
    scene.update(); other.afterSynchronizing();
    ASSERT_EQ(scene.geometry()->vertexCount(), 18);
    oldRoot.reset();
    scene.buffer.applyUpdate("BTC-USD", 1000, {1000, 2000, 99, 103, 98, 102, 1}, 2, false);
    scene.update(); other.afterSynchronizing();
    ASSERT_EQ(scene.geometry()->vertexCount(), 18);
    EXPECT_FLOAT_EQ(scene.geometry()->vertexDataAsColoredPoint2D()[0].y, 189);
    scene.volume.setParentItem(nullptr); scene.update();
    other.afterSynchronizing();
    EXPECT_EQ(scene.geometry()->vertexCount(), 0);
}

TEST(UgrCandleCpu, VolumePaneUsesItsOwnRevisionStyleAndSurfaceWhilePriceOverlayIsHidden) {
    VolumeCpuScene scene(1000, 1, 40);
    VolumePaneGeometry pane;
    pane.attach(scene.volume);
    pane.submit();
    scene.update();
    auto* geometry = pane.geometry();
    ASSERT_EQ(geometry->vertexCount(), 18);
    const auto* v = geometry->vertexDataAsColoredPoint2D();
    // One top row belongs to the separator. Heights remain proportional on the same baseline.
    EXPECT_FLOAT_EQ(v[0].y, 32.5);
    EXPECT_FLOAT_EQ(v[6].y, 1);
    EXPECT_FLOAT_EQ(v[13].y, 64);
    const auto& source = *scene.provider.paneRenderSource();
    const auto revision = source.volume->revision(), cvd = source.cvd->revision();
    const auto first = pane.draws();
    scene.provider.frame.surfaceBounds.setHeight(100);
    scene.provider.frame.mapping.drawRect.setHeight(100);
    scene.volume.setVolumeBandPercent(30); // price overlay only
    scene.update();
    EXPECT_EQ(pane.draws(), first);
    scene.volume.setUpColor(QColor("#E06030"));
    scene.volume.setVolumeOpacity(0.45);
    scene.volume.setBodyFraction(.5);
    scene.volume.setMaxBodyPx(12);
    scene.update();
    EXPECT_EQ(pane.draws(), first + 1);
    EXPECT_EQ(source.volume->revision(), revision);
    EXPECT_EQ(v[0].a, 115);
    EXPECT_EQ(v[0].r, 224 * 115 / 255);
    EXPECT_EQ(v[2].x - v[0].x, 12);
    EXPECT_EQ(v[0].y, 32.5);
    pane.setHeight(112);
    pane.submit();
    scene.window.afterSynchronizing();
    EXPECT_EQ(pane.draws(), first + 2);
    EXPECT_EQ(v[0].y, 56.5);
    EXPECT_EQ(v[1].y, 112);
    scene.buffer.applyUpdate("BTC-USD", 1000, {1000, 2000, 99, 103, 98, 102, 8}, 1, false);
    scene.update();
    EXPECT_EQ(pane.draws(), first + 3);
    EXPECT_EQ(source.volume->revision(), revision + 1);
    EXPECT_EQ(source.cvd->revision(), cvd);
    EXPECT_EQ(v[0].y, 1);
    EXPECT_EQ(v[6].y, 56.5);
    EXPECT_EQ(geometry->vertexDataAsColoredPoint2D(), v);
    scene.provider.frame.viewportValid = false;
    scene.paint();
    EXPECT_EQ(geometry->vertexCount(), 0);
    scene.provider.frame.viewportValid = true;
    scene.paint();
    ASSERT_EQ(geometry->vertexCount(), 18);
    const auto reads = scene.provider.reads;
    gAllocations = 0; gCountAllocations = true;
    for (int i = 0; i < 100; ++i) scene.window.afterSynchronizing();
    gCountAllocations = false;
    EXPECT_EQ(gAllocations, 0u);
    EXPECT_EQ(scene.provider.reads, reads);
    EXPECT_EQ(pane.draws(), first + 5);
}

TEST(UgrCandleCpu, VolumeGutterScalesFromZeroClipsPeaksAndRestoresRelativeToFreshData) {
    using Store = heatmap::HeatmapSettingsStore;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QSettings ini(dir.filePath("axes.ini"), QSettings::IniFormat);
    Store store(ini);
    heatmap::HeatmapSettingsModel model(store, "main", {});
    const Store::ScaleKey key{"main", "BTC-USD", 1000, Store::PaneAxis::Volume};
    VolumeCpuScene scene(1000, 1, 40);
    VolumePaneGeometry pane;
    pane.attach(scene.volume);
    pane.setSymbol(key.symbol);
    pane.setTimeframeMs(key.intervalMs);
    pane.setSettingsModel(&model);
    pane.setWidth(scene.volume.width() + 68);
    pane.setGutterWidth(68);
    pane.submit();
    scene.update();
    const auto& map = pane.valueAxis().drawn();
    ASSERT_TRUE(map.valid());
    EXPECT_EQ(map.range.min, 0);
    EXPECT_EQ(map.range.max, 4);
    auto* geometry = pane.geometry();
    ASSERT_EQ(geometry->vertexCount(), 18);
    const auto* vertices = geometry->vertexDataAsColoredPoint2D();
    const auto draws = pane.draws();
    pane.beginValueScale(30);
    pane.scaleValueTo(26);
    pane.scaleValueTo(26 + 100 * std::log(.5));
    scene.window.afterSynchronizing();
    EXPECT_EQ(pane.draws(), draws + 1);
    EXPECT_FALSE(pane.valueAutomatic());
    EXPECT_EQ(map.range.min, 0);
    EXPECT_NEAR(map.range.max, 2, 1e-9);
    EXPECT_FLOAT_EQ(vertices[0].y, 1);
    EXPECT_FLOAT_EQ(vertices[6].y, 1);
    EXPECT_FLOAT_EQ(vertices[12].y, 32.5);
    EXPECT_FLOAT_EQ(vertices[13].y, 64);
    EXPECT_FALSE(store.loadPaneScale(key).valid());
    pane.endValueScale();
    EXPECT_NEAR(store.loadPaneScale(key).max, .5, 1e-9);
    scene.buffer.applyUpdate("BTC-USD", 1000, {1000, 2000, 99, 103, 98, 102, 20}, 1, false);
    scene.update();
    EXPECT_NEAR(map.range.max, 2, 1e-9);
    pane.setTimeframeMs(60000);
    EXPECT_TRUE(pane.valueAutomatic());
    pane.setTimeframeMs(1000);
    scene.window.afterSynchronizing();
    EXPECT_NEAR(map.range.max, 10, 1e-9);
    pane.stepValueScale(false);
    scene.window.afterSynchronizing();
    EXPECT_NEAR(map.range.max, 12.5, 1e-9);
    EXPECT_NEAR(store.loadPaneScale(key).max, .625, 1e-9);
    pane.resetValueScale();
    scene.window.afterSynchronizing();
    EXPECT_TRUE(pane.valueAutomatic());
    EXPECT_FALSE(store.loadPaneScale(key).valid());
    EXPECT_EQ(map.range.max, 20);
    EXPECT_FLOAT_EQ(vertices[0].y, 1);
    EXPECT_FLOAT_EQ(vertices[6].y, 51.4);
    EXPECT_EQ(geometry->vertexDataAsColoredPoint2D(), vertices);
}

TEST(UgrCandleCpu, VolumePaneWithdrawsDeadInputsAndCanRebindBeforeOldRootsDie) {
    VolumeCpuScene scene(1000, 1, 40);
    VolumePaneGeometry pane;
    pane.attach(scene.volume);
    pane.submit();
    scene.update();
    ASSERT_EQ(pane.geometry()->vertexCount(), 18);
    auto buffer = std::make_unique<CandleSeriesBuffer>();
    buffer->applyHistory("BTC-USD", 1000, {{1000, 2000, 99, 103, 98, 102, 2}});
    scene.volume.setCandleBuffer(buffer.get());
    scene.update();
    ASSERT_EQ(pane.geometry()->vertexCount(), 6);
    buffer.reset();
    scene.update();
    EXPECT_EQ(pane.geometry()->vertexCount(), 0);
    auto old = std::move(pane.root);
    auto replacement = std::make_unique<VolumeFrameProvider>();
    replacement->frame = scene.provider.frame;
    replacement->publish();
    scene.volume.setCandleBuffer(&scene.buffer);
    scene.volume.setMappingProvider(replacement.get());
    pane.setMappingProvider(replacement.get());
    pane.submit();
    scene.update();
    ASSERT_EQ(pane.geometry()->vertexCount(), 18);
    old.reset();
    replacement.reset();
    pane.submit();
    scene.update();
    EXPECT_FALSE(pane.mappingProvider());
    EXPECT_FALSE(pane.root);
    pane.setMappingProvider(&scene.provider);
    scene.volume.setMappingProvider(&scene.provider);
    pane.submit();
    scene.update();
    ASSERT_EQ(pane.geometry()->vertexCount(), 18);
}

namespace {
void bindVolumeCameraBars(UnifiedGridRenderer& renderer, CandleSeriesBuffer& buffer,
                          CandlestickOverlayItem& candles, VolumeBarOverlayItem& volume) {
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (qint64 t = epoch; t < epoch + 80 * minute; t += minute)
        bars.push_back({t, t + minute, 100'000, 100'200, 99'950, 100'100, 1});
    buffer.applyHistory("BTC-USD", minute, bars);
    for (CandlestickOverlayItem* item : std::array<CandlestickOverlayItem*, 2>{&candles, &volume}) {
        item->setParentItem(&renderer); item->setSize(renderer.size());
        item->setSymbol("BTC-USD"); item->setTimeframeMs(minute);
        item->setCandleBuffer(&buffer); item->setMappingProvider(&renderer);
    }
}

struct VolumeCameraScene {
    qint64 clock = 1000;
    QQuickRenderControl control;
    QQuickWindow window{&control};
    CandleSeriesBuffer buffer;
    UnifiedGridRenderer renderer{window.contentItem()};
    CandleTickGeometryItem candles;
    VolumeGeometryItem volume;
    VolumePaneGeometry pane;
    std::unique_ptr<QSGNode> candleRoot, volumeRoot;

    explicit VolumeCameraScene(int minutes = 40) {
        renderer.setSize({640, 320});
        renderer.setActiveSymbol("BTC-USD");
        renderer.view()->setTimeframe(minute);
        renderer.view()->setViewport(epoch + 20 * minute, epoch + (20 + minutes) * minute, 99'900, 100'300);
        renderer.setZoomClockForTest([this] { return clock; });
        bindVolumeCameraBars(renderer, buffer, candles, volume);
    }
    QSGGeometry* submit() {
        control.polishItems(); // Only scheduled GUI work, including the real zoom glide.
        window.beforeSynchronizing();
        volumeRoot.reset(volume.updatePaintNode(volumeRoot.release(), nullptr));
        candleRoot.reset(candles.updatePaintNode(candleRoot.release(), nullptr));
        if (pane.window()) pane.submit();
        renderer.paneRenderSource()->mapping = renderer.currentFrameContext();
        window.afterSynchronizing();
        if (pane.window()) return pane.geometry();
        return static_cast<QSGGeometryNode*>(volumeRoot->lastChild())->geometry();
    }
    void compare() {
        auto* volumes = submit();
        auto* bodies = static_cast<QSGGeometryNode*>(candleRoot->childAtIndex(1))->geometry();
        ASSERT_GT(bodies->vertexCount(), 0);
        ASSERT_EQ(volumes->vertexCount(), bodies->vertexCount());
        for (int i = 0; i < bodies->vertexCount(); ++i)
            EXPECT_FLOAT_EQ(volumes->vertexDataAsColoredPoint2D()[i].x, bodies->vertexDataAsColoredPoint2D()[i].x);
    }
};
} // namespace

TEST(UgrCandleCpu, VolumeBarsFollowTheChartCameraAndCandleBodiesThroughDragAndGlide) {
    VolumeCameraScene scene;
    auto& renderer = scene.renderer;
    scene.compare();
    renderer.view()->beginPanAt(320, 160);
    renderer.view()->updatePanAt(353, 160);
    scene.compare();
    EXPECT_TRUE(renderer.currentFrameContext().viewportDragging);
    renderer.view()->endPanAt();
    renderer.view()->zoomClicks(1, 280, 160, true, false);
    scene.clock += 65;
    scene.compare();
    EXPECT_FALSE(candle_pixels::axisSnap(renderer.currentFrameContext().raster).x);
    renderer.setActiveSymbol("ETH-USD"); // the overlay's binding has not caught up
    EXPECT_EQ(scene.submit()->vertexCount(), 0);
    renderer.setActiveSymbol({});
    EXPECT_EQ(scene.submit()->vertexCount(), 0);
    renderer.setActiveSymbol("BTC-USD");
    scene.compare();
}

TEST(UgrCandleCpu, VolumeBarsRecaptureWhenReturningToFollowBeforeTrades) {
    VolumeCameraScene scene(39); // The stored span does not fit an integer column width.
    scene.compare();
    const auto* view = scene.renderer.getViewState();
    const auto& state = *scene.renderer.paneRenderSource()->volume;
    const auto before = scene.renderer.currentFrameContext();
    const auto version = view->getViewportVersion(), revision = state.revision();
    ASSERT_FALSE(view->isAutoScrollEnabled());
    ASSERT_EQ(view->rasterAnchor().fracX, 0.5);
    scene.renderer.view()->enableAutoScroll(true);
    scene.compare();
    const auto after = scene.renderer.currentFrameContext();
    EXPECT_EQ(view->rasterAnchor().fracX, 1);
    EXPECT_EQ(view->getViewportVersion(), version);
    EXPECT_EQ(after.viewportTimeStart, before.viewportTimeStart);
    EXPECT_EQ(after.viewportTimeEnd, before.viewportTimeEnd);
    EXPECT_NE(after.mapping.viewStartMs, before.mapping.viewStartMs);
    if (after.surfaceDpr == 1) EXPECT_DOUBLE_EQ(after.mapping.viewStartMs, before.mapping.viewStartMs - minute / 2);
    EXPECT_DOUBLE_EQ(state.current().window.start, after.mapping.viewStartMs);
    EXPECT_EQ(state.revision(), revision + 1);
    scene.compare();
    EXPECT_EQ(state.revision(), revision + 1);
}

TEST(UgrCandleCpu, VolumePaneTracksQuietFollowPanGlideAndSymbolRecoveryWithTheCandleBodies) {
    VolumeCameraScene scene(39);
    scene.pane.attach(scene.volume);
    scene.compare();
    auto& renderer = scene.renderer;
    const auto before = renderer.currentFrameContext();
    const auto draws = scene.pane.draws();
    renderer.view()->enableAutoScroll(true);
    scene.compare();
    const auto after = renderer.currentFrameContext();
    EXPECT_EQ(before.viewportTimeStart, after.viewportTimeStart);
    EXPECT_EQ(before.viewportTimeEnd, after.viewportTimeEnd);
    EXPECT_NE(before.mapping.viewStartMs, after.mapping.viewStartMs);
    EXPECT_EQ(scene.pane.draws(), draws + 1);
    scene.compare();
    EXPECT_EQ(scene.pane.draws(), draws + 1);
    renderer.view()->beginPanAt(320, 160);
    renderer.view()->updatePanAt(353, 160);
    scene.compare();
    renderer.view()->endPanAt();
    renderer.view()->zoomClicks(1, 280, 160, true, false);
    scene.clock += 65;
    scene.compare();
    renderer.setActiveSymbol("ETH-USD");
    EXPECT_EQ(scene.submit()->vertexCount(), 0);
    renderer.setActiveSymbol("BTC-USD");
    scene.compare();
}

TEST_F(UgrGpu, VolumeBarsAndCandlesReturnToFollowOnTheSameFrameBeforeTrades) {
    ugr->setHeatmapService(nullptr); // No live anchor from the fixture's recording.
    ugr->view()->setViewport(epoch + 20 * minute, epoch + 59 * minute, 99'900, 100'300);
    CandleSeriesBuffer buffer;
    CandlestickOverlayItem candles;
    VolumeBarOverlayItem volume;
    bindVolumeCameraBars(*ugr, buffer, candles, volume);
    // Offscreen sync omits the window loop's afterSynchronizing signal.
    auto* window = scene->window();
    QObject::connect(window, &QQuickWindow::beforeRendering, &volume,
                     [window] { window->afterSynchronizing(); }, Qt::DirectConnection);
    auto submit = [&](const char* stage, int vertices, float firstX) {
        SCOPED_TRACE(stage);
        ASSERT_TRUE(scene->renderFrameOnly(&error)) << error.toStdString();
        ASSERT_TRUE(paintRoot(&candles) && paintRoot(&volume));
        auto* bodies = static_cast<QSGGeometryNode*>(paintRoot(&candles)->childAtIndex(1))->geometry();
        auto* bars = static_cast<QSGGeometryNode*>(paintRoot(&volume)->lastChild())->geometry();
        ASSERT_GT(bodies->vertexCount(), 0);
        ASSERT_GT(bars->vertexCount(), 0);
        EXPECT_EQ(bodies->vertexCount(), vertices);
        EXPECT_EQ(bars->vertexCount(), vertices);
        const auto* body = bodies->vertexDataAsColoredPoint2D();
        const auto* bar = bars->vertexDataAsColoredPoint2D();
        EXPECT_FLOAT_EQ(body[0].x, firstX);
        EXPECT_FLOAT_EQ(bar[0].x, firstX);
        ASSERT_EQ(bodies->vertexCount(), bars->vertexCount());
        for (int i = 0; i < bodies->vertexCount(); ++i) EXPECT_FLOAT_EQ(body[i].x, bar[i].x) << i;
    };
    submit("initial", 246, -7);
    QCoreApplication::sendPostedEvents(ugr, QEvent::MetaCall);
    submit("settled", 246, -7);
    ASSERT_EQ(layer().liveAnchorMs(), 0);
    const auto version = ugr->getViewState()->getViewportVersion();
    ugr->view()->enableAutoScroll(true);
    submit("follow", 240, 1);
    submit("quiet", 240, 1);
    EXPECT_EQ(ugr->getViewState()->getViewportVersion(), version);
}

TEST(VolumePaneGpu, FirstSubmittedFrameUsesJustOneSurfaceAndClipsTheLastPartialBar) {
    if (const auto why = lab::gpuUnavailableReason(); !why.isEmpty())
        GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
    lab::OffscreenQuick scene;
    QString error;
    ASSERT_TRUE(scene.create({768, 480}, &error)) << error.toStdString();
    auto* window = scene.window();
    // QQuickRenderControl omits the window loop's afterSynchronizing signal.
    QObject::connect(window, &QQuickWindow::beforeRendering, window,
                     [window] { window->afterSynchronizing(); }, Qt::DirectConnection);
    CandleSeriesBuffer buffer;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    const auto peak = epoch + 35 * minute;
    for (qint64 t = epoch; t < epoch + 80 * minute; t += minute) {
        const double volume = t == epoch ? 10000 : t == peak ? 4 : 2;
        bars.push_back({t, t + minute, 100'000, 100'200, 99'950, t == peak ? 99'980. : 100'100., volume});
    }
    buffer.applyHistory("BTC-USD", minute, bars);
    const QVariantMap source{{"candleBuffer", QVariant::fromValue<QObject*>(&buffer)}};
    QQmlEngine engine;
    engine.addImportPath("qrc:/qt/qml");
    engine.rootContext()->setContextProperty("uiTheme", nullptr);
    engine.rootContext()->setContextProperty("dataSource", source);
    QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    std::unique_ptr<QObject> owner(component.create());
    auto* root = qobject_cast<QQuickItem*>(owner.get());
    ASSERT_TRUE(root) << component.errorString().toStdString();
    root->setSize({768, 480});
    root->setParentItem(window->contentItem());
    ASSERT_TRUE(root->setProperty("candlesEnabled", false));
    auto* chart = root->findChild<UnifiedGridRenderer*>();
    ASSERT_TRUE(chart);
    chart->setActiveSymbol("BTC-USD");
    chart->view()->setTimeframe(minute);
    // Put the last body across the gutter, with the large earlier bar offscreen.
    const auto end = epoch + 59 * minute + minute / 2;
    chart->view()->setViewport(end - qRound64(chart->width() * minute / 20.), end, 99'900, 100'300);
    chart->getViewState()->setRasterAnchor(1, .5); // Keep that half-bar pinned as labels settle.
    chart->layers()->setHeatmapEnabled(false);
    chart->layers()->setCvdStripPx(96);
    chart->layers()->setFlowFooter(true);
    heatmap::HeatmapChartSettings look;
    look.volumeUpColor = "#ed18ca";
    look.volumeDownColor = "#18e2bd";
    look.volumeOpacity = 1;
    look.volumeBandPercent = 20;
    const auto ink = [&](QRgb pixel) { return pixel == qRgb(237, 24, 202) || pixel == qRgb(24, 226, 189); };
    const auto submit = [&](double dpr) {
        chart->candles()->setCandleAppearance(look);
        const auto image = scene.renderFrame(&error).convertToFormat(QImage::Format_RGB32);
        ASSERT_FALSE(image.isNull()) << error.toStdString();
        const bool separate = look.volumePlacement == "pane";
        auto* pane = root->findChild<QQuickItem*>("volumePane");
        auto* surface = separate ? pane : chart;
        ASSERT_TRUE(surface);
        const auto rect = surface->mapRectToScene(surface->boundingRect());
        const int bottom = qRound(rect.bottom() * dpr);
        const double band = separate ? rect.height() - 1 : rect.height() * .2;
        const int height = qRound(band * dpr);
        const int right = qRound(chart->mapRectToScene(chart->boundingRect()).right() * dpr);
        int pixels = 0;
        for (int y = 0; y < image.height(); ++y) {
            const auto* row = reinterpret_cast<const QRgb*>(image.constScanLine(y));
            for (int x = 0; x < image.width(); ++x) {
                if (!ink(row[x])) continue;
                ++pixels;
                ASSERT_TRUE(look.showVolumeBars && y >= bottom - height && y < bottom && x < right)
                    << "stray Volume pixel at " << x << ", " << y;
            }
        }
        if (!look.showVolumeBars) { EXPECT_EQ(pixels, 0); return; }
        ASSERT_GT(pixels, 0);
        const auto& frame = chart->paneRenderSource()->mapping;
        const auto& data = chart->paneRenderSource()->volume->current();
        ASSERT_EQ(data.maximum, 4);
        ASSERT_FALSE(data.bars.empty());
        for (auto t : {peak, peak + minute}) {
            const int x = int(frame.mapping.timeToScreenX(t + minute / 2) * dpr);
            ASSERT_GE(x, 0);
            ASSERT_LT(x, right);
            const int top = bottom - qRound(band * dpr * (t == peak ? 1. : .5));
            const auto fill = t == peak ? qRgb(24, 226, 189) : qRgb(237, 24, 202);
            // Black at 86% over each opaque fill. The one-pixel rim belongs
            // to the actual bar, including on the first placement change.
            const auto rim = t == peak ? qRgb(3, 32, 27) : qRgb(33, 3, 29);
            EXPECT_EQ(image.pixel(x, top), rim);
            EXPECT_EQ(image.pixel(x, top + 1), fill);
            EXPECT_FALSE(ink(image.pixel(x, top - 1)));
            EXPECT_NE(image.pixel(x, top - 1), rim);
            EXPECT_EQ(image.pixel(x, bottom - 2), fill);
            EXPECT_EQ(image.pixel(x, bottom - 1), rim);
        }
        const int join = qRound(frame.mapping.timeToScreenX(peak + minute) * dpr);
        ASSERT_GT(join, 1);
        ASSERT_LT(join, right);
        EXPECT_EQ(image.pixel(join - 2, bottom - 3), qRgb(24, 226, 189));
        EXPECT_EQ(image.pixel(join - 1, bottom - 3), qRgb(3, 32, 27));
        EXPECT_EQ(image.pixel(join, bottom - 3), qRgb(237, 24, 202))
            << "exactly one dark pixel, with a fill on either side of the boundary";
        if (separate) {
            // Both sides of the peak are one uninterrupted dark column inside it, from its top to the baseline.
            const auto peakFill = qRgb(24, 226, 189), peakRim = qRgb(3, 32, 27), sideFill = qRgb(237, 24, 202);
            const int rise = qRound(frame.mapping.timeToScreenX(peak) * dpr);
            ASSERT_GT(rise, 1);
            const int step = bottom - qRound(band * dpr * .5);
            for (int y = bottom - height; y < bottom; ++y) {
                SCOPED_TRACE(y);
                ASSERT_EQ(image.pixel(rise, y), peakRim);
                ASSERT_EQ(image.pixel(join - 1, y), peakRim);
                if (y > bottom - height && y < bottom - 1) {
                    ASSERT_EQ(image.pixel(rise + 1, y), peakFill);
                    ASSERT_EQ(image.pixel(join - 2, y), peakFill);
                }
                if (y > step + 1 && y < bottom - 1) {
                    ASSERT_EQ(image.pixel(rise - 1, y), sideFill);
                    ASSERT_EQ(image.pixel(join, y), sideFill);
                } else if (y < step - 1) {
                    ASSERT_FALSE(ink(image.pixel(rise - 1, y)));
                    ASSERT_NE(image.pixel(rise - 1, y), qRgb(33, 3, 29));
                }
            }
            EXPECT_EQ(rect.width() - surface->property("gutterWidth").toDouble(), chart->width());
            EXPECT_EQ(rect.height(), look.volumePanePx);
            EXPECT_EQ(rect.top(), chart->height() + (chart->layers()->footerCells() ? 74 : 57));
            const int start = qRound((rect.top() - 1) * dpr);
            for (int y = start; y < start + int(2 * dpr); ++y)
                for (int x = 0; x < image.width(); ++x)
                    ASSERT_EQ(image.pixel(x, y), qRgb(100, 113, 128)) << x << ", " << y;
            const auto x = candle_pixels::body(frame.mapping.timeToScreenX(end - minute / 2),
                frame.mapping.timeToScreenX(end + minute / 2), 0, 0, dpr, candle_pixels::axisSnap(frame.raster).x).x;
            EXPECT_LT(x.lo * dpr, right);
            EXPECT_GT(x.hi * dpr, right);
            EXPECT_EQ(image.pixel(right - 1, bottom - 1), qRgb(33, 3, 29));
            EXPECT_EQ(image.pixel(right - 1, bottom - 2), qRgb(237, 24, 202))
                << "partial bar ends at the gutter without a false vertical edge";
        }
    };
    ASSERT_EQ(chart->layers()->footerMode(), "exact");
    for (const auto* mode : {"exact", "adaptive"}) for (double dpr : {1., 2.}) {
        SCOPED_TRACE(mode);
        SCOPED_TRACE(dpr);
        chart->layers()->setFooterMode(mode);
        ASSERT_TRUE(scene.setDevicePixelRatio(dpr, &error));
        window->screenChanged(window->screen());
        look.volumePlacement = "overlay";
        ASSERT_NO_FATAL_FAILURE(submit(dpr));
        look.volumePlacement = "pane";
        look.volumePanePx = 64;
        ASSERT_NO_FATAL_FAILURE(submit(dpr));
        look.volumePanePx = 112;
        ASSERT_NO_FATAL_FAILURE(submit(dpr));
        look.showVolumeBars = false;
        ASSERT_NO_FATAL_FAILURE(submit(dpr));
        look.showVolumeBars = true;
        ASSERT_NO_FATAL_FAILURE(submit(dpr));
        look.volumePlacement = "overlay";
        ASSERT_NO_FATAL_FAILURE(submit(dpr));
    }
}

TEST(UgrCandleCpu, VolumeBarsRecaptureWhenTimeFitOnlyMovesTheAnchor) {
    VolumeCameraScene scene;
    auto& renderer = scene.renderer;
    renderer.setActiveSymbol("EQ:AAPL");
    scene.volume.setSymbol("EQ:AAPL");
    scene.candles.setSymbol("EQ:AAPL");
    renderer.setCandleBuffer(&scene.buffer);
    scene.buffer.replaceObserved("EQ:AAPL", minute, {
        {epoch, epoch + minute, 100'000, 100'200, 99'950, 100'100, 1},
        {epoch + 79 * minute, epoch + 80 * minute, 100'000, 100'200, 99'950, 100'100, 2}});
    const auto fit = renderer.view()->controller().priceFitter().gpuFitTimeWindow();
    ASSERT_TRUE(fit);
    renderer.view()->setViewport(fit->first, fit->second, 99'900, 100'300);
    scene.compare();
    const auto* view = renderer.getViewState();
    const auto version = view->getViewportVersion();
    const double start = renderer.currentFrameContext().mapping.viewStartMs;
    ASSERT_EQ(view->rasterAnchor().fracX, 0.5);
    ASSERT_TRUE(renderer.view()->fitTimeToData());
    scene.compare();
    EXPECT_EQ(view->getViewportVersion(), version);
    EXPECT_EQ(view->rasterAnchor().fracX, 1);
    EXPECT_NE(renderer.currentFrameContext().mapping.viewStartMs, start);
}

TEST(UgrCandleCpu, VolumeBarsCoalesceAnchorAndViewportUpdatesAndIgnorePriceOnlyChanges) {
    VolumeCameraScene scene(39);
    scene.compare();
    auto* view = scene.renderer.getViewState();
    const auto& state = *scene.renderer.paneRenderSource()->volume;
    const auto revision = state.revision();
    const auto polishes = scene.volume.polishes;
    view->setRasterAnchor(1.5, 0.5);
    scene.compare();
    EXPECT_EQ(scene.volume.polishes, polishes + 1);
    view->setRasterAnchor(2, 0.25); // same clamped horizontal anchor
    scene.compare();
    EXPECT_EQ(scene.volume.polishes, polishes + 1);
    scene.renderer.view()->setViewport(view->getVisibleTimeStart(), view->getVisibleTimeEnd(), 99'800, 100'200);
    scene.compare();
    EXPECT_EQ(state.revision(), revision + 1);
    const int beforeMove = scene.volume.polishes;
    scene.renderer.view()->setViewport(epoch + 21 * minute, epoch + 60 * minute, 99'800, 100'200);
    scene.compare();
    EXPECT_EQ(view->rasterAnchor().fracX, 0.5);
    EXPECT_EQ(scene.volume.polishes, beforeMove + 1);
    EXPECT_EQ(state.revision(), revision + 2);
}

namespace {
constexpr qint64 paneViewLo = epoch + 2 * kHourMs, paneViewHi = paneViewLo + 40 * minute;
void placeVolumeInPane(UnifiedGridRenderer& renderer) {
    heatmap::HeatmapChartSettings look;
    look.volumePlacement = "pane";
    renderer.candles()->setCandleAppearance(look);
}
void loadPaneInputView(QQuickView& view) {
    view.rootContext()->setContextProperty("uiTheme", nullptr);
    view.rootContext()->setContextProperty("dataSource", nullptr);
    view.rootContext()->setContextProperty("chartModeController", nullptr);
    view.engine()->addImportPath("qrc:/qt/qml");
    view.setSource(QUrl::fromLocalFile(testpaths::qsource("libs/gui/qml/DepthChartView.qml")));
    ASSERT_EQ(view.status(), QQuickView::Ready) << view.errors().value(0).toString().toStdString();
    view.resize(1000, 600); view.rootObject()->setSize({1000, 600});
    QCoreApplication::processEvents();
}
void paneMouse(QQuickView& view, QEvent::Type type, QPointF at) {
    const bool release = type == QEvent::MouseButtonRelease;
    QMouseEvent e(type, at, view.mapToGlobal(at), type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                  release ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
    static ulong timestamp = 1000;
    e.setTimestamp(timestamp += 50);
    QCoreApplication::sendEvent(&view, &e);
}
class SubmittedPaneRenderer : public UnifiedGridRenderer {
public:
    using UnifiedGridRenderer::UnifiedGridRenderer;
    using UnifiedGridRenderer::updatePaintNode;
    using UnifiedGridRenderer::updatePolish;
};
}
TEST(UgrInput, FlowPanesRouteTimeOnlyWheelPanAndDoubleClickFit) {
    QQuickView view;
    loadPaneInputView(view); ASSERT_EQ(view.status(), QQuickView::Ready);
    auto* renderer = view.rootObject()->findChild<UnifiedGridRenderer*>(); ASSERT_TRUE(renderer);
    renderer->setHeatmapService(&lab::LabData::instance().service());
    renderer->setActiveSymbol("BTC-USD"); renderer->view()->setTimeframe(60000);
    renderer->view()->setViewport(paneViewLo, paneViewHi, 99'900, 100'300);
    renderer->layers()->setCvdStripPx(96); renderer->layers()->setFlowFooter(true);
    auto& look = renderer->paneRenderSource()->cvd->presentation();
    look.hasData = true; look.dataTimeframeMs = 60000; look.dataReset = look.reset;
    CandleSeriesBuffer candles;
    for (qint64 t = epoch; t < epoch + 4 * kHourMs; t += minute)
        candles.applyHistory("BTC-USD", 60000, {{t, t + minute, 100'100, 100'200, 100'000, 100'100, 1}});
    renderer->setCandleBuffer(&candles);
    placeVolumeInPane(*renderer);
    for (const char* name : {"cvdPane", "flowFooterPane", "volumePane"}) {
        auto* pane = view.rootObject()->findChild<QQuickItem*>(name); ASSERT_TRUE(pane);
        ASSERT_GT(pane->height(), 0);
        SCOPED_TRACE(name);
        renderer->view()->setViewport(paneViewLo, paneViewHi, 99'900, 100'300);
        renderer->view()->setAutoPriceScale(false);
        auto* state = renderer->getViewState();
        const double low = state->getMinPrice(), high = state->getMaxPrice();
        const auto span = state->getVisibleTimeEnd() - state->getVisibleTimeStart();
        const auto at = pane->mapToScene({300, pane->height() / 2});
        int changes = 0;
        auto connection = QObject::connect(state, &GridViewState::viewportChanged, state, [&] { ++changes; });
        QWheelEvent wheel(at, view.mapToGlobal(at), {0, 2}, {0, 120}, Qt::NoButton, Qt::ShiftModifier,
                          Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(&view, &wheel);
        EXPECT_EQ(changes, 1);
        EXPECT_LT(state->getVisibleTimeEnd() - state->getVisibleTimeStart(), span);
        EXPECT_EQ(state->getMinPrice(), low); EXPECT_EQ(state->getMaxPrice(), high);
        const auto start = state->getVisibleTimeStart();
        paneMouse(view, QEvent::MouseButtonPress, at);
        paneMouse(view, QEvent::MouseMove, at + QPointF(40, 12));
        paneMouse(view, QEvent::MouseButtonRelease, at + QPointF(40, 12));
        EXPECT_NE(state->getVisibleTimeStart(), start);
        EXPECT_EQ(state->getMinPrice(), low); EXPECT_EQ(state->getMaxPrice(), high);
        paneMouse(view, QEvent::MouseButtonPress, at);
        paneMouse(view, QEvent::MouseButtonRelease, at);
        paneMouse(view, QEvent::MouseButtonPress, at); // Qt delivers a second press before double-click
        paneMouse(view, QEvent::MouseButtonDblClick, at);
        paneMouse(view, QEvent::MouseButtonRelease, at);
        EXPECT_TRUE(renderer->view()->autoPriceScale());
        EXPECT_LT(state->getMaxPrice() - state->getMinPrice(), high - low);
        QObject::disconnect(connection);
        // Cocoa's shared device can remain TouchPad-typed even for a later mouse notch.
        const QPointingDevice pad("shared Cocoa wheel", 127, QInputDevice::DeviceType::TouchPad,
            QPointingDevice::PointerType::Finger,
            QInputDevice::Capability::Position | QInputDevice::Capability::PixelScroll, 2, 0);
        renderer->view()->setAutoPriceScale(false);
        const double fittedLow = state->getMinPrice(), fittedHigh = state->getMaxPrice();
        auto send = [&](int angle, int pixels, Qt::ScrollPhase phase, Qt::MouseEventSource source) {
            QWheelEvent event(at, view.mapToGlobal(at), {0, pixels}, {0, angle}, Qt::NoButton,
                              Qt::NoModifier, phase, false, source, &pad);
            QCoreApplication::sendEvent(&view, &event);
        };
        send(0, 0, Qt::ScrollBegin, Qt::MouseEventSynthesizedBySystem);
        const auto beforeScroll = state->getViewportVersion();
        send(30, 15, Qt::ScrollUpdate, Qt::MouseEventSynthesizedBySystem);
        EXPECT_GT(state->getViewportVersion(), beforeScroll);
        EXPECT_TRUE(renderer->zoomGesturing());
        send(0, 0, Qt::ScrollEnd, Qt::MouseEventSynthesizedBySystem);
        EXPECT_FALSE(renderer->zoomGesturing());
        const auto afterScroll = state->getViewportVersion();
        send(120, 2, Qt::NoScrollPhase, Qt::MouseEventNotSynthesized);
        EXPECT_EQ(state->getViewportVersion(), afterScroll + 1);
        EXPECT_FALSE(renderer->zoomGesturing());
        EXPECT_EQ(state->getMinPrice(), fittedLow); EXPECT_EQ(state->getMaxPrice(), fittedHigh);
    }
    renderer->setCandleBuffer(nullptr);
}
TEST(UgrInput, PaneMappingAdvancesOnlyWhenPriceNodesAreSubmitted) {
    QQuickWindow window;
    SubmittedPaneRenderer renderer(window.contentItem());
    renderer.setSize({640, 320});
    renderer.setHeatmapService(&lab::LabData::instance().service());
    renderer.setActiveSymbol("BTC-USD"); renderer.view()->setTimeframe(60000);
    renderer.view()->setViewport(paneViewLo, paneViewHi, 99'900, 100'300);
    qint64 clock = 1000;
    renderer.setZoomClockForTest([&] { return clock; });
    window.beforeSynchronizing();
    const auto source = renderer.paneRenderSource();
    EXPECT_FALSE(source->mapping.raster.valid);
    std::unique_ptr<QSGNode> root(renderer.updatePaintNode(nullptr, nullptr));
    const auto submitted = source->mapping.raster;
    ASSERT_TRUE(submitted.valid);
    EXPECT_EQ(submitted.colPxF, renderer.currentFrameContext().raster.colPxF);
    renderer.view()->zoomClicks(1, 320, 160, true, false);
    clock += 65;
    renderer.updatePolish();
    window.beforeSynchronizing(); // prepares glide inputs, without a dirty-item submission
    EXPECT_NE(renderer.currentFrameContext().raster.colPxF, submitted.colPxF);
    EXPECT_EQ(source->mapping.raster.colPxF, submitted.colPxF);
    root.reset(renderer.updatePaintNode(root.release(), nullptr));
    EXPECT_EQ(source->mapping.raster.colPxF, renderer.currentFrameContext().raster.colPxF);
    EXPECT_NE(source->mapping.raster.colPxF, submitted.colPxF);
    renderer.setParentItem(nullptr);
}
TEST(UgrInput, FlowSelectionAndLoadingNeverResizeEnabledPanes) {
    QQuickView view;
    view.rootContext()->setContextProperty("uiTheme", nullptr);
    view.rootContext()->setContextProperty("dataSource", nullptr);
    QmlSceneController scene(&view);
    scene.loadQmlSource();
    ASSERT_TRUE(scene.isValid()) << view.errors().value(0).toString().toStdString();
    view.resize(1000, 600); view.rootObject()->setSize({1000, 600});
    auto* renderer = view.rootObject()->findChild<UnifiedGridRenderer*>(); ASSERT_TRUE(renderer);
    renderer->setHeatmapService(&lab::LabData::instance().service());
    renderer->setActiveSymbol("BTC-USD"); renderer->view()->setTimeframe(60000);
    renderer->view()->setViewport(paneViewLo, paneViewHi, 99'900, 100'300);
    renderer->layers()->setFooterMode("adaptive"); // fixed 55 px footer
    renderer->layers()->setCvdStripPx(96); renderer->layers()->setFlowFooter(true);
    GoldenFlowSource source;
    renderer->agentPort().bindFlowSource(source);
    auto& look = renderer->paneRenderSource()->cvd->presentation();
    auto* cvd = view.rootObject()->findChild<QQuickItem*>("cvdPane"); ASSERT_TRUE(cvd);
    auto* footer = view.rootObject()->findChild<QQuickItem*>("flowFooterPane"); ASSERT_TRUE(footer);
    auto deliver = [&](const QString& symbol, int tf) {
        view.beforeSynchronizing();
        auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
        batch->symbol = symbol; batch->timeframeMs = tf;
        for (qint64 t = paneViewLo; t < paneViewHi; t += tf) {
            auto& bar = batch->bars.emplace_back().bar;
            bar.startMs = t; bar.timeframeMs = tf; bar.baseScale = 1; bar.nativeTick = 1;
            bar.delta = 2; bar.buyVol = 3; bar.sellVol = 1;
        }
        source.flowBarsReceived(batch);
        QElapsedTimer deadline; deadline.start();
        while (!look.matches(tf) && deadline.elapsed() < 5000) {
            view.beforeSynchronizing();
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        }
        EXPECT_TRUE(look.matches(tf));
    };
    deliver("BTC-USD", 60000);
    ASSERT_EQ(cvd->height(), 96); ASSERT_EQ(footer->height(), 55);
    const double priceHeight = renderer->height();
    int heightChanges = 0;
    auto watch = QObject::connect(renderer, &QQuickItem::heightChanged, renderer, [&] { ++heightChanges; });
    auto sync = QObject::connect(&view, &QQuickWindow::beforeSynchronizing, renderer,
                                [&] { EXPECT_EQ(renderer->height(), priceHeight); }, Qt::DirectConnection);
    renderer->view()->setTimeframe(300000);
    EXPECT_FALSE(look.matches(300000));
    EXPECT_EQ(renderer->height(), priceHeight); EXPECT_EQ(cvd->height(), 96); EXPECT_EQ(footer->height(), 55);
    deliver("BTC-USD", 300000);
    renderer->setActiveSymbol("ETH-USD");
    EXPECT_FALSE(look.matches(300000));
    EXPECT_EQ(renderer->height(), priceHeight); EXPECT_EQ(cvd->height(), 96); EXPECT_EQ(footer->height(), 55);
    deliver("ETH-USD", 300000);
    const auto at = cvd->mapToScene({300, 40});
    paneMouse(view, QEvent::MouseButtonPress, at);
    ASSERT_TRUE(renderer->getViewState()->isDragging());
    renderer->layers()->setCvdReset("day"); // not the default, so the published data stops matching
    EXPECT_FALSE(look.matches(300000));
    EXPECT_TRUE(renderer->getViewState()->isDragging());
    deliver("ETH-USD", 300000);
    EXPECT_TRUE(renderer->getViewState()->isDragging());
    paneMouse(view, QEvent::MouseButtonRelease, at);
    EXPECT_EQ(heightChanges, 0) << "including transient frames while history is unavailable";
    QObject::disconnect(watch); QObject::disconnect(sync);
}

TEST(UgrInput, NativePinchOverBothFlowPanesZoomsOnlyTime) {
    QQuickView view;
    loadPaneInputView(view); ASSERT_EQ(view.status(), QQuickView::Ready);
    auto* renderer = view.rootObject()->findChild<UnifiedGridRenderer*>(); ASSERT_TRUE(renderer);
    renderer->setHeatmapService(&lab::LabData::instance().service());
    renderer->setActiveSymbol("BTC-USD"); renderer->view()->setTimeframe(60000);
    renderer->layers()->setCvdStripPx(96); renderer->layers()->setFlowFooter(true);
    const QPointingDevice pad("native pinch", 128, QInputDevice::DeviceType::TouchPad,
        QPointingDevice::PointerType::Finger, QInputDevice::Capability::Position, 2, 0);
    placeVolumeInPane(*renderer);
    for (const char* name : {"cvdPane", "flowFooterPane", "volumePane"}) {
        SCOPED_TRACE(name);
        renderer->view()->setViewport(paneViewLo, paneViewHi, 99'900, 100'300);
        auto* state = renderer->getViewState();
        auto* pane = view.rootObject()->findChild<QQuickItem*>(name); ASSERT_TRUE(pane);
        const auto at = pane->mapToScene({300, pane->height() / 2});
        auto pinch = [&](Qt::NativeGestureType type, double value) {
            QNativeGestureEvent event(type, &pad, 2, at, at, view.mapToGlobal(at), value, {});
            QCoreApplication::sendEvent(&view, &event);
        };
        const auto span = state->getVisibleTimeEnd() - state->getVisibleTimeStart();
        const double low = state->getMinPrice(), high = state->getMaxPrice();
        pinch(Qt::BeginNativeGesture, 0);
        pinch(Qt::ZoomNativeGesture, .2);
        EXPECT_LT(state->getVisibleTimeEnd() - state->getVisibleTimeStart(), span);
        EXPECT_TRUE(renderer->zoomGesturing());
        EXPECT_EQ(state->getMinPrice(), low); EXPECT_EQ(state->getMaxPrice(), high);
        pinch(Qt::EndNativeGesture, 0);
        EXPECT_LT(state->getVisibleTimeEnd() - state->getVisibleTimeStart(), span);
        EXPECT_FALSE(renderer->zoomGesturing());
        EXPECT_EQ(state->getMinPrice(), low); EXPECT_EQ(state->getMaxPrice(), high);
    }
}

TEST(UgrInput, DividerGrabExcludesTimeWheelAndPinchUntilRelease) {
    QQuickView view;
    loadPaneInputView(view);
    ASSERT_EQ(view.status(), QQuickView::Ready);
    auto* renderer = view.rootObject()->findChild<UnifiedGridRenderer*>();
    auto* volume = view.rootObject()->findChild<QQuickItem*>("volumePane");
    ASSERT_TRUE(renderer && volume);
    renderer->setActiveSymbol("BTC-USD");
    renderer->view()->setTimeframe(minute);
    renderer->view()->setViewport(paneViewLo, paneViewHi, 99'900, 100'300);
    placeVolumeInPane(*renderer);
    const QPointingDevice pad("native pinch", 128, QInputDevice::DeviceType::TouchPad,
        QPointingDevice::PointerType::Finger, QInputDevice::Capability::Position, 2, 0);
    const auto start = renderer->view()->getVisibleTimeStart(), end = renderer->view()->getVisibleTimeEnd();
    const auto at = volume->mapToScene({320, 1}), to = at + QPointF(41, -16);
    paneMouse(view, QEvent::MouseButtonPress, at);
    paneMouse(view, QEvent::MouseMove, to);
    EXPECT_EQ(volume->height(), 80);
    for (const auto point : {to, to + QPointF(0, 31), to - QPointF(0, 32)}) {
        QWheelEvent wheel(point, view.mapToGlobal(point), {}, {0, 120}, Qt::LeftButton, Qt::NoModifier,
                          Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(&view, &wheel);
        EXPECT_EQ(renderer->view()->getVisibleTimeStart(), start);
        EXPECT_EQ(renderer->view()->getVisibleTimeEnd(), end);
        for (auto type : {Qt::BeginNativeGesture, Qt::ZoomNativeGesture, Qt::EndNativeGesture}) {
            QNativeGestureEvent event(type, &pad, 2, point, point, view.mapToGlobal(point), .2, {});
            QCoreApplication::sendEvent(&view, &event);
        }
        EXPECT_FALSE(renderer->zoomGesturing());
        EXPECT_EQ(renderer->view()->getVisibleTimeStart(), start);
        EXPECT_EQ(renderer->view()->getVisibleTimeEnd(), end);
        EXPECT_EQ(volume->height(), 80);
    }
    paneMouse(view, QEvent::MouseButtonRelease, to);
    const auto body = volume->mapToScene({300, 30});
    QWheelEvent wheel(body, view.mapToGlobal(body), {}, {0, 120}, Qt::NoButton, Qt::NoModifier,
                      Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(&view, &wheel);
    EXPECT_LT(renderer->view()->getVisibleTimeEnd() - renderer->view()->getVisibleTimeStart(), end - start);
}

TEST(UgrInput, ApiPaneTargetsKeepTimeAxisDoubleClickOnTheBottomGutter) {
    QQuickView view;
    loadPaneInputView(view); ASSERT_EQ(view.status(), QQuickView::Ready);
    auto* renderer = view.rootObject()->findChild<UnifiedGridRenderer*>(); ASSERT_TRUE(renderer);
    renderer->setHeatmapService(&lab::LabData::instance().service());
    renderer->setActiveSymbol("BTC-USD"); renderer->view()->setTimeframe(60000);
    renderer->view()->setViewport(paneViewLo, paneViewHi, 99'900, 100'300);
    renderer->layers()->setCvdStripPx(96); renderer->layers()->setFlowFooter(true);
    CandleSeriesBuffer candles;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (qint64 t = epoch; t < epoch + 4 * kHourMs; t += minute)
        bars.push_back({t, t + minute, 100'100, 100'200, 100'000, 100'100, 1});
    candles.applyHistory("BTC-USD", 60000, bars); renderer->setCandleBuffer(&candles);
    QElapsedTimer deadline; deadline.start();
    while (renderer->gpuHeatmapLayer()->liveAnchorMs() <= 0 && deadline.elapsed() < 5000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    ASSERT_GT(renderer->gpuHeatmapLayer()->liveAnchorMs(), 0);
    AgentApi::InputDispatcher input;
    auto apply = [&](const char* kind, const char* target, double y, int delta = 0) {
        const auto chart = renderer->mapRectToScene(renderer->boundingRect());
        return input.apply(&view, chart, {kind, target, 300, y, delta, {}}).status;
    };
    EXPECT_EQ(apply("wheel", "volume", 25, 120), 503);
    placeVolumeInPane(*renderer);
    for (const char* target : {"footer", "cvd", "volume"}) {
        renderer->view()->setViewport(paneViewLo, paneViewHi, 99'900, 100'300);
        ASSERT_EQ(apply("wheel", target, 25, 120), 200);
        EXPECT_EQ(renderer->getViewState()->getMinPrice(), 99'900);
        EXPECT_EQ(renderer->getViewState()->getMaxPrice(), 100'300);
        ASSERT_EQ(apply("doubleClick", target, 5), 200);
        EXPECT_TRUE(renderer->view()->autoPriceScale());
        EXPECT_FALSE(renderer->view()->autoScrollEnabled()) << "pane fits price, not the live time window";
    }
    heatmap::HeatmapChartSettings hidden;
    hidden.volumePlacement = "pane";
    hidden.showVolumeBars = false;
    renderer->candles()->setCandleAppearance(hidden);
    EXPECT_EQ(apply("wheel", "volume", 25, 120), 503);
    renderer->view()->setAutoPriceScale(false);
    ASSERT_EQ(apply("doubleClick", "timeAxis", 5), 200);
    EXPECT_TRUE(renderer->view()->autoScrollEnabled()) << "timeAxis must reset, not hit the footer";
    EXPECT_TRUE(renderer->view()->autoPriceScale());
    renderer->setCandleBuffer(nullptr);
}

namespace {
constexpr qint64 kStockHour = 3'600'000, kStock15m = 900'000, kStock4h = 4 * kStockHour;
constexpr qint64 kStockOpen = 1'797'843'600'000; // Mon 2026-12-21 04:00 New York
constexpr qint64 stockTime(double hours) { return kStockOpen + qint64(hours * kStockHour); }
// Two synthetic full days in a row. 5.5 h is the 09:30 open.
std::vector<StockSession> stockHours() {
    using Kind = StockSession::Kind;
    return {{stockTime(0), stockTime(5.5), Kind::Premarket}, {stockTime(12), stockTime(16), Kind::AfterHours},
            {stockTime(16), stockTime(24), Kind::Overnight}, {stockTime(24), stockTime(29.5), Kind::Premarket},
            {stockTime(36), stockTime(40), Kind::AfterHours}};
}
// Nothing trades after the first day's bell: its announced after-hours slots stay empty.
std::vector<CandleSeriesBuffer::CandleBar> stockBars(qint64 tf) {
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (qint64 t = stockTime(0); t < stockTime(40); t += tf)
        if (t < stockTime(12) || t >= stockTime(24)) bars.push_back({t, t + tf, 100, 103, 97, 101, 4});
    return bars;
}
} // namespace

TEST(UgrCandleCpu, StockSessionsFollowTheSelectedIntradayStockAndItsOwnPage) {
    UnifiedGridRenderer renderer;
    CandleSeriesBuffer buffer;
    renderer.setCandleBuffer(&buffer);
    const auto panes = renderer.paneRenderSource();
    const auto& shown = panes->sessions->published();
    const auto hours = stockHours();
    renderer.setActiveSymbol("EQ:AAPL");
    renderer.view()->setTimeframe(kStock15m);
    EXPECT_TRUE(shown.sessions.empty());
    buffer.replaceObserved("EQ:AAPL", kStock15m, stockBars(kStock15m), hours);
    EXPECT_EQ(shown.sessions, hours);
    EXPECT_EQ(shown.timeframeMs, kStock15m);
    renderer.view()->setTimeframe(kStock4h);
    EXPECT_TRUE(shown.sessions.empty()) << "the 4h page has not arrived";
    buffer.replaceObserved("EQ:AAPL", kStock4h, stockBars(kStock4h), hours);
    EXPECT_EQ(shown.sessions, hours);
    EXPECT_EQ(shown.timeframeMs, kStock4h);
    buffer.replaceObserved("EQ:AAPL", kStock4h, stockBars(kStock4h));
    EXPECT_TRUE(shown.sessions.empty()) << "a page without hours withdraws the old ones";
    buffer.replaceObserved("EQ:AAPL", kStock4h, stockBars(kStock4h), hours);
    // Hours in a series this chart must not shade: daily and longer candles, crypto, executions.
    for (const auto& [symbol, tf] : {std::pair{"EQ:AAPL", 24 * kStockHour}, std::pair{"EQ:AAPL", 7 * 24 * kStockHour},
                                     std::pair{"EQ:AAPL", 30 * 24 * kStockHour}, std::pair{"BTC-USD", kStock4h},
                                     std::pair{"BTC-USD", kStock15m}, std::pair{"TICK:BTC-USD", kStock15m}}) {
        SCOPED_TRACE(::testing::Message() << symbol << " " << tf);
        buffer.replaceObserved(symbol, tf, {{stockTime(0), stockTime(0) + tf, 100, 103, 97, 101, 4}}, hours);
        renderer.setActiveSymbol(symbol);
        renderer.view()->setTimeframe(tf);
        EXPECT_TRUE(shown.sessions.empty());
        renderer.setActiveSymbol("EQ:AAPL");
        renderer.view()->setTimeframe(kStock4h);
        EXPECT_EQ(shown.sessions, hours) << "back to the stock";
    }
    renderer.setActiveSymbol("EQ:MSFT");
    EXPECT_TRUE(shown.sessions.empty()) << "another stock, before its page";
    renderer.setActiveSymbol("EQ:AAPL");
    EXPECT_EQ(shown.sessions, hours);
    renderer.setCandleBuffer(nullptr);
    EXPECT_TRUE(shown.sessions.empty());
}

TEST(UgrCandleCpu, StockSessionsShareTheVolumePanesTimeAxisBehindUnchangedBars) {
    using Kind = StockSession::Kind;
    constexpr int tf = int(kStock4h);
    for (const double dpr : {1., 1.5, 2.}) {
        SCOPED_TRACE(dpr);
        VolumeCpuScene scene(tf, dpr, 48);
        VolumePaneGeometry pane;
        pane.attach(scene.volume);
        pane.setWidth(scene.volume.width() + 68);
        pane.setGutterWidth(68);
        pane.submit();
        scene.update();
        auto* const bars = pane.geometry(); // the first node until there are hours
        ASSERT_EQ(bars->vertexCount(), 18);
        const auto* first = bars->vertexDataAsColoredPoint2D();
        const std::vector<QSGGeometry::ColoredPoint2D> before(first, first + 18);
        const auto draws = pane.draws();
        auto& state = *scene.provider.paneRenderSource()->sessions;
        ASSERT_TRUE(state.current().sessions.empty());
        // The last one runs on under the value gutter. The first starts before the view.
        state.publish(std::vector<StockSession>{{tf / 2, tf + tf * 3 / 8, Kind::Premarket},
                                                {2LL * tf, 3LL * tf, Kind::AfterHours},
                                                {3LL * tf, 5LL * tf, Kind::Overnight}}, tf);
        scene.window.afterSynchronizing();
        auto* const shade = pane.geometry();
        ASSERT_NE(shade, bars) << "the bands sit behind the bars";
        ASSERT_EQ(static_cast<QSGGeometryNode*>(pane.root->firstChild()->nextSibling())->geometry(), bars);
        const auto* v = shade->vertexDataAsColoredPoint2D();
        ASSERT_GE(shade->vertexCount(), 18);
        const double edges[][2] = {{0, 18}, {48, 96}, {96, 144}}; // device px. 144 is the plot's end.
        // The default #FF9800, #2664FF and #D500FF at 8%, premultiplied.
        const std::array<std::array<int, 4>, 3> fills{{{20, 11, 0, 20}, {2, 7, 20, 20}, {16, 0, 20, 20}}};
        for (int i = 0; i < 3; ++i) {
            SCOPED_TRACE(i);
            const auto &topLeft = v[6 * i], &bottomRight = v[6 * i + 5];
            EXPECT_FLOAT_EQ(topLeft.x, float(edges[i][0] / dpr));
            EXPECT_FLOAT_EQ(bottomRight.x, float(edges[i][1] / dpr));
            EXPECT_EQ(topLeft.y, 0);
            EXPECT_EQ(bottomRight.y, 64);
            EXPECT_EQ((std::array<int, 4>{topLeft.r, topLeft.g, topLeft.b, topLeft.a}), fills[size_t(i)]);
        }
        EXPECT_EQ(v[11].x, v[12].x) << "one shared edge, one coat";
        EXPECT_EQ(pane.draws(), draws) << "the bars were not rebuilt";
        EXPECT_EQ(std::memcmp(bars->vertexData(), before.data(), before.size() * sizeof(before[0])), 0);
        const auto reads = scene.provider.reads;
        gAllocations = 0; gCountAllocations = true;
        for (int i = 0; i < 100; ++i) scene.window.afterSynchronizing();
        gCountAllocations = false;
        EXPECT_EQ(gAllocations, 0u);
        EXPECT_EQ(scene.provider.reads, reads) << "render sync never asks the chart object";
        state.publish({}, 0);
        scene.window.afterSynchronizing();
        for (int i = 0; i < shade->vertexCount(); ++i) ASSERT_EQ(v[i].a, 0) << "no stale band";
        EXPECT_EQ(pane.draws(), draws);
    }
}

// The real chart, drawn with the bands off and on. Only announced hours inside the plot and the Volume
// pane may differ, by exactly one coat, and candles stay on top. Synthetic prices and hours.
TEST(StockSessionsGpu, ShadeExactlyTheAnnouncedHoursOfPriceAndVolume) {
    if (const auto why = lab::gpuUnavailableReason(); !why.isEmpty())
        GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
    lab::OffscreenQuick scene;
    QString error;
    ASSERT_TRUE(scene.create({768, 480}, &error)) << error.toStdString();
    auto* window = scene.window();
    // QQuickRenderControl omits the window loop's afterSynchronizing signal.
    QObject::connect(window, &QQuickWindow::beforeRendering, window,
                     [window] { window->afterSynchronizing(); }, Qt::DirectConnection);
    CandleSeriesBuffer buffer;
    for (const auto tf : {kStock15m, kStock4h}) buffer.replaceObserved("EQ:AAPL", tf, stockBars(tf), stockHours());
    const QVariantMap source{{"candleBuffer", QVariant::fromValue<QObject*>(&buffer)}};
    QQmlEngine engine;
    engine.addImportPath("qrc:/qt/qml");
    engine.rootContext()->setContextProperty("uiTheme", nullptr); // a black chart background
    engine.rootContext()->setContextProperty("dataSource", source);
    QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    std::unique_ptr<QObject> owner(component.create());
    auto* root = qobject_cast<QQuickItem*>(owner.get());
    ASSERT_TRUE(root) << component.errorString().toStdString();
    root->setSize({768, 480});
    root->setParentItem(window->contentItem());
    ASSERT_TRUE(root->setProperty("symbol", "EQ:AAPL"));
    auto* chart = root->findChild<UnifiedGridRenderer*>();
    ASSERT_TRUE(chart);
    chart->layers()->setCandlesOnly(true);
    chart->setActiveSymbol("EQ:AAPL");
    heatmap::HeatmapChartSettings look;
    const auto draw = [&](bool on) {
        look.showStockSessions = on;
        chart->candles()->setCandleAppearance(look);
        chart->candles()->setStockSessions(look);
        scene.renderFrame(&error); // lets a new pane height and the axis text settle
        return scene.renderFrame(&error).convertToFormat(QImage::Format_RGB32);
    };
    const QRgb candle = QColor(QString::fromStdString(look.candleUpColor)).rgb();
    const std::array<QRgb, 3> coat{qRgb(20, 11, 0), qRgb(2, 7, 20), qRgb(16, 0, 20)}; // over black
    const auto check = [&](double dpr) {
        const auto plain = draw(false), shaded = draw(true);
        ASSERT_FALSE(plain.isNull() || shaded.isNull()) << error.toStdString();
        const auto camera = chart->paneRenderSource()->mapping;
        ASSERT_TRUE(candle_pixels::axisSnap(camera.raster).x);
        const auto device = [&](const QQuickItem* item) {
            const auto r = item->mapRectToScene(item->boundingRect());
            return QRect(QPoint(qRound(r.left() * dpr), qRound(r.top() * dpr)),
                         QPoint(qRound(r.right() * dpr) - 1, qRound(r.bottom() * dpr) - 1));
        };
        const QRect price = device(chart);
        auto* pane = root->findChild<QQuickItem*>("volumePane");
        ASSERT_TRUE(pane);
        const bool separate = look.volumePlacement == "pane";
        ASSERT_EQ(pane->isVisible(), separate);
        QRect volume = separate ? device(pane) : QRect();
        if (separate) volume.setRight(price.right()); // never the value gutter
        std::vector<int> kindAt(size_t(plain.width()), -1);
        for (const auto& s : stockHours()) {
            const auto edge = [&](qint64 t) { return price.left() + qRound(camera.mapping.timeToScreenX(double(t)) * dpr); };
            ASSERT_LT(edge(s.startMs), edge(s.endMs));
            for (int x = std::max(price.left(), edge(s.startMs)); x < std::min(price.right() + 1, edge(s.endMs)); ++x)
                kindAt[size_t(x)] = int(s.kind);
        }
        std::array<int, 3> onPrice{}, onVolume{};
        int candlePixels = 0;
        for (int y = 0; y < plain.height(); ++y) {
            const auto* off = reinterpret_cast<const QRgb*>(plain.constScanLine(y));
            const auto* now = reinterpret_cast<const QRgb*>(shaded.constScanLine(y));
            for (int x = 0; x < plain.width(); ++x) {
                const int kind = kindAt[size_t(x)];
                const bool inPrice = price.contains(x, y), inVolume = volume.contains(x, y);
                if (kind < 0 || !(inPrice || inVolume)) {
                    ASSERT_EQ(now[x], off[x]) << "stray shade at " << x << ", " << y;
                } else if (off[x] == candle) {
                    ++candlePixels;
                    ASSERT_EQ(now[x], off[x]) << "a wick or body lost ink at " << x << ", " << y;
                } else if (off[x] == qRgb(0, 0, 0)) {
                    ASSERT_EQ(now[x], coat[size_t(kind)]) << "not one coat at " << x << ", " << y;
                    ++(inPrice ? onPrice : onVolume)[size_t(kind)];
                }
            }
        }
        EXPECT_GT(candlePixels, 0);
        for (int kind = 0; kind < 3; ++kind) {
            EXPECT_GT(onPrice[size_t(kind)], 0) << kind;
            // Joined bars cover both premarkets. The quiet evening and the night stay bare in the pane.
            if (separate && kind > 0) EXPECT_GT(onVolume[size_t(kind)], 0) << kind;
        }
    };
    for (const double dpr : {1., 2.}) {
        ASSERT_TRUE(scene.setDevicePixelRatio(dpr, &error));
        window->screenChanged(window->screen());
        for (const auto tf : {kStock15m, kStock4h}) {
            for (const char* placement : {"overlay", "pane"}) {
                SCOPED_TRACE(::testing::Message() << "dpr=" << dpr << " tfMs=" << tf << " volume=" << placement);
                look.volumePlacement = placement;
                chart->view()->setTimeframe(tf);
                chart->view()->setViewport(stockTime(-2), stockTime(42), 90, 110);
                ASSERT_NO_FATAL_FAILURE(check(dpr));
                chart->view()->setViewport(stockTime(3), stockTime(19), 90, 110); // zoomed and panned: 09:30 mid-plot
                ASSERT_NO_FATAL_FAILURE(check(dpr));
            }
        }
    }
    chart->setCandleBuffer(nullptr);
}
