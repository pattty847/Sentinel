#include "chart/shell/ChartLookSettings.hpp"
#include "chart/layers/ChartLayers.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "chart/shell/CandleBufferSource.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "heatmap/HeatmapChartSettings.hpp"
#include "chart/shell/TpoStyleStore.hpp"
#include "mainwindow/MainChartPreferences.hpp"
#include "HostSettingsGuard.hpp"
#include "models/ChartTimeframes.hpp"
#include <QCoreApplication>
#include <QEvent>
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <QSignalSpy>
#include <string>
#include <vector>

namespace {
template<class T>
concept HasNotifyHook = requires(T& settings) { settings.notify; };

TEST(ChartLookSettings, UsesGroupSignalsWithoutTestOnlyNotifyHook) {
    EXPECT_FALSE(HasNotifyHook<chart::ChartLookSettings>);
}

struct Ports final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    bool attached() const override { return false; }
    chart::SurfaceFacts surface() const override { return {}; }
    double drawnTick() const override { return 0; }
    double priceScale() const override { return 0; }

    bool priceScaleCurrent() const override { return false; }
    chart::SpanLimits limits() const override { return {}; }
    int64_t liveAnchorMs() const override { return 0; }
    int64_t liveOpenEndMs() const override { return 0; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override { return 0; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 0; }

    void setView(const heatmap::gpu::ViewWindow&, bool) override {}
};

TEST(MainChartPreferences, SavedSelectionSurvivesRestartServerDefaultsAndSymbolSwitch) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    Ports ports;
    chart::PublishedFrame published;
    {
        QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
        heatmap::HeatmapSettingsStore store(settings);
        chart::ChartViewController view(ports, ports, ports, published);
        ASSERT_TRUE(mainchart::selectTimeframe(store, view, 300000));
        settings.sync();
    }
    QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
    heatmap::HeatmapSettingsStore store(settings);
    chart::ChartViewController view(ports, ports, ports, published);
    chart::ChartLayers layers;
    chart::ChartLookSettings look(layers);
    mainchart::restoreTimeframe(store, view, look);
    EXPECT_EQ(view.session().timeframeMs, 300000);
    ServerConfig server;
    server.chart.defaultTimeframeMs = 60000;
    server.chart.servedTimeframesMs = {100, 1000, 60000, 300000, 900000};
    look.applyServerConfig(server, view);
    EXPECT_EQ(view.session().timeframeMs, 300000);
    view.session().setSymbol("ETH-USD");
    view.symbolSwitched();
    server.chart.defaultTimeframeMs = 900000;
    look.applyServerConfig(server, view);
    EXPECT_EQ(view.session().timeframeMs, 300000);
    EXPECT_EQ(store.loadTimeframe("main"), 300000);
}

TEST(MainChartPreferences, FirstRunAndInvalidValuesUseServerUntilAnExplicitPick) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
    heatmap::HeatmapSettingsStore store(settings);
    Ports ports;
    chart::PublishedFrame published;
    chart::ChartLayers layers;
    chart::ChartLookSettings look(layers);
    for (const QString &value : {QString{}, QString("0"), QString("-100"), QString("garbage"),
                                 QString("1.5"), QString("2147483648")}) {
        settings.remove("heatmap/main/timeframeMs");
        if (!value.isEmpty()) settings.setValue("heatmap/main/timeframeMs", value);
        chart::ChartViewController view(ports, ports, ports, published);
        mainchart::restoreTimeframe(store, view, look);
        EXPECT_FALSE(view.session().timeframeRemembered);
        ServerConfig server;
        server.chart.servedTimeframesMs = {100, 1000, 60000, 300000, 900000};
        server.chart.defaultTimeframeMs = 60000;
        look.applyServerConfig(server, view);
        EXPECT_EQ(view.session().timeframeMs, 60000);
        EXPECT_FALSE(store.loadTimeframe("main"));
        server.chart.defaultTimeframeMs = 0;
        server.chart.timeframesMs = {900000};
        look.applyServerConfig(server, view);
        EXPECT_EQ(view.session().timeframeMs, 900000);
        server.chart.defaultTimeframeMs = 60000;
        look.applyServerConfig(server, view);
        // Selecting the already active default must still save and protect it.
        ASSERT_TRUE(mainchart::selectTimeframe(store, view, 60000));
        EXPECT_FALSE(mainchart::selectTimeframe(store, view, 0));
        server.chart.defaultTimeframeMs = 300000;
        look.applyServerConfig(server, view);
        EXPECT_EQ(view.session().timeframeMs, 60000);
    }
}

