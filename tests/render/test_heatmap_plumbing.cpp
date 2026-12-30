#include "../servermodel/FakeChunkTransport.hpp"
#include "ConfigLoader.hpp"
#include "chart/core/PaneValueAxis.hpp"
#include "lab/LabData.hpp"
#include "protocol/SentinelStreamClient.hpp"
#include "protocol/SentinelStreamClientTransport.hpp"
#include "render/heatmap/HeatmapDataService.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "render/heatmap/HeatmapSettingsStore.hpp"
#include "render/heatmap/HeatmapSettingsModel.hpp"
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QJsonArray>
#include <QPointer>
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace {
using namespace heatmap;
class HeatmapPlumbing : public testing::Test {
protected:
    int argc = 1;
    char name[5] = "test";
    char *argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
    void drain(HeatmapDataService &service) {
        // Cross-thread barriers plus explicit MetaCall drains, no timed waits.
        for (int i = 0; i < 4; ++i) service.onData([] { QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall); });
    }
    void drainGui(HeatmapDataService &service) {
        for (int i = 0; i < 12; ++i) {
            service.onData([] { QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall); });
            QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        }
    }
    protocol::chunkwire::Availability availability() {
        protocol::chunkwire::Availability a;
        a.symbol = "BTC-USD";
        a.chunkWireVersion = kChunkWireVersion;
        protocol::chunkwire::SourceInfo source;
        source.id = kChunkSources.front().id;
        source.latestGrid = protocol::chunkwire::GridInfo{};
        source.latestGrid->priceScale = 100;
        const int64_t start = recording::kHmc2MinMs + 50 * kDayMs;
        source.levels.push_back({kMinuteMs, kHourMs, start + 3 * kHourMs, start, start + 3 * kHourMs - kMinuteMs});
        a.sources.push_back(source);
        return a;
    }
};
TEST_F(HeatmapPlumbing, ServiceShutdownForgetsController) {
    gpu::HeatmapGpuLayer layer;
    auto service = std::make_unique<HeatmapDataService>([](QObject *) { return new FakeChunkTransport; });
    layer.setService(service.get());
    layer.setActive(true);
    ASSERT_NE(layer.controller(), nullptr);
    service.reset();
    EXPECT_EQ(layer.service(), nullptr);
    EXPECT_EQ(layer.controller(), nullptr);
    service = std::make_unique<HeatmapDataService>([](QObject *) { return new FakeChunkTransport; });
    layer.setService(service.get());
}

TEST_F(HeatmapPlumbing, ZoomOutSmoothingPersistsAndReachesTheFrame) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QSettings ini(dir.filePath("settings.ini"), QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    HeatmapSettingsModel model(store, "main", {});
    EXPECT_FALSE(model.settings().smoothZoomOut);
    ASSERT_TRUE(model.apply({{"smoothZoomOut", true}}).isEmpty());
    ini.sync();
    QSettings reopened(dir.filePath("settings.ini"), QSettings::IniFormat);
    EXPECT_TRUE(HeatmapSettingsStore(reopened).load("main", {}).smoothZoomOut);
    gpu::HeatmapGpuLayer layer;
    auto service = std::make_unique<HeatmapDataService>([](QObject *) { return new FakeChunkTransport; });
    layer.setService(service.get());
    layer.setActive(true);
    auto directSettings = model.settings();
    directSettings.sensitivityReady = true;
    layer.setSettings(directSettings);
    layer.setSurface(100, 100, 1);
    layer.setView({kMinuteMs, 2 * kMinuteMs, 100, 110}, true);
    gpu::HeatmapTileNode::Frame frame;
    ASSERT_TRUE(layer.prepareFrame(frame, QRectF(0, 0, 100, 100), {kMinuteMs, 2 * kMinuteMs, 100, 110}));
    EXPECT_TRUE(frame.smoothZoomOut);
    ASSERT_TRUE(model.apply({{"smoothZoomOut", false}}).isEmpty());
    directSettings = model.settings();
    directSettings.sensitivityReady = true;
    layer.setSettings(directSettings);
    ASSERT_TRUE(layer.prepareFrame(frame, QRectF(0, 0, 100, 100), {kMinuteMs, 2 * kMinuteMs, 100, 110}));
    EXPECT_FALSE(frame.smoothZoomOut);
}

