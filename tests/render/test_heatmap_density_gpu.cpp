// Native QRhi evidence for density suspension; CPU policy/queue tests are separate.
#include "../servermodel/FakeChunkTransport.hpp"
#include "HeatmapNodeFixtures.hpp"
#include "UnifiedGridRenderer.h"
#include "chart/shell/HeatmapChartPort.hpp"
#include "lab/OffscreenQuick.hpp"
#include "lab/RhiBackend.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "render/CandlestickOverlayItem.hpp"
#include "datasources/CandleSeriesBuffer.hpp"
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QQuickWindow>
#include <private/qquickitem_p.h>
#include <gtest/gtest.h>
#include <iostream>

namespace {
using namespace heatmap;
constexpr int64_t start = nodefx::kEpoch / kHourMs * kHourMs, end = start + kHourMs;
class HeatmapDensityGpu : public testing::Test {
protected:
    FakeChunkTransport *transport = nullptr;
    std::unique_ptr<HeatmapDataService> service;
    std::unique_ptr<lab::OffscreenQuick> scene;
    std::unique_ptr<UnifiedGridRenderer> item;
    QString error;
    QImage image;
    void SetUp() override {
        if (const auto why = lab::gpuUnavailableReason(); !why.isEmpty())
            GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
        service = std::make_unique<HeatmapDataService>([&](QObject *) { return transport = new FakeChunkTransport; });
        service->onData([&] {
            const nodefx::Shape shape{99'980, 100'040, 99'980, 100'040, 100'000, false};
            for (const auto &source : {nodefx::kCoarse, nodefx::kFine}) {
                auto columns = std::make_shared<const SparseColumns>(nodefx::minuteColumns(source, start, end, 1, shape));
                service->store().put({"BTC-USD", source, kMinuteMs, start}, columns, {true, end, 1}, 1);
            }
            transport->goOnline(); transport->push(nodefx::availability(start, end));
        });
        scene = std::make_unique<lab::OffscreenQuick>();
        ASSERT_TRUE(scene->create({640, 320}, &error)) << error.toStdString();
        scene->window()->setColor(Qt::black);
        item = std::make_unique<UnifiedGridRenderer>(scene->window()->contentItem());
        item->setSize({640, 320}); item->setHeatmapService(service.get());
        item->setActiveSymbol("BTC-USD"); item->view()->setTimeframe(int(kMinuteMs));
        HeatmapChartSettings settings;
        settings.manualTick = 100; settings.sensitivityReady = true;
        settings.sensitivityMin = .001; settings.sensitivityMax = 1;
        settings.extendHeatmap = true; settings.crossfadeMs = 100;
        item->setHeatmapChartSettings(settings, true);
        narrow();
    }
    void TearDown() override {
        item.reset();
        if (scene) scene->renderFrame(&error);
        scene.reset(); service.reset();
    }
    auto &gpu() { return *item->gpuHeatmapLayer(); }
    auto &stats() { return gpu().tileStats(); }
    void narrow() { item->view()->setViewport(start + 10 * kMinuteMs, start + 20 * kMinuteMs, 99'990, 100'020); }
    void wide() { item->view()->setViewport(start, start + 8192 * int64_t(item->view()->getCurrentTimeframe()), 99'990, 100'020); }
    QSGNode *tile() {
        const auto root = QQuickItemPrivate::get(item.get())->paintNode;
        return root && root->firstChild() ? root->firstChild()->firstChild() : nullptr;
    }
    bool frame() {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        item->update(); image = scene->renderFrame(&error); return !image.isNull();
    }
    template<class Predicate> bool wait(Predicate done) {
        QElapsedTimer timer; timer.start();
        while (timer.elapsed() < 30'000) { if (!frame()) return false; if (done()) return true; }
        return false;
    }
};
TEST_F(HeatmapDensityGpu, ResidentPictureAndLabelsDisappearThenCurrentContentReturns) {
    ASSERT_TRUE(wait([&] { return gpu().settled(); })) << error.toStdString();
    ASSERT_GT(stats().residentSources.load(), 0u); ASSERT_TRUE(tile());
    wide();
    ASSERT_TRUE(wait([&] { return gpu().densitySuspended() && !tile(); })) << error.toStdString();
    EXPECT_EQ(item->getViewState()->getVisibleTimeEnd() - item->getViewState()->getVisibleTimeStart(), 8192 * kMinuteMs);
    EXPECT_EQ(stats().residentBytes.load(), 0u); EXPECT_EQ(stats().drawnTfMs.load(), 0);
    EXPECT_FALSE(stats().holding.load()); EXPECT_FALSE(stats().crossfading.load());
    EXPECT_EQ(stats().extendFromMs.load(), 0); EXPECT_EQ(stats().extendBucket.load(), -1);
    EXPECT_FALSE(gpu().labelsForFrame()); EXPECT_FALSE(gpu().labelsPending());
    const auto uploads = stats().sourcesUploaded.load(), bins = stats().binPasses.load();
    for (int i = 0; i < 8; ++i) { ASSERT_TRUE(frame()); EXPECT_FALSE(tile()); }
    const auto suspendedImage = image;
    item->layers()->setHeatmapEnabled(false); ASSERT_TRUE(frame());
    EXPECT_EQ(image, suspendedImage) << "suspension contributes no heatmap or label pixels";
    item->layers()->setHeatmapEnabled(true);
    EXPECT_EQ(stats().sourcesUploaded.load(), uploads); EXPECT_EQ(stats().binPasses.load(), bins);
    narrow(); ASSERT_TRUE(wait([&] { return gpu().settled(); })) << error.toStdString();
    EXPECT_TRUE(tile()); EXPECT_GT(stats().residentSources.load(), 0u);
    EXPECT_GT(stats().sourcesUploaded.load(), uploads);
    EXPECT_EQ(stats().errors.load(), 0u);
}
TEST_F(HeatmapDensityGpu, SuspendDuringUploadAndCrossfadeThenTeardown) {
    auto settings = gpu().settings(); settings.uploadBudgetBytes = 1024;
    item->setHeatmapChartSettings(settings, true);
    gpu().setCaptureForTest(std::make_shared<gpu::HeatmapCellCapture>());
    ASSERT_TRUE(wait([&] { return stats().sourcesUploaded.load() > 0 && !stats().complete.load(); }))
        << "must suspend a partially uploaded picture: " << error.toStdString();
    wide(); ASSERT_TRUE(frame()); EXPECT_FALSE(tile());
    settings.uploadBudgetBytes = 32ull << 20; settings.crossfadeMs = 10'000;
    item->setHeatmapChartSettings(settings, true);
    narrow(); ASSERT_TRUE(wait([&] { return gpu().settled(); })) << error.toStdString();
    settings.manualTick = 500; item->setHeatmapChartSettings(settings, true);
    ASSERT_TRUE(wait([&] { return stats().crossfading.load(); })) << error.toStdString();
    wide(); ASSERT_TRUE(frame()); EXPECT_FALSE(tile());
    EXPECT_FALSE(stats().crossfading.load()); EXPECT_FALSE(stats().wantsFrame.load());
    item->view()->setTimeframe(int(kHourMs)); wide();
    item->setActiveSymbol("ETH-USD"); ASSERT_TRUE(frame());
    EXPECT_FALSE(tile()); EXPECT_FALSE(gpu().labelsForFrame());
    // Explicit service-first destruction while suspended; the node's readback and
    // QRhi cleanup callbacks must already have drained before these owners vanish.
    service.reset(); ASSERT_TRUE(frame());
    EXPECT_EQ(gpu().controller(), nullptr);
    item.reset(); ASSERT_FALSE(scene->renderFrame(&error).isNull());
}
TEST_F(HeatmapDensityGpu, ExactStoredDensityBoundaryDrawsAndOneMillisecondOverRetires) {
    for (double width : {640., 641., 1059., 1059.5, 1920., 1921.}) for (double dpr : {1., 1.1, 2.}) {
        SCOPED_TRACE(testing::Message() << width << '/' << dpr);
        ASSERT_TRUE(scene->setDevicePixelRatio(dpr, &error)); item->setSize({width, 320});
        const int64_t limit = int64_t(width * kMinuteMs);
        ASSERT_EQ(heatmap::maxTimeSpanMs(width, kMinuteMs), double(limit));
        for (int64_t span : {limit - kMinuteMs, limit, limit + 1, limit}) {
            SCOPED_TRACE(testing::Message() << "stored span=" << span << " limit=" << limit);
            // Keep the recorded hour inside the 640-pixel readback target even
            // when the chart item is wider than the offscreen window.
            item->view()->setViewport(start, start + span, 99'990, 100'020);
            if (span <= limit) {
                ASSERT_TRUE(wait([&] { return gpu().settled(); })) << error.toStdString();
                const auto camera = item->rasterCameraNow(false);
                EXPECT_LE(camera.drawnEndMs - camera.drawnStartMs, double(limit) * (1 + 1e-9));
                if (span == limit) EXPECT_NEAR(camera.colPxF, camera.widthDev * double(kMinuteMs) / limit, 1e-12);
                EXPECT_FALSE(gpu().densitySuspended()); EXPECT_TRUE(tile());
                EXPECT_GT(stats().residentSources.load(), 0u);
                if (span == limit) {
                    const auto painted = image;
                    item->layers()->setHeatmapEnabled(false); ASSERT_TRUE(frame());
                    EXPECT_NE(image, painted) << "one-logical-pixel columns contribute heatmap pixels";
                    item->layers()->setHeatmapEnabled(true); ASSERT_TRUE(frame());
                }
            } else {
                ASSERT_TRUE(frame());
                EXPECT_TRUE(gpu().densitySuspended()); EXPECT_FALSE(tile());
                EXPECT_EQ(stats().residentBytes.load(), 0u);
            }
        }
    }
}
TEST_F(HeatmapDensityGpu, ManualDollarRowsDrawAtOneLogicalPixelWithoutTheThinRowCue) {
    auto settings = gpu().settings(); settings.showLabels = false;
    item->setHeatmapChartSettings(settings, true);
    for (double dpr : {1., 1.1, 2.}) {
        SCOPED_TRACE(dpr);
        ASSERT_TRUE(scene->setDevicePixelRatio(dpr, &error));
        narrow(); ASSERT_TRUE(wait([&] { return gpu().settled() && gpu().tickUnits() == 100; }));
        item->view()->setViewport(start + 10 * kMinuteMs, start + 20 * kMinuteMs, 99'840, 100'160);
        ASSERT_TRUE(wait([&] { return gpu().settled(); })) << error.toStdString();
        EXPECT_EQ(gpu().tickUnits(), 100);
        EXPECT_NEAR(item->rasterCameraNow(false).rowPxF / dpr, 1, 1e-9);
        EXPECT_FALSE(gpu().resolutionIndicator().contains("rows are too thin at this zoom"));
        const auto painted = image;
        item->layers()->setHeatmapEnabled(false); ASSERT_TRUE(frame());
        EXPECT_NE(image, painted) << "one-logical-pixel rows contribute heatmap pixels";
        item->layers()->setHeatmapEnabled(true); ASSERT_TRUE(frame());
    }
}
TEST_F(HeatmapDensityGpu, PriceLimitsRemainFiniteThroughSuspensionAndReturn) {
    ASSERT_TRUE(wait([&] { return gpu().settled(); }));
    const double maximum = item->getViewState()->maxPriceSpan(), minimum = item->getViewState()->minPriceSpan();
    ASSERT_GT(maximum, 0); ASSERT_GT(minimum, 0);
    wide(); ASSERT_TRUE(wait([&] { return gpu().densitySuspended() && !tile(); }));
    EXPECT_EQ(item->getViewState()->maxPriceSpan(), maximum);
    EXPECT_EQ(item->getViewState()->minPriceSpan(), minimum);
    for (int i = 0; i < 80; ++i) item->view()->zoomPriceClicks(-1, 160);
    EXPECT_EQ(item->getViewState()->maxPriceSpan(), maximum);
    EXPECT_LE(item->getViewState()->getMaxPrice() - item->getViewState()->getMinPrice(), maximum);
    narrow(); ASSERT_TRUE(wait([&] { return gpu().settled(); })) << error.toStdString();
    EXPECT_EQ(stats().errors.load(), 0u);
}
TEST_F(HeatmapDensityGpu, RealPortMatrixAtLogicalWidthsAndDeviceRatios) {
    ASSERT_TRUE(wait([&] { return gpu().settled(); })) << error.toStdString();
    CandleSeriesBuffer candleData;
    for (int64_t tf : {kMinuteMs, kHourMs}) {
        std::vector<CandleSeriesBuffer::CandleBar> bars;
        for (int i = 0; i < 8192; ++i)
            bars.push_back({start + i * tf, start + (i + 1) * tf, 100'000, 100'010, 99'995, 100'005, 1});
        candleData.applyHistory("BTC-USD", tf, bars);
    }
    auto candles = std::make_unique<CandlestickOverlayItem>(item.get());
    candles->setCandleBuffer(&candleData); candles->setMappingProvider(item.get());
    candles->setSymbol("BTC-USD");
    for (double width : {1920., 2560.}) for (double dpr : {1., 1.1, 2.}) {
        ASSERT_TRUE(scene->setDevicePixelRatio(dpr, &error)) << error.toStdString();
        item->setSize({width, 320}); candles->setSize({width, 320});
        for (int64_t tf : {kMinuteMs, kHourMs}) for (int mask = 0; mask < 8; ++mask) {
            SCOPED_TRACE(testing::Message() << width << '/' << dpr << '/' << tf << '/' << mask);
            item->layers()->setHeatmapEnabled(mask & 1);
            item->layers()->setFootprintEnabled(mask & 2);
            item->layers()->setProfilesEnabled(mask & 4);
            item->view()->setTimeframe(int(tf)); candles->setTimeframeMs(int(tf)); wide(); ASSERT_TRUE(frame());
            chart::HeatmapChartPort port(*item, gpu());
            EXPECT_EQ(port.limits().maxTimeMs, 0);
            EXPECT_EQ(item->getViewState()->maxTimeSpanMs(), 8192.0 * tf);
            EXPECT_EQ(item->getViewState()->getVisibleTimeEnd() - item->getViewState()->getVisibleTimeStart(), 8192 * tf);
            EXPECT_TRUE(gpu().densitySuspended()); EXPECT_FALSE(tile());
            EXPECT_TRUE(QQuickItemPrivate::get(candles.get())->paintNode) << "candles remain enabled at maximum zoom";
        }
    }
}
} // namespace
int main(int argc, char **argv) {
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    lab::selectQuickSceneGraph();
    Q_INIT_RESOURCE(sentinel_ui_fonts);
    std::cout << "[sentinel] " << lab::describeRhi().toStdString() << std::endl;
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