TEST(MainChartPreferences, UnsupportedStoredTimeframesUseServerDefault) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
    heatmap::HeatmapSettingsStore store(settings);
    Ports ports;
    chart::PublishedFrame published;
    chart::ChartLayers layers;
    chart::ChartLookSettings look(layers);
    ServerConfig server;
    server.chart.defaultTimeframeMs = 60000;
    server.chart.servedTimeframesMs = {60000};
    for (int ms : {1, 1501, 2147483647}) {
        settings.setValue("heatmap/main/timeframeMs", ms);
        EXPECT_FALSE(store.loadTimeframe("main"));
        chart::ChartViewController view(ports, ports, ports, published);
        mainchart::restoreTimeframe(store, view, look);
        EXPECT_FALSE(view.session().timeframeRemembered);
        look.applyServerConfig(server, view);
        EXPECT_EQ(view.session().timeframeMs, 60000);
    }
    for (auto ms : chartheader::kTimeframesMs) {
        settings.setValue("heatmap/main/timeframeMs", qlonglong(ms));
        EXPECT_EQ(store.loadTimeframe("main"), ms);
    }
}

TEST(MainChartPreferences, UnservedSavedTimeframeIsForgottenAndUsesServerDefault) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    {
        QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
        heatmap::HeatmapSettingsStore store(settings);
        ASSERT_TRUE(store.saveTimeframe("main", 100));
        settings.sync();
    }
    QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
    heatmap::HeatmapSettingsStore store(settings);
    Ports ports;
    chart::PublishedFrame published;
    chart::ChartViewController view(ports, ports, ports, published);
    chart::ChartLayers layers;
    chart::ChartLookSettings look(layers);
    mainchart::restoreTimeframe(store, view, look);
    ServerConfig server;
    server.chart.defaultTimeframeMs = 60000;
    server.chart.servedTimeframesMs = {100, 60000};
    look.applyServerConfig(server, view);
    EXPECT_EQ(view.session().timeframeMs, 100);
    server.chart.servedTimeframesMs = {60000};
    look.applyServerConfig(server, view);
    EXPECT_EQ(view.session().timeframeMs, 60000);
    EXPECT_FALSE(view.session().timeframeRemembered);
    EXPECT_FALSE(settings.contains("heatmap/main/timeframeMs"));
    settings.sync();
    QSettings restarted(dir.filePath("chart.ini"), QSettings::IniFormat);
    EXPECT_FALSE(heatmap::HeatmapSettingsStore(restarted).loadTimeframe("main"));
    // Returning service does not resurrect the discarded preference.
    server.chart.servedTimeframesMs = {100, 60000, 300000};
    server.chart.defaultTimeframeMs = 300000;
    look.applyServerConfig(server, view);
    EXPECT_EQ(view.session().timeframeMs, 300000);
}

TEST(MainChartPreferences, ExitOnEquityPreservesCryptoLayers) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    for (bool reopening : {false, true}) {
        QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
        heatmap::HeatmapSettingsStore store(settings);
        ChartModeController mode;
        chart::LayerVisibility layers;
        QObject lifetime;
        mainchart::bindPrimaryLayers(store, mode, layers, &lifetime);
        mainchart::bindSimpleLayers(store, mode, layers, &lifetime);
        if (!reopening) {
            mode.setPrimaryField(1);
            layers.setHeatmapEnabled(true);
            layers.setFootprintEnabled(true);
            layers.setProfilesEnabled(true);
            mode.setCandlesEnabled(false);
            layers.setCandlesOnly(true);
            layers.setLadderEnabled(true);
            EXPECT_FALSE(layers.heatmapEnabled());
            EXPECT_FALSE(layers.footprintEnabled());
            EXPECT_FALSE(layers.profilesEnabled());
            settings.sync();
        } else {
            EXPECT_EQ(mode.primaryField(), 1);
            EXPECT_TRUE(layers.heatmapEnabled());
            EXPECT_TRUE(layers.footprintEnabled());
            EXPECT_TRUE(layers.profilesEnabled());
            EXPECT_FALSE(mode.candlesEnabled());
        }
    }
}