TEST_F(HeatmapPlumbing, PendingSymbolRangeDrawsTemporarilyUntilItsVisibleFit) {
    QTemporaryDir dir;
    QSettings ini(dir.filePath("settings.ini"), QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    HeatmapSettingsModel model(store, "main", {});
    gpu::HeatmapGpuLayer layer;
    auto service = std::make_unique<HeatmapDataService>([](QObject *) { return new FakeChunkTransport; });
    layer.setService(service.get());
    layer.setActive(true);
    layer.setSymbol("BTC-USD");
    model.selectSymbol("BTC-USD");
    layer.setSettings(model.settings());
    layer.setSurface(100, 100, 1);
    layer.setView({kMinuteMs, 2 * kMinuteMs, 100, 110}, true);
    gpu::HeatmapTileNode::Frame frame;
    ASSERT_TRUE(layer.prepareFrame(frame, QRectF(0, 0, 100, 100), {kMinuteMs, 2 * kMinuteMs, 100, 110}));
    EXPECT_FALSE(store.loadSensitivity("BTC-USD"));
    EXPECT_FALSE(model.settings().sensitivityReady);
    model.notePrice("BTC-USD", 100'000);
    layer.setSettings(model.settings());
    EXPECT_TRUE(layer.prepareFrame(frame, QRectF(0, 0, 100, 100), {kMinuteMs, 2 * kMinuteMs, 100, 110}));
    EXPECT_FALSE(store.loadSensitivity("BTC-USD"));
    model.noteVisibleLiquidity("BTC-USD", 0.01, 25);
    layer.setSettings(model.settings());
    ASSERT_TRUE(store.loadSensitivity("BTC-USD"));
    EXPECT_DOUBLE_EQ(store.loadSensitivity("BTC-USD")->min, 0.01);
    EXPECT_TRUE(layer.prepareFrame(frame, QRectF(0, 0, 100, 100), {kMinuteMs, 2 * kMinuteMs, 100, 110}));
    layer.setSymbol("ETH-USD");
    EXPECT_FALSE(layer.prepareFrame(frame, QRectF(0, 0, 100, 100), {kMinuteMs, 2 * kMinuteMs, 100, 110}));
    model.selectSymbol("ETH-USD");
    layer.setSettings(model.settings());
    EXPECT_TRUE(layer.prepareFrame(frame, QRectF(0, 0, 100, 100), {kMinuteMs, 2 * kMinuteMs, 100, 110}));
    EXPECT_FALSE(store.loadSensitivity("ETH-USD"));
    model.notePrice("ETH-USD", 3'000);
    layer.setSettings(model.settings());
    EXPECT_TRUE(layer.prepareFrame(frame, QRectF(0, 0, 100, 100), {kMinuteMs, 2 * kMinuteMs, 100, 110}));
    EXPECT_FALSE(store.loadSensitivity("ETH-USD"));
    model.noteVisibleLiquidity("ETH-USD", 0.1, 10);
    ASSERT_TRUE(store.loadSensitivity("ETH-USD"));
}

TEST_F(HeatmapPlumbing, AdvertisedGridFixesLayerScaleAndWindowAcrossPansAndLabels) {
    struct Probe {
        recording::SizeScale scale;
        gpu::DrawStyle style;
        LabelRequest labels;
    };
    auto probe = [&](const std::string &symbol, double recordingFloor, double sensitivityMax,
                     bool reversePans, double sensitivityMin = 0.05,
                     double recordingCodesPerOctave = 819) -> std::optional<Probe> {
        FakeChunkTransport *transport = nullptr;
        HeatmapDataService service([&](QObject *) { return transport = new FakeChunkTransport; });
        gpu::HeatmapGpuLayer layer;
        layer.setService(&service);
        layer.setActive(true);
        layer.setSymbol(symbol);
        HeatmapChartSettings settings;
        settings.sensitivityMin = sensitivityMin;
        settings.sensitivityMax = sensitivityMax;
        layer.setSettings(settings);
        layer.setSurface(640, 320, 1);
        auto a = availability();
        a.symbol = symbol;
        a.sources.front().latestGrid->sizeFloor = recordingFloor;
        a.sources.front().latestGrid->codesPerOctave = recordingCodesPerOctave;
        const double start = double(a.sources.front().levels.front().oldestMs);
        const gpu::ViewWindow first{start, start + 10 * kMinuteMs, 100, 102};
        const gpu::ViewWindow second{start + kHourMs, start + kHourMs + 10 * kMinuteMs, 100, 102};
        layer.setView(reversePans ? second : first, true);
        service.onData([&] { transport->goOnline(); transport->push(ChunkAvailability{a}); });
        drainGui(service);
        const auto snapshot = layer.controller()->latestSnapshot();
        if (!snapshot || !snapshot->recordingScaleKnown) return std::nullopt;
        EXPECT_EQ(snapshot->recordingScale.floor, recordingFloor);
        EXPECT_EQ(snapshot->symbol, symbol);
        for (const gpu::ViewWindow view : {reversePans ? second : first, reversePans ? first : second}) {
            layer.setView(view, true);
            drainGui(service);
            layer.chooseTickForView(view);
            QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
            gpu::HeatmapTileNode::Frame frame;
            if (!layer.prepareFrame(frame, QRectF(0, 0, 640, 320), view)) return std::nullopt;
            drainGui(service);
        }

        settings.manualTick = 100;
        layer.setSettings(settings, true);
        const gpu::ViewWindow final = reversePans ? first : second;
        layer.chooseTickForView(final);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        gpu::HeatmapTileNode::Frame frame;
        if (!layer.prepareFrame(frame, QRectF(0, 0, 640, 320), final)) return std::nullopt;
        const auto labels = layer.postedLabelRequest();
        return Probe{frame.outputScale, frame.style, labels};
    };
    const auto pepe = probe("PEPE-USD", 1.0, 5e11, false, 5e8);
    const auto pepePanned = probe("PEPE-USD", 1.0, 5e11, true, 5e8);
    const auto pepeManual = probe("PEPE-USD", 1.0, 2e11, false, 5e8);
    const auto btc = probe("BTC-USD", 1e-8, 50, false);
    const auto fixtureBtc = probe("BTC-USD", recording::SizeScale{}.floor, 1, false, 0.001);
    const auto narrowGridBtc = probe("BTC-USD", recording::SizeScale{}.floor, 1, false, 0.001, 500);
    ASSERT_TRUE(pepe && pepePanned && pepeManual && btc && fixtureBtc && narrowGridBtc);
    EXPECT_EQ(pepe->scale.floor, gpu::displaySizeScale(1.0).floor);
    EXPECT_DOUBLE_EQ(pepe->scale.floor, 1e-6 * 1024.0 * 1024.0 * 1024.0);
    EXPECT_EQ(pepe->scale.floor, pepePanned->scale.floor);
    EXPECT_FLOAT_EQ(pepe->style.codeFloor, pepePanned->style.codeFloor);
    EXPECT_FLOAT_EQ(pepe->style.codeRange, pepePanned->style.codeRange);
    EXPECT_EQ(btc->scale.floor, 1e-6);
    const auto btcWindow = gpu::codeWindow(0.05, 50, 1e-6, 819);
    EXPECT_FLOAT_EQ(btc->style.codeFloor, btcWindow.floor);
    EXPECT_FLOAT_EQ(btc->style.codeRange, btcWindow.range);
    EXPECT_EQ(fixtureBtc->scale.floor, recording::SizeScale{}.floor);
    EXPECT_EQ(fixtureBtc->labels.outputScale.floor, recording::SizeScale{}.floor);
    EXPECT_EQ(narrowGridBtc->scale.floor, recording::SizeScale{}.floor);
    const auto fixtureWindow = gpu::codeWindow(0.001, 1, 1e-6, 819);
    EXPECT_FLOAT_EQ(fixtureBtc->style.codeFloor, fixtureWindow.floor);
    EXPECT_FLOAT_EQ(fixtureBtc->style.codeRange, fixtureWindow.range);
    const auto fixtureMagnitude = [&](double size) {
        const auto code = recording::encodeSize(size, fixtureBtc->scale);
        return std::clamp((float(code) - fixtureBtc->style.codeFloor) / fixtureBtc->style.codeRange, 0.0f, 1.0f);
    };
    EXPECT_GT(fixtureMagnitude(0.01), 0.0f);
    EXPECT_GT(fixtureMagnitude(0.53), fixtureMagnitude(0.01));
    for (double high : {5e11, 2e11}) {
        const auto &result = high == 5e11 ? *pepe : *pepeManual;
        EXPECT_EQ(result.labels.outputScale.floor, result.scale.floor);
        EXPECT_EQ(result.labels.outputScale.codesPerOctave, result.scale.codesPerOctave);
        EXPECT_GT(result.labels.serial, 0u);
        const auto window = gpu::codeWindow(5e8, high,
                                            result.scale.floor, result.scale.codesPerOctave);
        EXPECT_FLOAT_EQ(result.style.codeFloor, window.floor);
        EXPECT_FLOAT_EQ(result.style.codeRange, window.range);
        float previous = -1;
        for (double size : {1e9, 1e10, 1e11}) {
            const auto cellCode = recording::encodeSize(size, result.scale);
            const auto labelCode = recording::encodeSize(size, result.labels.outputScale);
            EXPECT_EQ(cellCode, labelCode);
            const float code = float(cellCode);
            const float magnitude = std::clamp((code - result.style.codeFloor) / result.style.codeRange, 0.0f, 1.0f);
            EXPECT_GT(magnitude, previous);
            previous = magnitude;
        }
    }
}

// Tick brightness: the first known reference price of a symbol latches its reference
// tick into the frame's style; later prices (panning, a moving market) never move it,
// and a symbol switch forgets it until the new symbol's price arrives.
TEST_F(HeatmapPlumbing, ReferenceTickLatchesPerSymbolIntoTheDrawStyle) {
    FakeChunkTransport *transport = nullptr;
    HeatmapDataService service([&](QObject *) { return transport = new FakeChunkTransport; });
    gpu::HeatmapGpuLayer layer;
    layer.setService(&service);
    layer.setActive(true);
    layer.setSymbol("BTC-USD");
    const gpu::CodeWindow reference{layer.drawStyle().codeFloor, layer.drawStyle().codeRange};
    EXPECT_EQ(layer.drawStyle().tick.referenceTick, 0) << "no price yet: no correction";
    EXPECT_EQ(layer.drawStyle().windowAt(50).floor, reference.floor);
    layer.setReferencePrice(0);
    EXPECT_EQ(layer.referenceTick(), 0);
    layer.setReferencePrice(90'000);
    EXPECT_DOUBLE_EQ(layer.referenceTick(), 10);
    layer.setReferencePrice(140'000);
    layer.setReferencePrice(40'000); // a later price of another step ($5) is ignored
    EXPECT_DOUBLE_EQ(layer.referenceTick(), 10) << "latched";
    layer.setSurface(100, 100, 1);
    layer.setView({kMinuteMs, 2 * kMinuteMs, 100, 110}, true);
    gpu::HeatmapTileNode::Frame frame;
    ASSERT_TRUE(layer.prepareFrame(frame, QRectF(0, 0, 100, 100), {kMinuteMs, 2 * kMinuteMs, 100, 110}));
    EXPECT_EQ(frame.style.tick, (gpu::TickBrightness{10, gpu::tickBrightnessExponent(), layer.displayScale().codesPerOctave}));
    EXPECT_EQ(frame.style.codeFloor, reference.floor) << "the style keeps the reference window";
    EXPECT_FLOAT_EQ(frame.style.windowAt(100).floor - reference.floor,
                    float(gpu::tickBrightnessExponent() * std::log2(10.0) * layer.displayScale().codesPerOctave));
    layer.setSymbol("ETH-USD");
    EXPECT_EQ(layer.referenceTick(), 0) << "the new symbol has no reference until its price";
    layer.setReferencePrice(3'500);
    EXPECT_DOUBLE_EQ(layer.referenceTick(), 0.5);
    EXPECT_DOUBLE_EQ(layer.drawStyle().tick.referenceTick, 0.5);
}

TEST_F(HeatmapPlumbing, LateDisplayScaleAdoptionInvalidatesDefaultScaleLabels) {
    FakeChunkTransport *transport = nullptr;
    HeatmapDataService service([&](QObject *) { return transport = new FakeChunkTransport; });
    gpu::HeatmapGpuLayer layer;
    layer.setService(&service);
    layer.setActive(true);
    layer.setSymbol("PEPE-USD");
    layer.setSurface(640, 320, 1);
    HeatmapChartSettings settings;

    settings.manualTick = 100;
    layer.setSettings(settings, true);
    auto a = availability();
    a.symbol = "PEPE-USD";
    a.sources.front().latestGrid->sizeFloor = 0;
    a.sources.front().latestGrid->codesPerOctave = 819;
    const double start = double(a.sources.front().levels.front().oldestMs);
    const gpu::ViewWindow view{start, start + 10 * kMinuteMs, 100, 102};
    layer.setView(view, true);
    service.onData([&] { transport->goOnline(); transport->push(ChunkAvailability{a}); });
    drainGui(service);
    layer.chooseTickForView(view);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    gpu::HeatmapTileNode::Frame frame;
    ASSERT_TRUE(layer.prepareFrame(frame, QRectF(0, 0, 640, 320), view));
    ASSERT_GT(layer.postedLabelRequest().serial, 0u);
    const auto previousSerial = layer.postedLabelRequest().serial;
    EXPECT_EQ(frame.outputScale.floor, recording::SizeScale{}.floor);

    int frameRequests = 0;
    QObject::connect(&layer, &gpu::HeatmapGpuLayer::frameRequested, &layer, [&] { ++frameRequests; });
    a.sources.front().latestGrid->sizeFloor = 1.0;
    a.sources.front().levels.front().committedThroughMs += kMinuteMs;
    service.onData([&] { transport->push(ChunkAvailability{a}); });
    drainGui(service);
    layer.chooseTickForView(view);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    EXPECT_EQ(layer.displayScale().floor, 1e-6 * 1024.0 * 1024.0 * 1024.0);
    EXPECT_EQ(layer.postedLabelRequest().serial, 0u);
    EXPECT_EQ(layer.labelCounters().epoch, previousSerial + 1);
    EXPECT_GT(frameRequests, 0);
    ASSERT_TRUE(layer.prepareFrame(frame, QRectF(0, 0, 640, 320), view));
    EXPECT_GT(layer.postedLabelRequest().serial, previousSerial);
    EXPECT_EQ(layer.postedLabelRequest().outputScale.floor, frame.outputScale.floor);
}

TEST_F(HeatmapPlumbing, AttachBeforeConnectSeesConnectionAndAvailabilityWithNoCharts) {
    SentinelStreamClient client("127.0.0.1", "1", "");
    HeatmapDataService service([&](QObject *) { return new protocol::SentinelStreamClientTransport(client); });
    EXPECT_EQ(service.controllerCount(), 0);
    EXPECT_FALSE(service.connected());
    emit client.connected(); // exactly the signals delivered on a real connect/subscribe
    emit client.heatmapAvailabilityReceived(availability());
    drain(service);
    ASSERT_TRUE(service.connected());
    ASSERT_TRUE(service.availability("BTC-USD"));
    EXPECT_EQ(service.availability("BTC-USD")->sources.front().levels.front().levelMs, kMinuteMs);
    service.onData([&] { EXPECT_TRUE(service.fetcher()->availability("BTC-USD")); });
    emit client.disconnected();
    drain(service);
    EXPECT_FALSE(service.connected());
    EXPECT_FALSE(service.availability("BTC-USD"));
}
TEST_F(HeatmapPlumbing, LateAttachMissesConnectedSoOrderingIsNecessary) {
    SentinelStreamClient client("127.0.0.1", "1", "");
    emit client.connected();
    emit client.heatmapAvailabilityReceived(availability());
    HeatmapDataService service([&](QObject *) { return new protocol::SentinelStreamClientTransport(client); });
    drain(service);
    EXPECT_FALSE(service.connected());
    EXPECT_FALSE(service.availability("BTC-USD"));
}
TEST_F(HeatmapPlumbing, ViewBeforeAvailabilityReplansAndControllersShareBudgets) {
    FakeChunkTransport *transport = nullptr;
    HeatmapBudgets budgets{32ull << 20, 16ull << 20, 64ull << 20, 8ull << 20};
    HeatmapDataService service([&](QObject *) { return transport = new FakeChunkTransport; }, budgets);
    auto *first = service.createController(budgets.gpuPerChart);
    auto *second = service.createController(budgets.gpuPerChart);
    const auto a = availability();
    const auto start = a.sources.front().levels.front().oldestMs;
    service.onData([&] {
        // This models serverConfigUpdated/setTimeframe before availability.
        first->setView("BTC-USD", kMinuteMs, start, start + kHourMs);
        EXPECT_TRUE(transport->requests.empty());
        transport->goOnline();
        transport->push(ChunkAvailability{a});
    });
    drain(service);
    service.onData([&] {
        service.fetcher()->pump();
        EXPECT_FALSE(transport->requests.empty());
        EXPECT_EQ(service.cache()->maxBytes(), budgets.spanSources);
        EXPECT_EQ(service.cache()->cpuCeiling(), budgets.cpuCeiling);
    });
    service.refreshStats();
    EXPECT_EQ(service.stats().store.maxBytes, budgets.decodedChunks);
    EXPECT_GT(service.stats().fetcher.requests, 0);
    EXPECT_EQ(service.controllerCount(), 2);
    service.destroyController(first);
    service.destroyController(second);
    EXPECT_EQ(service.controllerCount(), 0);
}
TEST_F(HeatmapPlumbing, LabServerAndLocalConstructThroughTheSameService) {
    QTemporaryDir dir;
    lab::LabData::configure(dir.path().toStdString(), 0);
    lab::LabData::configureServer(lab::LabData::Server{"127.0.0.1", "1", ""});
    auto &server = lab::LabData::instance();
    EXPECT_NE(server.connection(), lab::LabData::Connection::Local);
    auto *controller = server.createController(8ull << 20);
    EXPECT_EQ(server.service().controllerCount(), 1);
    EXPECT_EQ(controller->thread(), server.service().thread());
    EXPECT_EQ(server.fetcher(), server.service().fetcher());
    server.destroyController(controller);
    const auto before = lab::LabData::lateConnectionCallbacksForTest();
    lab::LabData::queueConnectedOnShutdownForTest(true);
    lab::LabData::configureServer(std::nullopt);
    lab::LabData::queueConnectedOnShutdownForTest(false);
    EXPECT_EQ(lab::LabData::lateConnectionCallbacksForTest(), before);
    auto &local = lab::LabData::instance();
    EXPECT_EQ(local.connection(), lab::LabData::Connection::Local);
    EXPECT_EQ(&local.store(), &local.service().store());
    lab::LabData::configure({}, 0);
}
TEST_F(HeatmapPlumbing, SettingsRoundTripWorkspaceAndSharedTickMemory) {
    QTemporaryDir dir;
    QSettings ini(dir.filePath("test.ini"), QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    auto s = chartDefaults({});
    ASSERT_TRUE(applySettingsPatch(s, {{"manualTick", 250},
        {"crossfadeMs", 0}, {"showBandEdges", true},
        {"palettePreset", "Custom"}, {"bidGradient", QJsonArray{QJsonObject{{"position", 0}, {"color", "#112233"}}, QJsonObject{{"position", 1}, {"color", "#aabbccdd"}}}},
        {"sensitivityMin", 100}, {"sensitivityMax", 1000}, {"opacity", 0.6},
        {"gpuCapBytes", 64 * 1048576}, {"uploadBudgetBytes", 2 * 1048576}, {"prefetchTiles", 3},
        {"liveMinIntervalMs", 750}, {"showTelemetry", true}}).isEmpty());
    store.save("main", s);
    s.sensitivityMin = 0.05;
    s.sensitivityMax = 50;
    s.manualTick = HeatmapChartSettings{}.manualTick; // choice payload is not a layout setting
    store.saveLayout("work", "main", {});
    store.save("main", {});
    EXPECT_EQ(store.restoreLayout("work", "main", {}), s);
    EXPECT_TRUE(store.saveManualTick("BTC-USD", kMinuteMs, 100));
    EXPECT_TRUE(store.saveManualTick("BTC-USD", kHourMs, 2500));
    EXPECT_FALSE(store.saveManualTick("BTC-USD", kMinuteMs, 37));
    ini.sync();
    QSettings reread(dir.filePath("test.ini"), QSettings::IniFormat);
    HeatmapSettingsStore again(reread);
    EXPECT_EQ(again.load("main", {}), s);
    EXPECT_EQ(again.loadManualTicks().get("BTC-USD", kMinuteMs), 100);
    EXPECT_EQ(again.loadManualTicks().get("BTC-USD", kHourMs), 2500);
    EXPECT_TRUE(ini.contains("heatmap/manualTick/BTC-USD/60000"));
}
TEST_F(HeatmapPlumbing, RetiredSavedKeyPreservesChartAndWorkspaceSettings) {
    QTemporaryDir dir;
    QSettings ini(dir.filePath("test.ini"), QSettings::IniFormat);
    ini.setValue("heatmap/main/renderer", "gpu");
    ini.setValue("heatmap/main/tickMode", "manual");
    ini.setValue("heatmap/main/manualTick", 250);
    ini.setValue("heatmap/main/opacity", 0.6);
    ini.setValue("layouts/work/heatmap/main/renderer", "gpu");
    ini.setValue("layouts/work/heatmap/main/tickMode", "manual");
    ini.setValue("layouts/work/heatmap/main/manualTick", 500);
    ini.setValue("layouts/work/heatmap/main/opacity", 0.4);
    ini.sync();
    ASSERT_EQ(ini.status(), QSettings::NoError);

    QSettings reread(dir.filePath("test.ini"), QSettings::IniFormat);
    HeatmapSettingsStore store(reread);
    auto expected = chartDefaults({});

    expected.opacity = 0.6;
    EXPECT_EQ(store.load("main", {}), expected);
    expected.opacity = 0.4;
    EXPECT_EQ(store.restoreLayout("work", "main", {}), expected);
    EXPECT_EQ(store.load("main", {}), expected);
}
TEST_F(HeatmapPlumbing, LayerChoicesSurviveRestartSymbolsAndLayouts) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QJsonObject choices{{"flowFooter", true}, {"cvdStripPx", 140}, {"showTrades", true},
        {"showLadder", true}, {"showWallRadar", true}, {"showPriceLine", false}, {"crosshair", false},
        {"skipStockWeekends", false}, {"showStockSessions", false}, {"showVolumeBars", false}, {"extendHeatmap", true}};
    {
        QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
        HeatmapSettingsStore store(settings);
        HeatmapSettingsModel model(store, "main", {});
        model.saveLayout("before");
        ASSERT_TRUE(model.apply(choices).isEmpty());
        settings.sync();
    }
    QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
    HeatmapSettingsStore store(settings);
    HeatmapSettingsModel model(store, "main", {});
    const auto check = [&](const HeatmapChartSettings &value) {
        const auto json = settingsJson(value);
        for (auto it = choices.begin(); it != choices.end(); ++it)
            EXPECT_EQ(json[it.key()], it.value()) << it.key().toStdString();
    };
    check(model.settings());
    model.selectSymbol("BTC-USD");
    model.selectSymbol("ETH-USD");
    check(model.settings());
    model.restoreLayout("before");
    check(model.settings());
    check(store.load("main", {}));
    model.restoreLayout("_last_session");
    check(model.settings());
    // A process-only switch stays live across layouts without becoming persisted.
    ASSERT_TRUE(model.apply({{"flowFooter", false}}, false).isEmpty());
    model.restoreLayout("before");
    EXPECT_FALSE(model.settings().flowFooter);
    EXPECT_TRUE(store.load("main", {}).flowFooter);
}
TEST_F(HeatmapPlumbing, IndicatorOrderRsiHeightAndFooterModeSurviveRestartAndLayoutRestore) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath("chart.ini");
    {
        QSettings ini(path, QSettings::IniFormat);
        HeatmapSettingsStore store(ini);
        HeatmapSettingsModel model(store, "main", {});
        ASSERT_TRUE(model.apply({{"paneOrder", "rsi,volume,cvd"}, {"rsiStripPx", 86},
                                 {"footerMode", "adaptive"}}).isEmpty());
        ASSERT_TRUE(model.apply({{"rsiStripPx", 24}, {"footerMode", "exact"}}, false).isEmpty());
        model.saveLayout("study");
        ASSERT_TRUE(model.apply({{"paneOrder", "cvd,rsi,volume"}, {"rsiStripPx", 120},
                                 {"footerMode", "exact"}}).isEmpty());
        model.restoreLayout("study");
        ini.sync();
    }
    QSettings ini(path, QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    HeatmapSettingsModel model(store, "main", {});
    const auto saved = settingsJson(model.settings());
    EXPECT_EQ(saved["rsiStripPx"], 86);
    EXPECT_EQ(saved["paneOrder"], "rsi,volume,cvd");
    EXPECT_EQ(saved["footerMode"], "adaptive");
    EXPECT_FALSE(model.apply({{"paneOrder", "rsi,rsi,volume"}}).isEmpty());
    EXPECT_FALSE(model.apply({{"footerMode", "off"}}).isEmpty());
    ASSERT_TRUE(model.apply({{"rsiStripPx", 0}}).isEmpty());
    model.restoreLayout("study");
    EXPECT_EQ(settingsJson(model.settings())["rsiStripPx"], 0);
    EXPECT_EQ(settingsJson(store.load("main", {}))["rsiStripPx"], 0);
    ini.setValue("heatmap/main/paneOrder", "volume,foo,rsi");
    ini.setValue("heatmap/main/footerMode", "mangled");
    const auto repaired = settingsJson(store.load("main", {}));
    EXPECT_EQ(repaired["paneOrder"], "volume,cvd,rsi");
    EXPECT_EQ(repaired["footerMode"], "exact");
}
TEST_F(HeatmapPlumbing, HiddenIndicatorHeightsRememberOnlyTheLastCommittedSize) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath("chart.ini");
    {
        QSettings ini(path, QSettings::IniFormat);
        HeatmapSettingsStore store(ini);
        HeatmapSettingsModel model(store, "main", {});
        ASSERT_TRUE(model.apply({{"cvdStripPx", 166}, {"rsiStripPx", 104}}).isEmpty());
        ASSERT_TRUE(model.apply({{"cvdStripPx", 78}, {"rsiStripPx", 99}}, false).isEmpty());
        ASSERT_TRUE(model.apply({{"cvdStripPx", 0}, {"rsiStripPx", 0}}).isEmpty());
        ASSERT_TRUE(model.apply({{"footerMode", "adaptive"}}).isEmpty());
        ini.sync();
    }
    QSettings ini(path, QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    const auto hidden = store.hiddenPaneHeights("main");
    EXPECT_EQ(hidden.cvd, 166);
    EXPECT_EQ(hidden.rsi, 104);
    EXPECT_EQ(store.hiddenPaneHeights("other").cvd, 0);
    ini.setValue("heatmap/main/hidden/cvdStripPx", "401");
    ini.setValue("heatmap/main/hidden/rsiStripPx", "171.8");
    EXPECT_EQ(store.hiddenPaneHeights("main").cvd, 0);
    EXPECT_EQ(store.hiddenPaneHeights("main").rsi, 0);
}
TEST_F(HeatmapPlumbing, ManualAxesNeverCrossAMarketIntervalChartOrPaneBoundary) {
    using Axis = HeatmapSettingsStore::PaneAxis;
    using Key = HeatmapSettingsStore::ScaleKey;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath("chart.ini");
    const Key key{"main", "BTC/USD", 1000, Axis::Volume};
    const chart::PaneValueRange zoom{0, .8202710991793};
    {
        QSettings ini(path, QSettings::IniFormat);
        HeatmapSettingsStore store(ini);
        store.savePaneScale(key, zoom);
        store.savePaneScale({"main", "BTC/USD", 1000, Axis::Rsi}, {20, 86});
        store.savePaneScale({"main", "BTC/USD", 0, Axis::Volume}, zoom);
        ini.sync();
    }
    QSettings ini(path, QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    EXPECT_EQ(store.loadPaneScale(key), zoom);
    EXPECT_EQ(store.loadPaneScale({"main", "BTC/USD", 1000, Axis::Rsi}).max, 86);
    EXPECT_FALSE(store.loadPaneScale({"main", "BTC%2FUSD", 1000, Axis::Volume}).valid());
    EXPECT_FALSE(store.loadPaneScale({"main", "BTC/USD", 0, Axis::Volume}).valid());
    EXPECT_FALSE(store.loadPaneScale({"main", "BTC/USD", 60000, Axis::Volume}).valid());
    EXPECT_FALSE(store.loadPaneScale({"other", "BTC/USD", 1000, Axis::Volume}).valid());
    store.savePaneScale(key, {});
    EXPECT_FALSE(store.loadPaneScale(key).valid());
    for (const auto *bad : {"0/inf", "0/nan", "0/0", "1/0", "-/-", "0/1/2", "/1"}) {
        ini.setValue("heatmap/main/paneScale/BTC%2FUSD/1000/volume", bad);
        EXPECT_FALSE(store.loadPaneScale(key).valid()) << bad;
    }
}
TEST_F(HeatmapPlumbing, VolumeLayoutRestoresPlacementAndHeightWithoutEnablingHiddenBars) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath("chart.ini");
    {
        QSettings ini(path, QSettings::IniFormat);
        ini.setValue("heatmap/main/volumeBandPercent", "31");
        ini.setValue("heatmap/main/volumeUpColor", "#abcd12");
        HeatmapSettingsStore store(ini);
        HeatmapSettingsModel model(store, "main", {});
        const auto old = settingsJson(model.settings());
        EXPECT_EQ(old["volumePlacement"], "overlay");
        EXPECT_EQ(old["volumePanePx"], 64);
        ASSERT_TRUE(store.saveTimeframe("main", 60000));
        ASSERT_TRUE(store.saveManualTick("BTC-USD", 60000, 250));
        ASSERT_TRUE(model.apply({{"volumePlacement", "pane"}, {"volumePanePx", 127}}).isEmpty());
        model.saveLayout("study");
        ASSERT_TRUE(model.apply({{"volumePlacement", "overlay"}, {"volumePanePx", 240},
                                 {"showVolumeBars", false}, {"volumeBandPercent", 22}}).isEmpty());
        model.restoreLayout("study");
        EXPECT_FALSE(model.settings().showVolumeBars);
        ASSERT_TRUE(model.apply({{"showVolumeBars", true}}, false).isEmpty());
        model.restoreLayout("study");
        EXPECT_TRUE(model.settings().showVolumeBars);
        model.selectSymbol("EQ:ABC");
        model.selectSymbol("BTC-USD");
        EXPECT_EQ(settingsJson(model.settings())["volumePanePx"], 127);
        ini.sync();
    }
    QSettings ini(path, QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    const auto saved = settingsJson(store.load("main", {}));
    EXPECT_EQ(saved["volumePlacement"], "pane");
    EXPECT_EQ(saved["volumePanePx"], 127);
    EXPECT_EQ(saved["volumeBandPercent"], 31);
    EXPECT_EQ(saved["volumeUpColor"], "#abcd12");
    EXPECT_EQ(saved["showVolumeBars"], false);
    EXPECT_EQ(store.loadTimeframe("main"), 60000);
    EXPECT_EQ(store.loadManualTicks().get("BTC-USD", 60000), 250);
    EXPECT_EQ(settingsJson(store.load("other", {}))["volumePlacement"], "overlay");
    ini.setValue("heatmap/main/volumePlacement", "detached");
    ini.setValue("heatmap/main/volumePanePx", "huge");
    const auto repaired = settingsJson(store.load("main", {}));
    EXPECT_EQ(repaired["volumePlacement"], "overlay");
    EXPECT_EQ(repaired["volumePanePx"], 64);
    EXPECT_EQ(repaired["volumeBandPercent"], 31);
    EXPECT_EQ(repaired["showVolumeBars"], false);
}
TEST_F(HeatmapPlumbing, CvdLayoutsRestoreHeightWithoutChangingEnabledState) {
    for (int layoutHeight : {0, 220}) {
        for (int currentHeight : {0, 140}) {
            QTemporaryDir dir;
            ASSERT_TRUE(dir.isValid());
            QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
            HeatmapSettingsStore store(settings);
            HeatmapSettingsModel model(store, "main", {});
            ASSERT_TRUE(model.apply({{"cvdStripPx", layoutHeight}}).isEmpty());
            model.saveLayout("workspace");
            ASSERT_TRUE(model.apply({{"cvdStripPx", currentHeight}}).isEmpty());
            model.restoreLayout("workspace");
            const int expected = currentHeight == 0 ? 0 : layoutHeight == 0 ? currentHeight : layoutHeight;
            EXPECT_EQ(model.settings().cvdStripPx, expected);
            EXPECT_EQ(store.load("main", {}).cvdStripPx, expected);
            model.restoreLayout("_last_session");
            EXPECT_EQ(model.settings().cvdStripPx, expected);
            // A process-only switch gets the layout height when on, while the
            // saved setting keeps its own on/off state.
            const int runtimeHeight = currentHeight == 0 ? 140 : 0;
            ASSERT_TRUE(model.apply({{"cvdStripPx", runtimeHeight}}, false).isEmpty());
            model.restoreLayout("workspace");
            const int runtimeExpected = runtimeHeight == 0 ? 0 : layoutHeight == 0 ? runtimeHeight : layoutHeight;
            EXPECT_EQ(model.settings().cvdStripPx, runtimeExpected);
            EXPECT_EQ(store.load("main", {}).cvdStripPx, expected);
        }
    }
}
TEST_F(HeatmapPlumbing, DefaultsComeFromYamlAndEveryNumericFieldClamps) {
    QTemporaryDir dir;
    QFile yaml(dir.filePath("client.yaml"));
    ASSERT_TRUE(yaml.open(QIODevice::WriteOnly));
    yaml.write("heatmap:\n  tick_mode: manual\n  manual_tick: 250\n  min_row_px: 4\n  hysteresis: 0.6\n  crossfade_ms: 350\n  show_band_edges: true\n  palette_preset: Fire\n  bid_gradient: [{position: 0, color: \"#123456\"}, {position: 1, color: \"#abcdef\"}]\n  opacity: 0.7\n  sensitivity_min: 1\n  sensitivity_max: 100\n  gpu_cap_bytes: 67108864\n  upload_budget_bytes: 2097152\n  prefetch_tiles: 3\n  live_min_interval_ms: 800\n  show_telemetry: true\n  decoded_chunk_bytes: 33554432\n  span_source_bytes: 16777216\n  cpu_ceiling_bytes: 67108864\n");
    yaml.close();
    ClientConfig config;
    ASSERT_TRUE(ConfigLoader::loadClientConfig(yaml.fileName().toStdString(), &config));
    QSettings ini(dir.filePath("test.ini"), QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    auto s = store.load("main", config.heatmap);
    EXPECT_EQ(s.manualTick, HeatmapChartSettings{}.manualTick) << "manual_tick no longer supplies a chart default";
    EXPECT_EQ(s.crossfadeMs, 350);
    EXPECT_TRUE(s.showBandEdges); EXPECT_EQ(s.palettePreset, "Fire"); EXPECT_EQ(s.opacity, 0.7);
    EXPECT_EQ(s.sensitivityMin, 1); EXPECT_EQ(s.sensitivityMax, 100); EXPECT_EQ(s.gpuCapBytes, 64ull << 20);
    EXPECT_EQ(s.uploadBudgetBytes, 2ull << 20); EXPECT_EQ(s.prefetchTiles, 3); EXPECT_EQ(s.liveMinIntervalMs, 800);
    EXPECT_TRUE(s.showTelemetry); EXPECT_EQ(store.loadBudgets(config.heatmap).cpuCeiling, 64ull << 20);
    EXPECT_EQ(s.bidGradient.front().color, "#123456"); EXPECT_EQ(s.bidGradient.back().color, "#abcdef");
    ASSERT_TRUE(applySettingsPatch(s, {{"manualTick", 37},
        {"crossfadeMs", -10}, {"sensitivityMin", -5}, {"sensitivityMax", -6}, {"opacity", 2},
        {"gpuCapBytes", -1}, {"uploadBudgetBytes", 999999999}, {"prefetchTiles", 99}, {"liveMinIntervalMs", 0}}).isEmpty());
    EXPECT_EQ(s.manualTick, 50);
    EXPECT_EQ(s.crossfadeMs, 0); EXPECT_EQ(s.sensitivityMin, 1e-9); EXPECT_GT(s.sensitivityMax, s.sensitivityMin);
    EXPECT_EQ(s.opacity, 1); EXPECT_EQ(s.gpuCapBytes, 1ull << 20); EXPECT_EQ(s.uploadBudgetBytes, s.gpuCapBytes);
    EXPECT_EQ(s.prefetchTiles, 16); EXPECT_EQ(s.liveMinIntervalMs, 100);
    const auto before = s;
    EXPECT_FALSE(applySettingsPatch(s, {{"opacity", "wrong"}, {"crossfadeMs", 100}}).isEmpty()); // atomic: crossfadeMs stays
    EXPECT_EQ(s, before);
    s.opacity = std::numeric_limits<double>::quiet_NaN();
    clampSettings(s);
    EXPECT_EQ(s.opacity, 1);
    ini.setValue("heatmap/main/opacity", "bad");
    ini.setValue("heatmap/main/minRowPx", 6);
    EXPECT_EQ(store.load("main", config.heatmap).opacity, 0.7);
    ini.setValue("heatmap/budgets/cpuCeiling", 1);
    EXPECT_TRUE(store.loadBudgets(config.heatmap).valid());
}
TEST_F(HeatmapPlumbing, CandleAndVolumeYamlDefaultsClampBeforeRendering) {
    QTemporaryDir dir;
    QFile yaml(dir.filePath("client.yaml"));
    ASSERT_TRUE(yaml.open(QIODevice::WriteOnly));
    yaml.write("heatmap:\n  candle_body_fraction: 2.0\n  candle_max_body_px: 999\n  show_volume_bars: false\n  volume_band_percent: 99\n  volume_opacity: -1\n"
               "  volume_up_color: \"#112233\"\n  volume_down_color: broken\n  volume_custom_width: true\n"
               "  volume_body_fraction: 0.1\n  volume_max_body_px: 150\n"
               "  volume_placement: pane\n  volume_pane_px: 500\n");
    yaml.close();
    ClientConfig config;
    ASSERT_TRUE(ConfigLoader::loadClientConfig(yaml.fileName().toStdString(), &config));
    QSettings ini(dir.filePath("test.ini"), QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    const auto settings = store.load("main", config.heatmap);
    EXPECT_DOUBLE_EQ(settings.candleBodyFraction, 1.0);
    EXPECT_EQ(settings.candleMaxBodyPx, 120);
    EXPECT_FALSE(settings.showVolumeBars);
    EXPECT_DOUBLE_EQ(settings.volumeBandPercent, 40);
    const auto values = settingsJson(settings);
    EXPECT_EQ(values["volumePlacement"], "pane");
    EXPECT_EQ(values["volumePanePx"], 400);
    EXPECT_EQ(values["volumeUpColor"].toString(), "#112233");
    EXPECT_EQ(values["volumeDownColor"].toString(), "auto");
    EXPECT_TRUE(values["volumeCustomWidth"].toBool());
    EXPECT_DOUBLE_EQ(values["volumeBodyFraction"].toDouble(), 0.3);
    EXPECT_EQ(values["volumeMaxBodyPx"].toInt(), 120);
    EXPECT_DOUBLE_EQ(settings.volumeOpacity, 0.1);
}

TEST_F(HeatmapPlumbing, TopLevelServerIsIgnoredWithPathWarning) {
    QTemporaryDir dir;
    QFile yaml(dir.filePath("client.yaml"));
    ASSERT_TRUE(yaml.open(QIODevice::WriteOnly));
    yaml.write("server:\n  host: wrong-host\n  port: 9999\n");
    yaml.close();
    ClientConfig config;
    const ClientConfig defaults;
    testing::internal::CaptureStderr();
    const bool loaded = ConfigLoader::loadClientConfig(yaml.fileName().toStdString(), &config);
    const std::string log = testing::internal::GetCapturedStderr();
    ASSERT_TRUE(loaded);
    EXPECT_NE(log.find("key=server; use client.server"), std::string::npos);
    EXPECT_EQ(config.server.host, defaults.server.host);
    EXPECT_EQ(config.server.port, defaults.server.port);
}
TEST_F(HeatmapPlumbing, LastSessionNeverOverwritesLiveSettingsOrSnapshotsOverrides) {
    QTemporaryDir dir;
    QSettings ini(dir.filePath("test.ini"), QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    auto current = chartDefaults({});
    store.save("main", current);
    store.saveLayout("work", "main", {});
    // A workspace snapshot predating a live POST and a crash.
    ini.setValue("layouts/_last_session/heatmap/main/opacity", 0.1);
    ASSERT_TRUE(store.applyChartPatch("main", current, {{"opacity", 0.7}}, true, {}, "BTC-USD", kMinuteMs).isEmpty());
    current = store.load("main", {}); // fresh process after an unclean shutdown
    store.restoreLayoutInto("_last_session", "main", current, {});
    EXPECT_EQ(current.opacity, 0.7);
    EXPECT_EQ(store.load("main", {}).opacity, 0.7);
    EXPECT_EQ(store.restoreLayout("_last_session", "main", {}).opacity, 0.7);
    const auto keys = ini.allKeys();
    store.saveLayout("_last_session", "main", {});
    EXPECT_EQ(ini.allKeys(), keys);
    EXPECT_EQ(ini.value("layouts/_last_session/heatmap/main/opacity").toDouble(), 0.1);
    store.restoreLayoutInto("work", "main", current, {});
    EXPECT_EQ(current.opacity, 1); // explicit named workspace still restores
    EXPECT_EQ(store.load("main", {}).opacity, 1);
}
TEST_F(HeatmapPlumbing, UnrelatedSettingsPreserveTheRememberedSymbolTick) {
    QTemporaryDir dir;
    QSettings ini(dir.filePath("test.ini"), QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    ASSERT_TRUE(store.saveManualTick("BTC-USD", kMinuteMs, 2500));
    auto current = store.load("main", {});
    ASSERT_TRUE(store.applyChartPatch("main", current, {{"opacity", 0.5}}, true, {}, "BTC-USD", kMinuteMs).isEmpty());
    EXPECT_EQ(store.loadManualTicks().get("BTC-USD", kMinuteMs), 2500);
    ASSERT_TRUE(store.applyChartPatch("main", current, {{"manualTick", 5000}}, true, {}, "BTC-USD", kMinuteMs).isEmpty());
    EXPECT_EQ(store.loadManualTicks().get("BTC-USD", kMinuteMs), 5000);
    ASSERT_TRUE(store.applyChartPatch("main", current, {{"manualTick", 250}}, false, {}, "BTC-USD", kMinuteMs).isEmpty());
    EXPECT_EQ(current.manualTick, 250);
    EXPECT_EQ(store.loadManualTicks().get("BTC-USD", kMinuteMs), 5000);
}

TEST_F(HeatmapPlumbing, ManualTickPersistsOnlyInSymbolTimeframeMemory) {
    QTemporaryDir dir;
    QSettings ini(dir.filePath("test.ini"), QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    auto settings = chartDefaults({});
    ASSERT_TRUE(store.applyChartPatch("main", settings, {{"manualTick", 500}, {"opacity", 0.7}},
                                      true, {}, "BTC-USD", kMinuteMs).isEmpty());
    store.saveLayout("work", "main", {});
    EXPECT_FALSE(ini.contains("heatmap/main/manualTick"));
    EXPECT_FALSE(ini.contains("layouts/work/heatmap/main/manualTick"));
    EXPECT_EQ(store.loadManualTicks().get("BTC-USD", kMinuteMs), 500);
    ini.setValue("heatmap/main/manualTick", 2500);
    ini.setValue("layouts/work/heatmap/main/manualTick", 5000);
    EXPECT_EQ(store.load("main", {}).manualTick, chartDefaults({}).manualTick) << "old chart key is ignored";
    EXPECT_EQ(store.restoreLayout("work", "main", {}).manualTick, chartDefaults({}).manualTick);
    EXPECT_EQ(store.loadManualTicks().get("BTC-USD", kMinuteMs), 500);
    EXPECT_EQ(store.load("main", {}).opacity, 0.7);
}

TEST_F(HeatmapPlumbing, RetiredAutoTickKeysAreIgnoredAndNeverWritten) {
    QTemporaryDir dir;
    const QString path = dir.filePath("ticks.ini");
    {
        QSettings ini(path, QSettings::IniFormat);
        HeatmapSettingsStore store(ini);
        store.save("fresh", {});
        store.saveLayout("fresh-workspace", "fresh", {});
        for (const QString &key : ini.allKeys()) {
            const auto field = key.section('/', -1);
            EXPECT_NE(field, "tickMode");
            EXPECT_NE(field, "minRowPx");
            EXPECT_NE(field, "hysteresis");
        }
        for (const auto &prefix : {QString("heatmap/main/"), QString("layouts/work/heatmap/main/")}) {
            ini.setValue(prefix + "tickMode", "auto");
            ini.setValue(prefix + "minRowPx", "not a number");
            ini.setValue(prefix + "hysteresis", 0.9);
            ini.setValue(prefix + "manualTick", 500);
            ini.setValue(prefix + "opacity", 0.6);
        }
        ini.sync();
        ASSERT_EQ(ini.status(), QSettings::NoError);
    }
    QSettings ini(path, QSettings::IniFormat);
    HeatmapSettingsStore store(ini);
    auto expected = chartDefaults({});
    expected.opacity = 0.6;
    EXPECT_EQ(store.load("main", {}), expected);
    EXPECT_EQ(store.restoreLayout("work", "main", {}), expected);
    EXPECT_EQ(ini.status(), QSettings::NoError);
    for (const char *key : {"tickMode", "minRowPx", "hysteresis"})
        EXPECT_FALSE(settingsJson(store.load("main", {})).contains(key)) << key;
}
TEST_F(HeatmapPlumbing, LabBudgetsAreInjectedAndCacheClearsDoNotReadConfiguration) {
    QTemporaryDir dir;
    ASSERT_TRUE(QDir(dir.path()).mkpath("config"));
    QFile yaml(dir.filePath("config/client_config.yaml"));
    ASSERT_TRUE(yaml.open(QIODevice::WriteOnly));
    yaml.write("heatmap:\n  decoded_chunk_bytes: 8388608\n  span_source_bytes: 8388608\n");
    yaml.close();
    struct Cleanup {
        QString cwd = QDir::currentPath();
        ~Cleanup() { lab::LabData::configure({}, 0); QDir::setCurrent(cwd); }
    } cleanup;
    ASSERT_TRUE(QDir::setCurrent(dir.path()));
    const auto loaded = ConfigLoader::getLoadedFiles();
    lab::LabData::configure(dir.path().toStdString(), 0);
    lab::LabData::instance().refreshStats();
    EXPECT_EQ(lab::LabData::instance().stats().store.maxBytes, HeatmapBudgets{}.decodedChunks);
    const HeatmapBudgets budgets{32ull << 20, 16ull << 20, 64ull << 20, 8ull << 20};
    lab::LabData::configure(dir.path().toStdString(), 0, budgets);
    for (int i = 0; i < 3; ++i) {
        auto &data = lab::LabData::instance();
        data.refreshStats();
        EXPECT_EQ(data.stats().store.maxBytes, budgets.decodedChunks);
        data.service().onData([&] { EXPECT_EQ(data.cache()->maxBytes(), budgets.spanSources); });
        data.clearCaches();
    }
    EXPECT_EQ(ConfigLoader::getLoadedFiles(), loaded);
}
TEST_F(HeatmapPlumbing, FactoryFailuresCleanUpOnTheWorkerAndJoinBeforeRethrowing) {
    for (const int failure : {0, 1, 2}) { // factory throw, null return, start throw
        QPointer<QObject> owned;
        QPointer<QThread> thread;
        bool deletedOnWorker = false;
        const auto construct = [&] {
            HeatmapDataService service([&](QObject *context) -> ChunkTransport * {
                thread = QThread::currentThread();
                owned = new QObject(context);
                QObject::connect(owned, &QObject::destroyed, context, [&] {
                    deletedOnWorker = QThread::currentThread() == thread.data();
                });
                if (failure == 0) throw std::runtime_error("factory failed");
                if (failure == 1) return nullptr;
                return new FakeChunkTransport;
            }, {}, [=](ChunkTransport &) { if (failure == 2) throw std::runtime_error("start failed"); });
        };
        EXPECT_THROW(construct(), std::runtime_error);
        EXPECT_TRUE(owned.isNull());
        EXPECT_TRUE(thread.isNull()); // QThread destruction would abort if still running
        EXPECT_TRUE(deletedOnWorker);
    }
}
// a malformed gradient in YAML (non-numeric position, a map
// color, a non-map stop) keeps the default gradient; the rest of the file loads.
TEST_F(HeatmapPlumbing, MalformedGradientStopsKeepTheDefaultAndTheRestLoads) {
    QTemporaryDir dir;
    QFile yaml(dir.filePath("client.yaml"));
    ASSERT_TRUE(yaml.open(QIODevice::WriteOnly));
    yaml.write("heatmap:\n  palette_preset: Custom\n"
               "  bid_gradient: [{position: abc, color: \"#123456\"}, {position: 1, color: \"#abcdef\"}]\n"
               "  ask_gradient: [{position: 0, color: {r: 1}}, 7]\n"
               "  opacity: 0.5\n");
    yaml.close();
    ClientConfig config;
    ASSERT_TRUE(ConfigLoader::loadClientConfig(yaml.fileName().toStdString(), &config));
    const ClientHeatmapConfig defaults;
    EXPECT_EQ(config.heatmap.bidGradient, defaults.bidGradient);
    EXPECT_EQ(config.heatmap.askGradient, defaults.askGradient);
    EXPECT_EQ(config.heatmap.palettePreset, "Custom");
    EXPECT_EQ(config.heatmap.opacity, 0.5) << "later keys still load";
}
} // namespace