TEST(MainChartPreferences, SimpleLayersSaveOnChangeAndRestoreInANewStore) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    using Layer = heatmap::HeatmapSettingsStore::SimpleLayer;
    {
        QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
        heatmap::HeatmapSettingsStore store(settings);
        ChartModeController mode;
        chart::LayerVisibility layers;
        QObject lifetime;
        mainchart::bindSimpleLayers(store, mode, layers, &lifetime);
        EXPECT_FALSE(store.loadLayer("main", Layer::Candles));
        EXPECT_FALSE(store.loadLayer("main", Layer::Profiles));
        mode.setCandlesEnabled(false);
        layers.setProfilesEnabled(true);
        EXPECT_EQ(store.loadLayer("main", Layer::Candles), false);
        EXPECT_EQ(store.loadLayer("main", Layer::Profiles), true);
        settings.sync();
    }
    QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
    heatmap::HeatmapSettingsStore store(settings);
    ChartModeController mode;
    chart::LayerVisibility layers;
    QObject lifetime;
    mainchart::bindSimpleLayers(store, mode, layers, &lifetime);
    EXPECT_FALSE(mode.candlesEnabled());
    EXPECT_TRUE(layers.profilesEnabled());
    mode.setCandlesEnabled(true);
    layers.setProfilesEnabled(false);
    EXPECT_EQ(store.loadLayer("main", Layer::Candles), true);
    EXPECT_EQ(store.loadLayer("main", Layer::Profiles), false);
}

TEST(MainChartPreferences, AgentHostStoresAreIsolatedFromEachOtherAndOwnerStandIn) {
    HostSettingsGuard guard;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.filePath("owner"));
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, dir.filePath("owner"));
    using Layer = heatmap::HeatmapSettingsStore::SimpleLayer;
    {
        heatmap::HeatmapSettingsStore owner;
        ASSERT_TRUE(owner.saveTimeframe("main", 900000));
        owner.saveLayer("main", Layer::Candles, false);
    }
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(dir.filePath("host-one"), {}, &error)) << qPrintable(error);
    {
        heatmap::HeatmapSettingsStore host;
        EXPECT_FALSE(host.loadTimeframe("main"));
        EXPECT_FALSE(host.loadLayer("main", Layer::Candles));
        ASSERT_TRUE(host.saveTimeframe("main", 300000));
        host.saveLayer("main", Layer::Candles, true);
    }
    ASSERT_TRUE(AgentHostMode::activate(dir.filePath("host-two"), {}, &error)) << qPrintable(error);
    EXPECT_FALSE(heatmap::HeatmapSettingsStore{}.loadTimeframe("main"));
    ASSERT_TRUE(AgentHostMode::activate(dir.filePath("host-one"), {}, &error)) << qPrintable(error);
    EXPECT_EQ(heatmap::HeatmapSettingsStore{}.loadTimeframe("main"), 300000);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.filePath("owner"));
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, dir.filePath("owner"));
    EXPECT_EQ(heatmap::HeatmapSettingsStore{}.loadTimeframe("main"), 900000);
    EXPECT_EQ(heatmap::HeatmapSettingsStore{}.loadLayer("main", Layer::Candles), false);
}

class MainChartPrimaryPreferences
    : public testing::TestWithParam<heatmap::HeatmapSettingsStore::PrimaryLayers> {
protected:
    int argc = 1;
    char name[5] = "test";
    char *argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
};

TEST_P(MainChartPrimaryPreferences, ModeAndSwitchesSurviveRestartAndLayouts) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto want = GetParam();
    {
        QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
        heatmap::HeatmapSettingsStore store(settings);
        ChartModeController mode;
        chart::LayerVisibility layers;
        QObject lifetime;
        mainchart::bindPrimaryLayers(store, mode, layers, &lifetime);
        store.saveLayout("before", "main", {});
        mode.setPrimaryField(want.primaryField);
        // Exercise both switch directions, including returning to first-run defaults.
        layers.setHeatmapEnabled(!want.heatmap);
        layers.setFootprintEnabled(!want.footprint);
        layers.setHeatmapEnabled(want.heatmap);
        layers.setFootprintEnabled(want.footprint);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        EXPECT_EQ(layers.primaryField(), mode.primaryField());
        EXPECT_EQ(mainchart::primaryLayers(mode, layers), want);
        ASSERT_TRUE(settings.contains("heatmap/main/primaryField"));
        EXPECT_EQ(store.loadPrimaryLayers("main", {}), want);
        settings.sync();
    }
    QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
    heatmap::HeatmapSettingsStore store(settings);
    ChartModeController mode;
    chart::LayerVisibility layers;
    QObject lifetime;
    mainchart::bindPrimaryLayers(store, mode, layers, &lifetime);
    EXPECT_EQ(mode.primaryField(), want.primaryField);
    EXPECT_EQ(layers.primaryField(), want.primaryField);
    EXPECT_EQ(mainchart::primaryLayers(mode, layers), want);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    EXPECT_EQ(mainchart::primaryLayers(mode, layers), want) << "no deferred mode write may undo saved switches";
    store.restoreLayout("before", "main", {});
    store.restoreLayout("_last_session", "main", {});
    EXPECT_EQ(store.loadPrimaryLayers("main", {}), want);
    EXPECT_EQ(mainchart::primaryLayers(mode, layers), want);
}

INSTANTIATE_TEST_SUITE_P(AllSavedStates, MainChartPrimaryPreferences, testing::Values(
    heatmap::HeatmapSettingsStore::PrimaryLayers{0, true, true},
    heatmap::HeatmapSettingsStore::PrimaryLayers{1, true, true},
    heatmap::HeatmapSettingsStore::PrimaryLayers{0, true, false},
    heatmap::HeatmapSettingsStore::PrimaryLayers{1, true, false},
    heatmap::HeatmapSettingsStore::PrimaryLayers{0, false, true},
    heatmap::HeatmapSettingsStore::PrimaryLayers{1, false, true},
    heatmap::HeatmapSettingsStore::PrimaryLayers{0, false, false},
    heatmap::HeatmapSettingsStore::PrimaryLayers{1, false, false}));

TEST(MainChartPreferences, FirstRunDefaultsAndLaterPrimaryModeChangesAreSaved) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    using State = heatmap::HeatmapSettingsStore::PrimaryLayers;
    {
        QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
        heatmap::HeatmapSettingsStore store(settings);
        ChartModeController mode;
        chart::LayerVisibility layers;
        QObject lifetime;
        const auto defaults = mainchart::primaryLayers(mode, layers);
        mainchart::bindPrimaryLayers(store, mode, layers, &lifetime);
        EXPECT_EQ(mainchart::primaryLayers(mode, layers), defaults);
        EXPECT_TRUE(settings.allKeys().isEmpty()) << "startup must not save implicit defaults";
        mode.setPrimaryField(1);
        EXPECT_EQ(layers.primaryField(), 1);
        EXPECT_EQ(store.loadPrimaryLayers("main", {}), (State{1, true, true}));
        layers.setHeatmapEnabled(false);
        mode.setPrimaryField(0);
        EXPECT_EQ(layers.primaryField(), 0);
        EXPECT_EQ(store.loadPrimaryLayers("main", {}), (State{0, true, true}));
        // A later switch choice wins even when it disables the selected primary layer.
        layers.setHeatmapEnabled(false);
        EXPECT_EQ(store.loadPrimaryLayers("main", {}), (State{0, false, true}));
        settings.sync();
    }
    QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
    heatmap::HeatmapSettingsStore store(settings);
    ChartModeController mode;
    chart::LayerVisibility layers;
    QObject lifetime;
    mainchart::bindPrimaryLayers(store, mode, layers, &lifetime);
    EXPECT_EQ(mainchart::primaryLayers(mode, layers), (State{0, false, true}));
    mode.setPrimaryField(1);
    EXPECT_EQ(store.loadPrimaryLayers("main", {}), (State{1, false, true}));
}

TEST(ChartTextLayer, CandleCaptureFollowsFootprintVisibility) {
    Ports ports;
    chart::PublishedFrame published;
    chart::ChartViewController view(ports, ports, ports, published);
    chart::CandleBufferSource candles;
    chart::LayerVisibility visibility;
    chart::ChartLayers layers;
    layers.text.bindCandles(view, candles, visibility);
    EXPECT_EQ(layers.text.candleRefreshCount(), 0u);
    QSignalSpy pans(view.viewPtr(), &GridViewState::panVisualOffsetChanged);
    view.viewPtr()->setViewport(1000, 2000, 95, 105);
    view.viewPtr()->handlePanStart({20, 20});
    view.viewPtr()->handlePanMove({30, 20});
    EXPECT_GT(pans.count(), 0);
    EXPECT_EQ(layers.text.candleRefreshCount(), 0u);
    visibility.setFootprintEnabled(true);
    EXPECT_EQ(layers.text.candleRefreshCount(), 1u);
    visibility.setProfilesEnabled(true);
    EXPECT_EQ(layers.text.candleRefreshCount(), 1u) << "the market profile draws no empty-state text";
    visibility.setFootprintEnabled(false);
    view.viewPtr()->setViewport(2000, 3000, 95, 105);
    EXPECT_EQ(layers.text.candleRefreshCount(), 1u);
    visibility.setFootprintEnabled(true);
    EXPECT_EQ(layers.text.candleRefreshCount(), 2u);
}

TEST(ChartLookSettings, TpoThemeAndStyleKeepNoticeOrderAndReachTheProfiles) {
    chart::ChartLayers layers;
    chart::ChartLookSettings look(layers);
    std::vector<std::string> calls;
    QSignalSpy styleSignals(&look.tpo, &chart::ChartTpoQml::tpoStyleChanged);
    QObject::connect(&look.tpo, &chart::ChartTpoQml::tpoStyleChanged, [&] { calls.push_back("style"); });
    look.requestUpdate = [&] { calls.push_back("update"); };
    ClientTpoConfig config;
    config.theme = "sage";
    look.applyTpoConfig(config);
    EXPECT_EQ(look.tpoTheme(), "sage");
    EXPECT_EQ(layers.profiles.presentation().tpoLook.theme, tpo::Theme::Sage) << "the market profile draws the TPO look";
    EXPECT_EQ(calls, (std::vector<std::string>{"update", "style", "update"}));
    calls.clear();
    look.applyTpoConfig(config);
    EXPECT_EQ(calls, (std::vector<std::string>{"update"})) << "an unchanged look is no notice";
    calls.clear();
    look.setTpoTheme("calm");
    EXPECT_EQ(calls, (std::vector<std::string>{"update", "style"}));
    EXPECT_EQ(layers.profiles.presentation().tpoLook.theme, tpo::Theme::Calm);
    calls.clear();
    look.setTpoTheme("unknown");
    EXPECT_TRUE(calls.empty());
    EXPECT_EQ(styleSignals.count(), 2);
}

TEST(ChartLookSettings, TpoStyleIsSavedRestoredAndReset) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QSettings settings(dir.filePath("tpo.ini"), QSettings::IniFormat);
    auto store = std::make_shared<chart::TpoStyleStore>(settings);
    ClientTpoConfig config;
    config.theme = "calm";
    {
        chart::ChartLayers layers;
        chart::ChartLookSettings look(layers);
        look.setTpoStyleStore(store);
        look.applyTpoConfig(config);
        EXPECT_FALSE(store->load().has_value());  // nothing saved until the user changes the style
        EXPECT_EQ(look.tpoLook(), tpo::presetStyle(tpo::Preset::Letters, tpo::Theme::Calm));
        EXPECT_EQ(look.tpoPreset(), "letters");
        QSignalSpy styleSignals(&look.tpo, &chart::ChartTpoQml::tpoStyleChanged);
        look.setTpoPreset("blocks");
        look.setTpoPreset("bogus");
        EXPECT_EQ(styleSignals.count(), 1);
        EXPECT_EQ(look.tpoPreset(), "blocks");
        EXPECT_EQ(look.tpoTheme(), "calm");  // a preset keeps the theme
        auto edited = look.tpoLook();
        edited.poc.color = {246, 70, 93, 255};
        look.setTpoLook(edited);
        EXPECT_EQ(look.tpoPreset(), "custom");
    }
    auto saved = tpo::presetStyle(tpo::Preset::Blocks, tpo::Theme::Calm);
    saved.poc.color = {246, 70, 93, 255};
    ASSERT_TRUE(store->load().has_value());
    EXPECT_EQ(*store->load(), saved);
    settings.sync();
    QSettings reread(dir.filePath("tpo.ini"), QSettings::IniFormat);
    EXPECT_EQ(*chart::TpoStyleStore(reread).load(), saved);

    chart::ChartLayers layers;
    chart::ChartLookSettings look(layers);
    look.setTpoStyleStore(store);
    config.theme = "sage";  // a saved theme wins over the configured one
    look.applyTpoConfig(config);
    EXPECT_EQ(look.tpoLook(), saved);
    look.resetTpoLook();
    EXPECT_FALSE(store->load().has_value());
    EXPECT_EQ(look.tpoLook(), tpo::presetStyle(tpo::Preset::Letters, tpo::Theme::Sage));
}

TEST(ChartLookSettings, ToneAndCandleLookKeepClampsAndNotices) {
    chart::ChartLayers layers;
    chart::ChartLookSettings look(layers);
    std::vector<std::string> calls;
    look.applyTone = [&](float gamma, float contrast, float floor) {
        calls.push_back("tone"); EXPECT_FLOAT_EQ(gamma, static_cast<float>(look.gamma()));
        EXPECT_FLOAT_EQ(contrast, static_cast<float>(look.contrast()));
        EXPECT_FLOAT_EQ(floor, static_cast<float>(look.shaderFloor()));
    };
    look.requestUpdate = [&] { calls.push_back("update"); };
    QSignalSpy gammaSignals(&look, &chart::ChartLookSettings::heatmapGammaChanged);
    QSignalSpy contrastSignals(&look, &chart::ChartLookSettings::heatmapContrastChanged);
    QSignalSpy floorSignals(&look, &chart::ChartLookSettings::heatmapShaderFloorChanged);
    QSignalSpy styleSignals(&look, &chart::ChartLookSettings::candleStyleChanged);
    QSignalSpy appearanceSignals(&look, &chart::ChartLookSettings::candleAppearanceChanged);
    QObject::connect(&look, &chart::ChartLookSettings::heatmapGammaChanged, [&] { calls.push_back("notice"); });
    QObject::connect(&look, &chart::ChartLookSettings::heatmapContrastChanged, [&] { calls.push_back("notice"); });
    QObject::connect(&look, &chart::ChartLookSettings::heatmapShaderFloorChanged, [&] { calls.push_back("notice"); });
    QObject::connect(&look, &chart::ChartLookSettings::candleStyleChanged, [&] { calls.push_back("notice"); });
    QObject::connect(&look, &chart::ChartLookSettings::candleAppearanceChanged, [&] { calls.push_back("appearance"); });
    look.setHeatmapGamma(9);
    EXPECT_DOUBLE_EQ(look.gamma(), 5);
    EXPECT_EQ(calls, (std::vector<std::string>{"tone", "update", "notice"}));
    calls.clear();
    look.setHeatmapGamma(5);
    EXPECT_TRUE(calls.empty());
    look.setHeatmapContrast(0);
    EXPECT_DOUBLE_EQ(look.contrast(), 0.1);
    look.setHeatmapShaderFloor(1);
    EXPECT_DOUBLE_EQ(look.shaderFloor(), 0.5);
    calls.clear();
    look.setCandleStyle(9);
    EXPECT_EQ(look.candleStyle(), 2);
    heatmap::HeatmapChartSettings settings;
    settings.candleUpColor = "#123456";
    settings.candleDownColor = "#654321";
    settings.candleWickColor = "#abcdef";
    settings.candleBodyOpacity = 0.5;
    settings.candleWickWidth = 3;
    settings.candleBodyFraction = 0.6;
    settings.candleMaxBodyPx = 80;
    look.setCandleAppearance(settings);
    EXPECT_EQ(look.candleUpColor(), QColor("#123456"));
    EXPECT_EQ(look.candleWickWidth(), 3);
    EXPECT_DOUBLE_EQ(look.candleBodyFraction(), 0.6);
    EXPECT_EQ(look.candleMaxBodyPx(), 80);
    EXPECT_EQ(calls, (std::vector<std::string>{"notice", "appearance"}));
    calls.clear(); look.setCandleAppearance(settings);
    EXPECT_TRUE(calls.empty());
    EXPECT_EQ(gammaSignals.count(), 1);
    EXPECT_EQ(contrastSignals.count(), 1);
    EXPECT_EQ(floorSignals.count(), 1);
    EXPECT_EQ(styleSignals.count(), 1);
    EXPECT_EQ(appearanceSignals.count(), 1);
}

TEST(ChartLookSettings, ClientAndServerConfigKeepSequencingAndExtraToneCall) {
    chart::ChartLayers layers;
    chart::ChartLookSettings look(layers);
    Ports ports;
    chart::PublishedFrame published;
    chart::ChartViewController view(ports, ports, ports, published);
    std::vector<std::string> calls;
    look.applyTone = [&](float, float, float) { calls.push_back("tone"); };
    QSignalSpy gammaSignals(&look, &chart::ChartLookSettings::heatmapGammaChanged);
    QSignalSpy contrastSignals(&look, &chart::ChartLookSettings::heatmapContrastChanged);
    QSignalSpy floorSignals(&look, &chart::ChartLookSettings::heatmapShaderFloorChanged);
    QObject::connect(&look, &chart::ChartLookSettings::heatmapGammaChanged, [&] { calls.push_back("notice"); });
    QObject::connect(&look, &chart::ChartLookSettings::heatmapContrastChanged, [&] { calls.push_back("notice"); });
    QObject::connect(&look, &chart::ChartLookSettings::heatmapShaderFloorChanged, [&] { calls.push_back("notice"); });
    look.requestUpdate = [&] { calls.push_back("update"); };
    look.onViewportChanged = [&] { calls.push_back("viewport"); };
    ClientConfig config;
    config.heatmap.gamma = 2;
    config.heatmap.contrast = 3;
    config.heatmap.shaderFloor = 0.2;
    config.heatmap.initialColumnPx = 99;
    config.heatmap.initialPricePct = 999;
    look.setInitialTone(ClientConfig{});
    look.applyClientConfig(config, view, nullptr);
    EXPECT_EQ(calls, (std::vector<std::string>{"tone", "update", "notice", "tone", "update", "notice",
                                                "tone", "update", "notice", "tone", "update", "viewport", "update"}));
    EXPECT_EQ(view.initialViewSettings().columnPx, 64);
    EXPECT_EQ(view.initialViewSettings().pricePct, 100);
    calls.clear(); look.applyClientConfig(config, view, nullptr);
    EXPECT_EQ(calls, (std::vector<std::string>{"tone", "update", "viewport", "update"}));
    EXPECT_EQ(gammaSignals.count(), 1);
    EXPECT_EQ(contrastSignals.count(), 1);
    EXPECT_EQ(floorSignals.count(), 1);
    ServerConfig server;
    server.chart.defaultTimeframeMs = 60000;
    look.applyServerConfig(server, view);
    EXPECT_EQ(view.session().timeframeMs, 60000);
}
} // namespace
