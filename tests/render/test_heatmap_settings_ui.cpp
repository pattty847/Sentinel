// The heatmap settings UI on the settings model (the single source of
// truth): the tabbed settings dialog, per-chart and named-workspace persistence,
// the header tick selector, the telemetry dock and Agent API -> UI sync.
// Widgets run offscreen; every QSettings is a temporary INI file (never the
// owner's). GPU cases (a UnifiedGridRenderer over the synthetic HMC2 recording,
// as test_ugr_gpu) skip with the reason when no QRhi can be created.
#include "../support/FixedDisplayTime.hpp"
#include "UnifiedGridRenderer.h"
#include "../support/TestPaths.hpp"
#include "config/TooltipHelp.hpp"
#include "config/AgentHostMode.hpp"
#include "../servermodel/FakeChunkTransport.hpp"
#include "render/heatmap/HeatmapDataService.hpp"
#include "render/CandlestickOverlayItem.hpp"
#include "render/CandlePixelGeometry.hpp"
#include "chart/core/FootprintLod.hpp"
#include "render/TpoOverlayRenderer.hpp"
#include "mainwindow/ChartAgentPort.hpp"
#include "render/ChartTextAtlas.hpp"
#include "render/ChartTextNode.hpp"
#include "lab/LabData.hpp"
#include "lab/OffscreenQuick.hpp"
#include "lab/RhiBackend.hpp"
#include "mainwindow/AgentApiCodec.hpp"
#include "mainwindow/HeatmapChartControls.hpp"
#include "models/DisplayTime.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "render/heatmap/HeatmapSettingsModel.hpp"
#include "render/heatmap/HeatmapPalette.hpp"
#include "widgets/HeatmapSettingsDialog.hpp"
#include "widgets/HeatmapTelemetryDock.hpp"
#include "widgets/HeaderStripModel.hpp"
#include <QMenu>
#include "themes/DarkTheme.hpp"
#include "themes/ThemePalette.hpp"
#include "SyntheticHmc2Fixture.hpp"
#include <QAction>
#include <QAbstractButton>
#include <QAbstractSlider>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QMainWindow>
#include <QDockWidget>
#include <QStandardItemModel>
#include <QCheckBox>
#include <QComboBox>
#include <QColorDialog>
#include <QCompleter>
#include <QLineEdit>
#include <QListWidget>
#include <tuple>
#include <QDoubleSpinBox>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QFormLayout>
#include <QGroupBox>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QPushButton>
#include <QQuickWindow>
#include <QScreen>
#include <QScopeGuard>
#include <QSettings>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGTransformNode>
#include <QSignalSpy>
#include <QScrollArea>
#include <QScrollBar>
#include <QSpinBox>
#include <QSlider>
#include <QStyleOption>
#include <QIcon>
#include <QPixmap>
#include <QStyle>
#include <QLabel>
#include <QToolButton>
#include "chart/shell/TradeBubbleStyleStore.hpp"
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <gtest/gtest.h>
#include <array>
#include <functional>
#include <thread>
#include "render/TradeBubbleNode.hpp"
#include "render/TradeBubbleOverlayItem.hpp"
#include "chart/layers/ChartStack.hpp"
#include <QFile>
#include <QFileInfo>
#include <QQmlEngine>
#include <QQmlContext>
#include <QQmlComponent>
#include <QQuickWindow>
#include <iostream>
#include <set>
#include <algorithm>

struct TradeBubbleRendererTest {
    static void publish(UnifiedGridRenderer& r, const TimeAxisMapping& m) { r.m_bubbles.publish(m); }
    static size_t count(const UnifiedGridRenderer& r) { return r.m_bubbles.tape_->samples().size(); }
    static int64_t firstTime(const UnifiedGridRenderer& r) { return r.m_bubbles.tape_->samples().front().timeMs; }
    static bool enabled(const UnifiedGridRenderer& r) { return r.m_bubbles.show_; }
    static double threshold(const UnifiedGridRenderer& r) { return r.m_bubbles.minimum_; }
    static uint64_t referenceUpdates(const UnifiedGridRenderer& r) { return r.m_bubbles.statistics_.updates(); }
};

struct TradeBubbleOverlayTest {
    static QSGNode* root(TradeBubbleOverlayItem& item, QSGNode* old) { return item.updatePaintNode(old,nullptr); }
    static auto link(TradeBubbleOverlayItem& item) { return item.m_link; }
};

namespace {
using namespace synthetic_hmc2;
using heatmap::HeatmapChartSettings;
using heatmap::HeatmapSettingsModel;
using heatmap::HeatmapSettingsStore;
constexpr uint64_t MiB = 1ull << 20;
QString isolatedSettingsPath;
void restoreIsolatedSettings() {
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, isolatedSettingsPath);
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, isolatedSettingsPath);
}

// A temporary INI-backed store; reload() reads the file through a second
// QSettings, as a restarted process would.
struct TempStore {
    QTemporaryDir dir;
    QString path = dir.filePath("settings.ini");
    QSettings settings{path, QSettings::IniFormat};
    HeatmapSettingsStore store{settings};
    ClientHeatmapConfig config;
    HeatmapChartSettings reload(const QString &chart = "main") {
        settings.sync();
        QSettings again(path, QSettings::IniFormat);
        return HeatmapSettingsStore(again).load(chart, config);
    }
    heatmap::HeatmapBudgets reloadBudgets() {
        settings.sync();
        QSettings again(path, QSettings::IniFormat);
        return HeatmapSettingsStore(again).loadBudgets(config);
    }
    heatmap::ManualTickMemory reloadTicks() {
        settings.sync();
        QSettings again(path, QSettings::IniFormat);
        return HeatmapSettingsStore(again).loadManualTicks();
    }
    QStringList keys() {
        settings.sync();
        return settings.allKeys();
    }
};

class UnsavedRangeWarningCapture {
public:
    explicit UnsavedRangeWarningCapture(QStringList &messages) : previous_(qInstallMessageHandler(capture)) {
        messages_ = &messages;
    }
    ~UnsavedRangeWarningCapture() {
        qInstallMessageHandler(previous_);
        messages_ = nullptr;
    }

private:
    static inline QStringList *messages_ = nullptr;
    QtMessageHandler previous_;
    static void capture(QtMsgType type, const QMessageLogContext &, const QString &message) {
        if (type == QtWarningMsg && message.startsWith(QLatin1String("Heatmap range unsaved symbol=")))
            messages_->append(message);
    }
};

template <class T> T *child(QWidget &parent, const char *name) {
    auto *w = parent.findChild<T *>(name);
    EXPECT_NE(w, nullptr) << name;
    return w;
}

QJsonArray stopsJson(std::initializer_list<std::pair<double, const char *>> stops) {
    QJsonArray out;
    for (const auto &[p, c] : stops) out.append(QJsonObject{{"position", p}, {"color", c}});
    return out;
}

// ------------------------------------------------------------- persistence
TEST(HeatmapSettingsModelTest, UnsavedRangeWarningRestartsOnEverySymbolSwitch) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    const auto timers = model.findChildren<QTimer *>();
    ASSERT_EQ(timers.size(), 1);
    auto *timer = timers.front();
    EXPECT_TRUE(timer->isSingleShot());
    EXPECT_EQ(timer->interval(), 10'000);
    constexpr int kWarningIntervalMs = 1'000;
    constexpr int kSwitchGapMs = 450;
    timer->setInterval(kWarningIntervalMs);
    timer->setTimerType(Qt::PreciseTimer);

    QStringList warnings;
    UnsavedRangeWarningCapture capture(warnings);
    model.selectSymbol("A");
    QTest::qWait(kSwitchGapMs);
    model.selectSymbol("B");
    QTest::qWait(kSwitchGapMs);
    model.selectSymbol("A");
    warnings.clear(); // Earlier visits may have reached their deadlines during a host stall.
    QElapsedTimer sinceLastSwitch;
    sinceLastSwitch.start();

    // Normally 450 ms past the first A deadline and 450 ms before the last.
    // A stalled event loop may pass the last deadline, so check that clock first.
    QTest::qWait(550);
    if (sinceLastSwitch.elapsed() < kWarningIntervalMs) EXPECT_TRUE(warnings.isEmpty());
    QTest::qWait(std::max(0, kWarningIntervalMs - int(sinceLastSwitch.elapsed())) + 550);
    EXPECT_EQ(warnings, QStringList({"Heatmap range unsaved symbol=A reason=waiting_for_price_or_liquidity"}));
}

TEST(HeatmapSettingsModelTest, FixedAndAutoFitAreDistinctEvenAtTheSameLevelsAfterReload) {
    TempStore t;
    HeatmapSettingsModel first(t.store, "main", t.config);
    first.selectSymbol("BTC-USD");
    first.noteVisibleLiquidity("BTC-USD", 0.5, 25);
    ASSERT_TRUE(first.settings().sensitivityReady);
    EXPECT_FALSE(first.manualSensitivity());
    QSignalSpy changes(&first, &HeatmapSettingsModel::changed);
    ASSERT_TRUE(first.apply({{"sensitivityMin", 0.5}, {"sensitivityMax", 25.0}}).isEmpty());
    EXPECT_TRUE(first.manualSensitivity());
    EXPECT_EQ(changes.size(), 1);
    HeatmapSettingsModel second(t.store, "main", t.config);
    second.selectSymbol("BTC-USD");
    EXPECT_TRUE(second.manualSensitivity());
    ASSERT_TRUE(second.resetSensitivityToAuto().isEmpty());
    EXPECT_FALSE(second.manualSensitivity());
    second.noteVisibleLiquidity("BTC-USD", 0.5, 25);
    second.selectSymbol("ETH-USD");
    second.selectSymbol("BTC-USD");
    EXPECT_TRUE(second.settings().sensitivityReady);
    EXPECT_FALSE(second.manualSensitivity());
}

TEST(HeatmapSettingsModelTest, AgentHostProfileFiltersWeakLiquidityWithoutChangingNormalDefaults) {
    TempStore normal;
    HeatmapSettingsModel normalModel(normal.store, "main", normal.config);
    normalModel.selectSymbol("BTC-USD");
    EXPECT_DOUBLE_EQ(normalModel.settings().sensitivityMin, 0.05);
    EXPECT_DOUBLE_EQ(normalModel.settings().sensitivityMax, 50.0);
    normalModel.notePrice("BTC-USD", 200'000.0);
    EXPECT_DOUBLE_EQ(normalModel.settings().sensitivityMin, 0.025);
    EXPECT_DOUBLE_EQ(normalModel.settings().sensitivityMax, 25.0);
    normalModel.noteVisibleLiquidity("BTC-USD", 1.0, 100.0);
    EXPECT_DOUBLE_EQ(normalModel.settings().sensitivityMin, 1.0);
    EXPECT_DOUBLE_EQ(normalModel.settings().sensitivityMax, 100.0);

    TempStore injected;
    HeatmapSettingsModel injectedModel(injected.store, "agent", injected.config, nullptr, true);
    injectedModel.selectSymbol("BTC-USD");
    EXPECT_DOUBLE_EQ(injectedModel.settings().sensitivityMin, 0.5);
    EXPECT_DOUBLE_EQ(injectedModel.settings().sensitivityMax, 100.0);

    QTemporaryDir session;
    ASSERT_TRUE(session.isValid());
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(session.path(), {}, &error)) << qPrintable(error);
    const auto resetHost = qScopeGuard([] {
        AgentHostMode::resetForTests();
        restoreIsolatedSettings();
    });
    QSettings hostSettings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
    EXPECT_TRUE(hostSettings.fileName().startsWith(QFileInfo(session.path()).canonicalFilePath() + "/settings/"));
    HeatmapSettingsStore hostStore(hostSettings);
    HeatmapSettingsModel hostModel(hostStore, "main", normal.config, nullptr, true);
    hostModel.selectSymbol("BTC-USD");
    EXPECT_DOUBLE_EQ(hostModel.settings().sensitivityMin, 0.5);
    EXPECT_DOUBLE_EQ(hostModel.settings().sensitivityMax, 100.0);
    hostModel.notePrice("BTC-USD", 200'000.0);
    EXPECT_DOUBLE_EQ(hostModel.settings().sensitivityMin, 0.25);
    EXPECT_DOUBLE_EQ(hostModel.settings().sensitivityMax, 50.0);
    hostModel.noteVisibleLiquidity("BTC-USD", 1.0, 100.0);
    EXPECT_DOUBLE_EQ(hostModel.settings().sensitivityMin, 5.0);
    EXPECT_DOUBLE_EQ(hostModel.settings().sensitivityMax, 200.0);
    auto normalLook = heatmap::settingsJson(normalModel.settings());
    auto hostLook = heatmap::settingsJson(hostModel.settings());
    for (const auto *key : {"sensitivityMin", "sensitivityMax"}) {
        normalLook.remove(key);
        hostLook.remove(key);
    }
    EXPECT_EQ(hostLook, normalLook);
    hostModel.selectSymbol("ETH-USD");
    ASSERT_TRUE(hostModel.apply({{"sensitivityMin", 2.0}, {"sensitivityMax", 80.0}}, false).isEmpty());
    hostModel.noteVisibleLiquidity("ETH-USD", 1.0, 100.0);
    EXPECT_DOUBLE_EQ(hostModel.settings().sensitivityMin, 2.0);
    EXPECT_DOUBLE_EQ(hostModel.settings().sensitivityMax, 80.0);
}

TEST(HeatmapSettingsModelTest, AgentHostProfileRestoresTheSuiteSettingsPath) {
    const auto restore = qScopeGuard([] { restoreIsolatedSettings(); });
    ASSERT_EQ(QSettings::defaultFormat(), QSettings::IniFormat);
    ASSERT_FALSE(isolatedSettingsPath.isEmpty());
    for (const auto scope : {QSettings::UserScope, QSettings::SystemScope}) {
        QSettings settings(QSettings::defaultFormat(), scope, "Sentinel", "SentinelTerminal");
        EXPECT_TRUE(settings.fileName().startsWith(isolatedSettingsPath + "/"))
            << qPrintable(settings.fileName());
    }
}

TEST(HeatmapSettingsModelTest, PersistsPerChart) {
    TempStore t;
    HeatmapSettingsModel main(t.store, "main", t.config), other(t.store, "other", t.config);
    QSignalSpy changed(&main, &HeatmapSettingsModel::changed);
    ASSERT_TRUE(main.apply({{"palettePreset", "Ocean"}, {"crossfadeMs", 0}}).isEmpty());
    EXPECT_EQ(changed.count(), 1);
    const auto saved = t.reload();
    EXPECT_EQ(saved.palettePreset, "Ocean");
    EXPECT_EQ(saved.crossfadeMs, 0);
    EXPECT_EQ(t.reload("other"), other.defaultSettings()); // per chart
    // A later persisted patch saves its own fields.
    ASSERT_TRUE(main.apply({{"opacity", 0.5}}).isEmpty());
    EXPECT_EQ(t.reload().opacity, 0.5);
    // An invalid patch changes nothing and emits nothing.
    changed.clear();
    EXPECT_FALSE(main.apply({{"palettePreset", "Nope"}}).isEmpty());
    EXPECT_EQ(changed.count(), 0);
    EXPECT_EQ(main.settings().palettePreset, "Ocean");
}

// One writer: settings change on the model's own thread. A worker that calls in
// directly is refused (nothing changes, nothing is persisted, nothing is
// published); a worker that asks through requestApply() is applied once, on the
// owning thread.
template <class F> auto onWorker(F &&f) {
    std::invoke_result_t<F> result{};
    std::thread worker([&] { result = f(); });
    worker.join();
    return result;
}

TEST(HeatmapSettingsModelTest, WorkerThreadDirectMutationIsRefusedAndChangesNothing) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    model.selectSymbol("ETH-USD");
    ASSERT_TRUE(model.apply({{"opacity", 0.5}}).isEmpty());
    const auto before = model.settings();
    const auto keysBefore = t.keys();
    QSignalSpy changed(&model, &HeatmapSettingsModel::changed);
    QSignalSpy budgetsChanged(&model, &HeatmapSettingsModel::budgetsChanged);
    auto budgets = model.budgets();
    budgets.decodedChunks += 8 * MiB;
    budgets.cpuCeiling += 8 * MiB;
    int ownerCalls = 0, workerCalls = 0;
    model.setContextProvider([&] { ++ownerCalls; return HeatmapSettingsModel::Context{"ETH-USD", 60'000}; });
    model.setCurrentPriceProvider([&] { ++ownerCalls; return 3'000.0; });
    model.setVisibleLiquidityProvider([&](const std::string &) {
        ++ownerCalls;
        return std::optional<HeatmapSettingsModel::VisibleLiquidity>{};
    });
    model.setBudgetSink([&](const heatmap::HeatmapBudgets &) { ++ownerCalls; return true; });

    EXPECT_FALSE(onWorker([&] { return model.apply({{"opacity", 0.25}, {"crossfadeMs", 0}}, true); }).isEmpty());
    EXPECT_FALSE(onWorker([&] { return model.apply({{"opacity", 0.25}}, false); }).isEmpty());
    EXPECT_FALSE(onWorker([&] { return model.resetKeys({"opacity"}); }).isEmpty());
    EXPECT_FALSE(onWorker([&] { return model.setBudgets(budgets); }).isEmpty());
    EXPECT_FALSE(onWorker([&] { return model.resetManualTick(); }).isEmpty());
    EXPECT_FALSE(onWorker([&] { return model.resetSensitivityToAuto(); }).isEmpty());
    onWorker([&] { model.selectSymbol("BTC-USD"); return 0; });
    onWorker([&] { model.notePrice("ETH-USD", 3'000); return 0; });
    onWorker([&] { model.noteVisibleLiquidity("ETH-USD", 1.0, 100.0); return 0; });
    onWorker([&] { model.saveLayout("desk"); return 0; });
    onWorker([&] { model.restoreLayout("desk"); return 0; });
    // A worker cannot replace a provider or the budget sink either: the owner's still run.
    onWorker([&] {
        model.setContextProvider([&] { ++workerCalls; return HeatmapSettingsModel::Context{}; });
        model.setCurrentPriceProvider([&] { ++workerCalls; return 1.0; });
        model.setVisibleLiquidityProvider([&](const std::string &) {
            ++workerCalls;
            return std::optional<HeatmapSettingsModel::VisibleLiquidity>{};
        });
        model.setBudgetSink([&](const heatmap::HeatmapBudgets &) { ++workerCalls; return true; });
        return 0;
    });
    // The store refuses a direct write too.
    EXPECT_FALSE(onWorker([&] { return t.store.saveManualTick("ETH-USD", 60'000, 5); }));
    EXPECT_FALSE(onWorker([&] { return t.store.saveSensitivity("ETH-USD", {1.0, 100.0}); }));

    EXPECT_EQ(model.settings(), before);
    EXPECT_EQ(model.activeSymbol(), "ETH-USD");
    EXPECT_EQ(t.reload().opacity, 0.5);
    EXPECT_EQ(t.keys(), keysBefore);
    EXPECT_EQ(changed.count(), 0);
    EXPECT_EQ(budgetsChanged.count(), 0);
    // Owner-thread work still reaches the owner's providers and sink, never the worker's.
    model.apply({{"opacity", 0.4}}, false);
    model.resetSensitivityToAuto();
    EXPECT_TRUE(model.setBudgets(budgets).isEmpty());
    EXPECT_GE(ownerCalls, 4);
    EXPECT_EQ(workerCalls, 0);
}

TEST(HeatmapSettingsModelTest, WorkerRequestIsAppliedOnTheOwningThreadAndPublishesOnce) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    QSignalSpy changed(&model, &HeatmapSettingsModel::changed);
    std::thread::id publishedOn;
    QObject::connect(&model, &HeatmapSettingsModel::changed, &model, [&] { publishedOn = std::this_thread::get_id(); });
    onWorker([&] { model.requestApply({{"opacity", 0.25}}); return 0; });
    EXPECT_EQ(changed.count(), 0); // queued, not applied on the worker
    EXPECT_NE(model.settings().opacity, 0.25);
    QCoreApplication::processEvents();
    EXPECT_EQ(changed.count(), 1);
    EXPECT_EQ(model.settings().opacity, 0.25);
    EXPECT_EQ(t.reload().opacity, 0.25);
    EXPECT_EQ(publishedOn, std::this_thread::get_id());
}

TEST(HeatmapSettingsModelTest, CurrencySymbolDefaultsOffAndCanBePatched) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    EXPECT_FALSE(model.settings().labelCurrencySymbol);
    ASSERT_TRUE(model.apply({{"labelCurrencySymbol", true}}).isEmpty());
    EXPECT_TRUE(model.settings().labelCurrencySymbol);
    EXPECT_TRUE(t.reload().labelCurrencySymbol);
    EXPECT_FALSE(HeatmapSettingsDialog::tabKeys("Chart").contains("labelCurrencySymbol"));
    EXPECT_FALSE(HeatmapSettingsDialog::tabKeys("Chart").contains("labelCurrency"));
    EXPECT_TRUE(HeatmapSettingsDialog::tabKeys("Heatmap").contains("labelCurrencySymbol"));
    EXPECT_TRUE(HeatmapSettingsDialog::tabKeys("Heatmap").contains("labelCurrency"));
}

TEST(HeatmapSettingsModelTest, VisibleLiquidityFitsOncePerSymbolAndRemembersUserEdits) {
    TempStore t;
    t.settings.setValue("heatmap/main/sensitivityMin", 99.0);
    t.settings.setValue("heatmap/main/sensitivityMax", 999.0);
    HeatmapSettingsModel model(t.store, "main", t.config);
    EXPECT_FALSE(t.settings.contains("heatmap/main/sensitivityMin"));
    EXPECT_FALSE(t.settings.contains("heatmap/main/sensitivityMax"));
    std::string symbol;
    model.setContextProvider([&] { return HeatmapSettingsModel::Context{symbol, 60'000}; });
    const auto select = [&](const char *next) { symbol = next; model.selectSymbol(symbol); };

    select("ETH-USD");
    EXPECT_FALSE(model.settings().sensitivityReady);
    EXPECT_FALSE(t.store.loadSensitivity(symbol));
    model.notePrice(symbol, 3'000);
    EXPECT_TRUE(model.settings().sensitivityReady);
    EXPECT_NEAR(model.settings().sensitivityMin, 1.6666666667, 1e-9);
    EXPECT_NEAR(model.settings().sensitivityMax, 1666.6666667, 1e-6);
    EXPECT_FALSE(t.store.loadSensitivity(symbol));
    model.notePrice(symbol, 4'000);
    EXPECT_NEAR(model.settings().sensitivityMin, 1.6666666667, 1e-9);
    model.noteVisibleLiquidity(symbol, 0.1, 10);
    const auto eth = t.store.loadSensitivity(symbol);
    ASSERT_TRUE(eth);
    EXPECT_DOUBLE_EQ(eth->min, 0.1);
    EXPECT_DOUBLE_EQ(eth->max, 10);
    EXPECT_EQ(eth->origin, HeatmapSettingsStore::RangeOrigin::Auto);
    EXPECT_GT(eth->fittedAtMs, 0);
    EXPECT_DOUBLE_EQ(eth->fittedAtPrice, 4'000);
    model.noteVisibleLiquidity(symbol, 0.2, 20);
    model.notePrice(symbol, 5'000);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMin, 0.1);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMax, 10);
    EXPECT_EQ(t.store.loadSensitivity(symbol)->fittedAtMs, eth->fittedAtMs);
    EXPECT_DOUBLE_EQ(t.store.loadSensitivity(symbol)->fittedAtPrice, 4'000);

    select("BTC-USD");
    EXPECT_FALSE(model.settings().sensitivityReady);
    model.noteVisibleLiquidity("ETH-USD", 0.2, 20);
    EXPECT_FALSE(t.store.loadSensitivity(symbol));
    model.notePrice(symbol, 100'000);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMin, 0.05);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMax, 50);
    EXPECT_FALSE(t.store.loadSensitivity(symbol));
    model.noteVisibleLiquidity(symbol, 0.01, 25);
    EXPECT_DOUBLE_EQ(t.store.loadSensitivity(symbol)->min, 0.01);
    ASSERT_TRUE(model.apply({{"sensitivityMin", 0.02}, {"sensitivityMax", 30}}).isEmpty());
    EXPECT_EQ(t.store.loadSensitivity(symbol)->origin, HeatmapSettingsStore::RangeOrigin::User);
    EXPECT_DOUBLE_EQ(t.store.loadSensitivity(symbol)->fittedAtPrice, 100'000);

    ASSERT_TRUE(t.store.saveSensitivity("SOL-USD", {25, 25'000}));
    select("SOL-USD");
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMin, 25);
    select("BTC-USD");
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMin, 0.02);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMax, 30);
    model.notePrice(symbol, 100'000);
    model.setVisibleLiquidityProvider([](const std::string &symbol)
        -> std::optional<HeatmapSettingsModel::VisibleLiquidity> {
        if (symbol == "BTC-USD") return HeatmapSettingsModel::VisibleLiquidity{0.005, 40};
        return std::nullopt;
    });
    ASSERT_TRUE(model.resetSensitivityToAuto().isEmpty());
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMin, 0.005);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMax, 40);
    EXPECT_EQ(t.store.loadSensitivity(symbol)->origin, HeatmapSettingsStore::RangeOrigin::Auto);
    EXPECT_DOUBLE_EQ(t.store.loadSensitivity(symbol)->fittedAtPrice, 100'000);
    t.settings.sync();
    QSettings reloaded(t.path, QSettings::IniFormat);
    const auto autoRoundTrip = HeatmapSettingsStore(reloaded).loadSensitivity(symbol);
    ASSERT_TRUE(autoRoundTrip);
    EXPECT_EQ(autoRoundTrip->origin, HeatmapSettingsStore::RangeOrigin::Auto);
    EXPECT_EQ(autoRoundTrip->fittedAtMs, t.store.loadSensitivity(symbol)->fittedAtMs);
    EXPECT_DOUBLE_EQ(autoRoundTrip->fittedAtPrice, 100'000);

    select("PEPE-USD");
    model.notePrice(symbol, 1e-5);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMin, 5e8);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMax, 5e11);
    EXPECT_FALSE(t.store.loadSensitivity(symbol));
    model.noteVisibleLiquidity(symbol, 1e9, 1e11);
    EXPECT_DOUBLE_EQ(t.store.loadSensitivity(symbol)->max, 1e11);
    EXPECT_FALSE(t.settings.contains("heatmap/main/sensitivityMin"));
    EXPECT_FALSE(t.settings.contains("heatmap/main/sensitivityMax"));
}

TEST(HeatmapSettingsModelTest, DragBeforeVisibleFitWinsAndMetadataRoundTrips) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    model.selectSymbol("DOGE-USD");
    model.notePrice("DOGE-USD", 0.06);
    ASSERT_TRUE(model.apply({{"sensitivityMin", 2}, {"sensitivityMax", 200}}, false).isEmpty());
    model.noteVisibleLiquidity("DOGE-USD", 1, 100);
    EXPECT_FALSE(t.store.loadSensitivity("DOGE-USD"));
    ASSERT_TRUE(model.apply({{"sensitivityMin", 2}, {"sensitivityMax", 200}}, true).isEmpty());
    const auto saved = t.store.loadSensitivity("DOGE-USD");
    ASSERT_TRUE(saved);
    EXPECT_DOUBLE_EQ(saved->min, 2);
    EXPECT_DOUBLE_EQ(saved->max, 200);
    EXPECT_EQ(saved->origin, HeatmapSettingsStore::RangeOrigin::User);
    EXPECT_GT(saved->fittedAtMs, 0);
    EXPECT_DOUBLE_EQ(saved->fittedAtPrice, 0.06);
    model.noteVisibleLiquidity("DOGE-USD", 3, 300);
    t.settings.sync();
    QSettings again(t.path, QSettings::IniFormat);
    const auto roundTrip = HeatmapSettingsStore(again).loadSensitivity("DOGE-USD");
    ASSERT_TRUE(roundTrip);
    EXPECT_DOUBLE_EQ(roundTrip->min, saved->min);
    EXPECT_DOUBLE_EQ(roundTrip->max, saved->max);
    EXPECT_EQ(roundTrip->origin, saved->origin);
    EXPECT_EQ(roundTrip->fittedAtMs, saved->fittedAtMs);
    EXPECT_DOUBLE_EQ(roundTrip->fittedAtPrice, saved->fittedAtPrice);
}

TEST(HeatmapSettingsModelTest, ChartControlsSeedEachSymbolsRangeFromItsOwnBookPrice) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    renderer.view()->setTimeframe(60'000);
    renderer.setActiveSymbol("BTC-USD");
    EXPECT_FALSE(model.settings().sensitivityReady);
    renderer.view()->controller().livePlacement().setLiveBookTop(99'990, 100'010);
    EXPECT_TRUE(model.settings().sensitivityReady);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMin, 0.05);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMax, 50);
    EXPECT_FALSE(t.store.loadSensitivity("BTC-USD"));
    controls.requestLiquidityRange(0.1, 100, true);
    EXPECT_DOUBLE_EQ(t.store.loadSensitivity("BTC-USD")->min, 0.1);

    renderer.setActiveSymbol("ETH-USD");
    EXPECT_FALSE(model.settings().sensitivityReady);
    renderer.view()->controller().livePlacement().setLiveBookTop(2'999, 3'001);
    EXPECT_TRUE(model.settings().sensitivityReady);
    EXPECT_NEAR(model.settings().sensitivityMin, 5.0 / 3.0, 1e-9);
    EXPECT_NEAR(model.settings().sensitivityMax, 5'000.0 / 3.0, 1e-6);
    EXPECT_FALSE(t.store.loadSensitivity("ETH-USD"));
    controls.requestLiquidityRange(2, 2000, true);
    renderer.view()->controller().livePlacement().setLiveBookTop(3'999, 4'001);
    ASSERT_TRUE(model.resetSensitivityToAuto().isEmpty());
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMin, 1.25);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMax, 1250);
    EXPECT_FALSE(t.store.loadSensitivity("ETH-USD"));
    renderer.setActiveSymbol("BTC-USD");
    EXPECT_TRUE(model.settings().sensitivityReady);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMin, 0.1);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMax, 100);
}

TEST(HeatmapSettingsModelTest, ChartControlsSaveTheCurrentCellQueryRange) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    renderer.setSize(QSizeF(640, 320));
    renderer.setHeatmapService(&lab::LabData::instance().service());
    renderer.setActiveSymbol("BTC-USD");
    renderer.view()->setTimeframe(int(minute));
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    renderer.view()->controller().livePlacement().setLiveBookTop(99'990, 100'010);
    ASSERT_TRUE(model.settings().sensitivityReady);
    renderer.view()->setAutoPriceScale(false);
    const heatmap::gpu::ViewWindow view{double(epoch + 2 * kHourMs), double(epoch + 2 * kHourMs + 10 * minute),
                                        100'000, 100'180};
    renderer.view()->setViewport(qint64(view.timeLoMs), qint64(view.timeHiMs), view.priceLo, view.priceHi);
    EXPECT_FALSE(t.store.loadSensitivity("BTC-USD"));
    ASSERT_TRUE(model.apply({{"manualTick", 100}}).isEmpty());
    auto *layer = renderer.gpuHeatmapLayer();
    ASSERT_TRUE(layer);
    std::optional<heatmap::HeatmapSettingsModel::VisibleLiquidity> sampled;
    QObject::connect(layer, &heatmap::gpu::HeatmapGpuLayer::visibleLiquiditySampled, &renderer,
                     [&](double lo, double hi) {
                         if (!sampled) sampled = heatmap::HeatmapSettingsModel::VisibleLiquidity{lo, hi};
                     });
    layer->setSurface(640, 320, 1);
    layer->setView(view, true);
    QElapsedTimer elapsed;
    elapsed.start();
    while (!t.store.loadSensitivity("BTC-USD") && elapsed.elapsed() < 10'000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (!layer->hasCurrentResolution()) continue;
        layer->chooseTickForView(view);
        QCoreApplication::sendPostedEvents(layer, QEvent::MetaCall);
        if (layer->tickUnits() == 100) {
            heatmap::gpu::HeatmapTileNode::Frame frame;
            layer->prepareFrame(frame, QRectF(0, 0, 640, 320), view);
        }
    }
    const auto saved = t.store.loadSensitivity("BTC-USD");
    ASSERT_TRUE(saved);
    ASSERT_TRUE(sampled);
    EXPECT_DOUBLE_EQ(saved->min, sampled->lo);
    EXPECT_DOUBLE_EQ(saved->max, sampled->hi);
    EXPECT_EQ(saved->origin, HeatmapSettingsStore::RangeOrigin::Auto);
    renderer.setHeatmapService(nullptr);
}

TEST(HeatmapSettingsModelTest, SnapshotOnlyViewPostsLabelsAndFitsWithoutBookOrTrade) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    renderer.setSize(QSizeF(640, 320));
    renderer.setHeatmapService(&lab::LabData::instance().service());
    renderer.setActiveSymbol("BTC-USD");
    renderer.view()->setTimeframe(int(minute));
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    ASSERT_TRUE(model.apply({{"manualTick", 100}}).isEmpty());
    renderer.view()->setAutoPriceScale(false);
    const heatmap::gpu::ViewWindow view{double(epoch + 2 * kHourMs), double(epoch + 2 * kHourMs + 10 * minute),
                                        100'000, 100'180};
    renderer.view()->setViewport(qint64(view.timeLoMs), qint64(view.timeHiMs), view.priceLo, view.priceHi);
    auto *layer = renderer.gpuHeatmapLayer();
    ASSERT_TRUE(layer);
    layer->setSurface(640, 320, 1);
    layer->setView(view, true);
    QElapsedTimer elapsed;
    elapsed.start();
    bool posted = false;
    while (!t.store.loadSensitivity("BTC-USD") && elapsed.elapsed() < 10'000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (!layer->hasCurrentResolution()) continue;
        layer->chooseTickForView(view);
        QCoreApplication::sendPostedEvents(layer, QEvent::MetaCall);
        if (layer->tickUnits() != 100) continue;
        heatmap::gpu::HeatmapTileNode::Frame frame;
        posted = layer->prepareFrame(frame, QRectF(0, 0, 640, 320), view) || posted;
    }
    EXPECT_TRUE(posted);
    const auto fitted = t.store.loadSensitivity("BTC-USD");
    ASSERT_TRUE(fitted);
    EXPECT_EQ(fitted->origin, HeatmapSettingsStore::RangeOrigin::Auto);
    EXPECT_GT(fitted->max, fitted->min);
}

TEST(HeatmapSettingsModelTest, RangeAppliedBeforeFirstSymbolStaysProcessOnly) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    ASSERT_TRUE(t.store.saveManualTick("BTC-USD", minute, 100));
    ASSERT_TRUE(model.apply({{"sensitivityMin", 0.001}, {"sensitivityMax", 1.0},
                             {"manualTick", 100}}, false).isEmpty());
    UnifiedGridRenderer renderer;
    renderer.setActiveSymbol("BTC-USD");
    renderer.view()->setTimeframe(int(minute));
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    EXPECT_TRUE(model.settings().sensitivityReady);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMin, 0.001);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMax, 1.0);
    ASSERT_TRUE(renderer.gpuHeatmapLayer());
    EXPECT_TRUE(renderer.gpuHeatmapLayer()->manualTickLocked());
    EXPECT_EQ(renderer.gpuHeatmapLayer()->manualTickUnits(), 100);
    EXPECT_FALSE(t.store.loadSensitivity("BTC-USD"));
}

TEST(HeatmapSettingsModelTest, BookPriceResolvesPendingRangeWithoutViewportChange) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    renderer.setActiveSymbol("BTC-USD");
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    ASSERT_FALSE(model.settings().sensitivityReady);
    const auto version = renderer.getViewState()->getViewportVersion();
    renderer.view()->controller().flags().priceKnown = true;
    renderer.view()->controller().flags().reseedPrice = false;
    renderer.view()->controller().livePlacement().setLiveBookTop(99'990, 100'010);
    EXPECT_EQ(renderer.getViewState()->getViewportVersion(), version);
    EXPECT_TRUE(model.settings().sensitivityReady);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMin, 0.05);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMax, 50);
    EXPECT_FALSE(t.store.loadSensitivity("BTC-USD"));
}

TEST(HeatmapSettingsModelTest, PendingRangeFrameLetsCellQuerySaveTheFirstFit) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    model.selectSymbol("BTC-USD");
    ASSERT_FALSE(model.settings().sensitivityReady);
    heatmap::gpu::HeatmapGpuLayer layer;
    layer.setSymbol("BTC-USD");
    layer.setTimeframeMs(minute);
    auto settings = model.settings();

    settings.manualTick = 100;
    layer.setSettings(settings, true);
    QObject::connect(&layer, &heatmap::gpu::HeatmapGpuLayer::visibleLiquiditySampled, &layer,
                     [&](double lo, double hi) { model.noteVisibleLiquidity("BTC-USD", lo, hi); });
    const heatmap::gpu::ViewWindow view{double(epoch + 2 * kHourMs), double(epoch + 2 * kHourMs + 10 * minute),
                                        100'000, 100'180};
    layer.setSurface(640, 320, 1);
    layer.setView(view, true);
    layer.setService(&lab::LabData::instance().service());
    layer.setActive(true);
    bool posted = false;
    QElapsedTimer elapsed;
    elapsed.start();
    while (!t.store.loadSensitivity("BTC-USD") && elapsed.elapsed() < 10'000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (!layer.hasCurrentResolution()) continue;
        layer.chooseTickForView(view);
        QCoreApplication::sendPostedEvents(&layer, QEvent::MetaCall);
        if (layer.tickUnits() != 100) continue;
        heatmap::gpu::HeatmapTileNode::Frame frame;
        posted = layer.prepareFrame(frame, QRectF(0, 0, 640, 320), view) || posted;
    }
    EXPECT_TRUE(posted);
    ASSERT_TRUE(t.store.loadSensitivity("BTC-USD"));
    EXPECT_EQ(t.store.loadSensitivity("BTC-USD")->origin, HeatmapSettingsStore::RangeOrigin::Auto);
    layer.setService(nullptr);
}

TEST(HeatmapSettingsModelTest, PendingRangeAtWideZoomPostsNoLabelQuery) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    model.selectSymbol("BTC-USD");
    heatmap::gpu::HeatmapGpuLayer layer;
    layer.setSymbol("BTC-USD");
    layer.setTimeframeMs(minute);
    auto settings = model.settings();

    settings.manualTick = 100;
    layer.setSettings(settings, true);
    const heatmap::gpu::ViewWindow view{double(epoch + 2 * kHourMs), double(epoch + 4 * kHourMs),
                                        99'940, 100'260}; // $1 rows of one pixel: the Manual tick draws
    layer.setSurface(640, 320, 1);
    layer.setView(view, true);
    layer.setService(&lab::LabData::instance().service());
    layer.setActive(true);
    QElapsedTimer elapsed;
    elapsed.start();
    while (!layer.hasCurrentResolution() && elapsed.elapsed() < 10'000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    ASSERT_TRUE(layer.hasCurrentResolution());
    layer.chooseTickForView(view);
    QCoreApplication::sendPostedEvents(&layer, QEvent::MetaCall);
    ASSERT_EQ(layer.tickUnits(), 100);
    heatmap::gpu::HeatmapTileNode::Frame frame;
    ASSERT_TRUE(layer.prepareFrame(frame, QRectF(0, 0, 640, 320), view));
    EXPECT_EQ(layer.labelCounters().posted, 0u);
    EXPECT_EQ(layer.postedLabelRequest().serial, 0u);
    EXPECT_FALSE(t.store.loadSensitivity("BTC-USD"));
    layer.setService(nullptr);
}

// A pending range (no saved range, no price yet) draws the default window scaled
// to the symbol's display scale (a product with a coarse size floor, as PEPE). The
// header handles show that window, so a drag starts where the picture is.
TEST(HeatmapSettingsModelTest, PendingRangeHandlesFollowTheDrawnScaleForNonBtcProducts) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    FakeChunkTransport *transport = nullptr;
    heatmap::HeatmapDataService service([&](QObject *) { return transport = new FakeChunkTransport; });
    UnifiedGridRenderer renderer;
    renderer.setSize(QSizeF(640, 320));
    renderer.setHeatmapService(&service);
    renderer.view()->setTimeframe(int(minute));
    renderer.setActiveSymbol("PEPE-USD");
    HeaderStripModel header;
    HeatmapChartControls controls(&model);
    controls.setHeader(&header);
    controls.setRenderer(&renderer);
    ASSERT_FALSE(model.settings().sensitivityReady);
    auto *layer = renderer.gpuHeatmapLayer();
    ASSERT_TRUE(layer);
    ASSERT_EQ(layer->symbol(), "PEPE-USD");

    protocol::chunkwire::Availability a;
    a.symbol = "PEPE-USD";
    a.chunkWireVersion = heatmap::kChunkWireVersion;
    protocol::chunkwire::SourceInfo source;
    source.id = heatmap::kChunkSources.front().id;
    source.latestGrid = protocol::chunkwire::GridInfo{};
    source.latestGrid->priceScale = 100;
    source.latestGrid->sizeFloor = 1.0;
    source.latestGrid->codesPerOctave = 819;
    const int64_t start = recording::kHmc2MinMs + 50 * heatmap::kDayMs;
    source.levels.push_back({heatmap::kMinuteMs, kHourMs, start + 3 * kHourMs, start, start + 3 * kHourMs - heatmap::kMinuteMs});
    a.sources.push_back(source);
    layer->setSurface(640, 320, 1);
    layer->setView({double(start), double(start + 10 * heatmap::kMinuteMs), 100, 102}, true);
    service.onData([&] { transport->goOnline(); transport->push(heatmap::ChunkAvailability{a}); });
    for (int i = 0; i < 50 && layer->displayScale().floor == recording::SizeScale{}.floor; ++i) {
        service.onData([] { QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall); });
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    }
    ASSERT_EQ(layer->displayScale().floor, heatmap::gpu::displaySizeScale(1.0).floor);
    ASSERT_FALSE(model.settings().sensitivityReady);
    const double factor = layer->displayScale().floor / recording::SizeScale{}.floor;
    ASSERT_GT(factor, 1.0);

    controls.syncNow();
    EXPECT_DOUBLE_EQ(header.liquidityRange().low(), 0.05 * factor);
    EXPECT_DOUBLE_EQ(header.liquidityRange().high(), 50 * factor);
    // Applying the handles as shown leaves the drawn window where it was.
    const auto drawn = layer->drawStyle();
    controls.requestLiquidityRange(header.liquidityRange().low(), header.liquidityRange().high(), false);
    ASSERT_TRUE(model.settings().sensitivityReady);
    EXPECT_FLOAT_EQ(layer->drawStyle().codeFloor, drawn.codeFloor);
    EXPECT_FLOAT_EQ(layer->drawStyle().codeRange, drawn.codeRange);
    controls.syncNow();
    EXPECT_DOUBLE_EQ(header.liquidityRange().low(), 0.05 * factor);
    EXPECT_DOUBLE_EQ(header.liquidityRange().high(), 50 * factor);
    renderer.setHeatmapService(nullptr);
}

TEST(CandleStyleTest, PhysicalWicksSnapAndDojiIsOnePixel) {
    for (double dpr : {1.0, 1.5, 2.0}) {
        for (double zoom : {0.8, 3.0, 17.0, 64.0}) {
            const double centre = 7.25 + zoom * 0.37;
            for (int width = 1; width <= 3; ++width) {
                const auto span = candle_pixels::stroke(centre, width, dpr);
                QSGGeometry geometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 6);
                auto *v = geometry.vertexDataAsColoredPoint2D();
                v[0].set(span.lo, 0, 1, 2, 3, 255);
                v[1].set(span.hi, 10, 1, 2, 3, 255);
                EXPECT_NEAR((v[1].x - v[0].x) * dpr, width, 1e-5);
                EXPECT_NEAR(v[0].x * dpr, std::round(v[0].x * dpr), 1e-5);
                EXPECT_NEAR(v[1].x * dpr, std::round(v[1].x * dpr), 1e-5);
                if (width == 1) EXPECT_NEAR((v[0].x + v[1].x) * dpr * 0.5 - 0.5,
                                             std::round((v[0].x + v[1].x) * dpr * 0.5 - 0.5), 1e-5);
            }
            const auto doji = candle_pixels::doji(12.37 + zoom, dpr);
            EXPECT_NEAR((doji.hi - doji.lo) * dpr, 1.0, 1e-5);
            EXPECT_NEAR(doji.lo * dpr, std::round(doji.lo * dpr), 1e-5);
        }
    }
}

TEST(CandleStyleTest, BodyUsesFractionAndCapWithMinimumHeight) {
    struct WidthCase { int columns, widthDpr1, widthDpr2; };
    for (double dpr : {1.0, 2.0}) {
        for (const auto [columns, widthDpr1, widthDpr2] : {
                WidthCase{1, 1, 1}, {2, 2, 2}, {3, 1, 1}, {4, 2, 2},
                {10, 8, 8}, {11, 9, 9}, {12, 10, 10}, {15, 13, 13}, {32, 27, 27}, {60, 51, 51}}) {
            SCOPED_TRACE(::testing::Message() << "C=" << columns << " dpr=" << dpr);
            const int width = dpr == 1 ? widthDpr1 : widthDpr2;
            const int inset = (columns - width) / 2;
            const auto b = candle_pixels::body(11 / dpr, (11 + columns) / dpr, 20.2 / dpr, 20.3 / dpr, dpr);
            EXPECT_FLOAT_EQ(b.x.lo * dpr, 11 + inset);
            EXPECT_FLOAT_EQ(b.x.hi * dpr, 11 + inset + width);
            EXPECT_FLOAT_EQ((b.x.hi - b.x.lo) * dpr, width);
            EXPECT_GE(inset, columns >= 3 ? 1 : 0);
            EXPECT_LE(std::abs((b.x.lo + b.x.hi) * dpr * 0.5 - (11 + columns * 0.5)), 0.5);
            EXPECT_FLOAT_EQ((b.y.hi - b.y.lo) * dpr, std::lround(1.5 * dpr));
            EXPECT_FLOAT_EQ(b.y.lo * dpr, std::floor(b.y.lo * dpr));
            EXPECT_FLOAT_EQ(b.y.hi * dpr, std::floor(b.y.hi * dpr));
            const auto tall = candle_pixels::body(11 / dpr, (11 + columns) / dpr, 17.2 / dpr, 23.1 / dpr, dpr);
            EXPECT_FLOAT_EQ(tall.y.lo * dpr, 17);
            EXPECT_FLOAT_EQ(tall.y.hi * dpr, 24);
            const auto bearish = candle_pixels::body(11 / dpr, (11 + columns) / dpr, 23.1 / dpr, 17.2 / dpr, dpr);
            EXPECT_FLOAT_EQ(bearish.y.lo, tall.y.lo);
            EXPECT_FLOAT_EQ(bearish.y.hi, tall.y.hi);
            const auto doji = candle_pixels::body(11 / dpr, (11 + columns) / dpr, 20.2 / dpr, 20.2 / dpr, dpr);
            EXPECT_FLOAT_EQ(doji.y.lo * dpr, 20);
            EXPECT_FLOAT_EQ(doji.y.hi * dpr, 21);
        }
    }
}

TEST(CandleStyleTest, WideBodiesScaleAndSmallRestWidthsStayUnchanged) {
    for (double dpr : {1.0, 2.0}) {
        for (int columns = 1; columns <= 14; ++columns) {
            const int oldWidth = std::max(1, columns - (columns >= 3 ? 2 : 0));
            const auto b = candle_pixels::body(0, columns / dpr, 10, 20, dpr);
            EXPECT_NEAR((b.x.hi - b.x.lo) * dpr, oldWidth, 1e-5) << columns;
        }
    }
    const auto atHundred = candle_pixels::body(0, 100, 10, 20, 1);
    const auto atSixty = candle_pixels::body(0, 60, 10, 20, 1);
    const auto retina = candle_pixels::body(0, 100, 10, 20, 2);
    EXPECT_FLOAT_EQ(atHundred.x.hi - atHundred.x.lo, 71);
    EXPECT_FLOAT_EQ(atSixty.x.hi - atSixty.x.lo, 51);
    EXPECT_FLOAT_EQ((retina.x.hi - retina.x.lo) * 2, 142);
    const auto narrow = candle_pixels::body(0, 100, 10, 20, 1, true, true, 0.3, 120);
    EXPECT_FLOAT_EQ(narrow.x.hi - narrow.x.lo, 30);
    for (double dpr : {1.0, 1.25, 1.5, 2.0}) {
        const auto spine = candle_pixels::footprintSpine(10, dpr, true);
        EXPECT_NEAR(spine.hi - spine.lo, 8, 1e-5);
        EXPECT_NEAR(spine.lo * dpr, std::round(11 * dpr), 1e-5);
        for (int pixels : {1, 2, 3}) {
            const auto wick = candle_pixels::wick(spine, pixels, dpr, true);
            EXPECT_NEAR((wick.hi - wick.lo) * dpr, pixels, 1e-5);
            EXPECT_NEAR((wick.hi + wick.lo) * dpr / 2, (spine.hi + spine.lo) * dpr / 2, .50001);
        }
    }
}

TEST(CandleStyleTest, BodySettingsApplyAtSmallColumnsWithoutZoomInShrinkage) {
    for (double dpr : {1.0, 2.0}) {
        for (double fraction : {0.3, 0.5, 0.85, 1.0}) {
            for (int maxBody : {5, 71, 120}) {
                double previousSnapped = 0, previousFree = 0;
                // C2 -> C3 intentionally narrows under the preserved one-pixel-per-side gap rule.
                for (int columns = 3; columns <= 120; ++columns) {
                    const auto snapped = candle_pixels::body(0, columns / dpr, 10, 20, dpr,
                                                               true, true, fraction, maxBody);
                    const auto free = candle_pixels::body(0, columns / dpr, 10, 20, dpr,
                                                            false, true, fraction, maxBody);
                    const double snappedWidth = (snapped.x.hi - snapped.x.lo) * dpr;
                    const double freeWidth = (free.x.hi - free.x.lo) * dpr;
                    SCOPED_TRACE(::testing::Message() << "C=" << columns << " dpr=" << dpr
                                                      << " f=" << fraction << " max=" << maxBody);
                    EXPECT_GE(snappedWidth + 1e-4, previousSnapped);
                    EXPECT_GE(freeWidth + 1e-4, previousFree);
                    previousSnapped = snappedWidth;
                    previousFree = freeWidth;
                }
            }
        }
    }
    const auto capped = candle_pixels::body(0, 10, 10, 20, 1, true, true, 0.85, 5);
    const auto cappedFree = candle_pixels::body(0, 10, 10, 20, 1, false, true, 0.85, 5);
    EXPECT_FLOAT_EQ(capped.x.hi - capped.x.lo, 5);
    EXPECT_FLOAT_EQ(cappedFree.x.hi - cappedFree.x.lo, 5);
    const auto fractional = candle_pixels::body(0, 10, 10, 20, 1, true, true, 0.3, 120);
    EXPECT_FLOAT_EQ(fractional.x.hi - fractional.x.lo, 3);
}

// Exercise the actual overlay vertex submission without a QRhi/Metal device.
class CandleFrameProvider : public UnifiedGridRenderer {
public:
    MappingFrameContext frame;
    MappingFrameContext currentFrameContext() const override { return frame; }
};
class CandleGeometryItem : public CandlestickOverlayItem {
public:
    using CandlestickOverlayItem::updatePaintNode;
};

TEST(CandleStyleTest, DeletedMappingProviderClearsOverlayBeforeNextPaint) {
    CandleGeometryItem item;
    item.setTimeframeMs(60'000);
    auto* provider = new CandleFrameProvider;
    item.setMappingProvider(provider);
    QSignalSpy changed(&item, &CandlestickOverlayItem::mappingProviderChanged);
    delete provider;
    EXPECT_EQ(item.mappingProvider(), nullptr);
    EXPECT_EQ(changed.count(), 1);
    QSGNode* node = item.updatePaintNode(nullptr, nullptr);
    ASSERT_NE(node, nullptr);
    node = item.updatePaintNode(node, nullptr);
    delete node;
}

TEST(CandleStyleTest, SubmittedBodiesMatchRasterEdgesAtRestAndDuringGlide) {
    CandleFrameProvider provider;
    CandleGeometryItem item;
    CandleSeriesBuffer buffer;
    constexpr qint64 tf = 60'000, time = 600'000;
    buffer.applyHistory("BTC-USD", 60000, {{time, time + tf, 104, 111, 98, 108, 1, true, 0, false}});
    item.setSize({640, 320});
    item.setMappingProvider(&provider);
    item.setCandleBuffer(&buffer);
    item.setSymbol("BTC-USD");
    item.setTimeframeMs(60000);
    QSGNode* root = nullptr;
    const auto submit = [&](const chart_raster::RasterCamera& camera) {
        auto& f = provider.frame;
        f.raster = camera;
        f.mapping = chart_raster::toMapping(camera);
        f.viewportValid = true;
        f.surfaceDpr = camera.dpr;
        f.viewportTimeStart = std::floor(camera.drawnStartMs);
        f.viewportTimeEnd = std::ceil(camera.drawnEndMs);
        root = item.updatePaintNode(root, nullptr);
        const auto* g = static_cast<QSGGeometryNode*>(root->lastChild())->geometry();
        EXPECT_EQ(g->vertexCount(), 6);
        return g->vertexCount() == 6 ? g->vertexDataAsColoredPoint2D() : nullptr;
    };
    for (double dpr : {1.0, 2.0}) {
        for (int columns : {1, 2, 3, 4, 5, 8, 10, 11, 12, 15, 20, 32, 60}) {
            SCOPED_TRACE(::testing::Message() << "C=" << columns << " dpr=" << dpr);
            chart_raster::RasterInputs in;
            in.timeStart = time - tf + tf / 3;
            in.timeEnd = in.timeStart + std::llround(640 * dpr * tf / columns);
            in.minPrice = 96;
            in.maxPrice = 112;
            in.tfMs = tf;
            in.tick = 1;
            in.itemWidthLogical = 640;
            in.itemHeightLogical = 320;
            in.dpr = dpr;
            in.anchorFracX = 0;
            in.dragLogicalPx = {0.3 / dpr, 0.3 / dpr};
            const auto rest = chart_raster::computeRaster(in, {});
            ASSERT_EQ(rest.colPx, columns);
            const auto* v = submit(rest);
            ASSERT_NE(v, nullptr);
            const double gap = columns >= 3 ? 1.0 : 0.0;
            const double width = std::max(1.0, std::min({columns - 2 * gap,
                double(std::lround(columns * candle_pixels::kCandleBodyFraction)),
                double(std::lround(candle_pixels::kCandleMaxBodyLogicalPx * dpr))}));
            const double inset = std::floor((columns - width) * 0.5);
            EXPECT_NEAR(v[0].x * dpr, rest.xDev(time) + inset, 1e-5);
            EXPECT_NEAR(v[2].x * dpr, rest.xDev(time) + inset + width, 1e-5);
            EXPECT_NEAR(v[0].y * dpr, rest.yDev(108), 1e-5);
            EXPECT_NEAR(v[1].y * dpr, rest.yDev(104), 1e-5);
            const std::vector<QPointF> restVertices{{v[0].x, v[0].y}, {v[2].x, v[1].y}};
            const auto* wick = static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexDataAsColoredPoint2D();
            const double bodyCentre = (v[0].x + v[2].x) * 0.5;
            const auto expectedWick = candle_pixels::stroke(bodyCentre, 1, dpr);
            EXPECT_FLOAT_EQ(wick[0].x, expectedWick.lo);
            EXPECT_FLOAT_EQ(wick[2].x, expectedWick.hi);
            EXPECT_NEAR((wick[0].x + wick[2].x) * dpr * 0.5 - bodyCentre * dpr,
                        int(width) % 2 == 0 ? 0.5 : 0.0, 1e-5);
            if (columns == 60 && dpr == 1) {
                auto* footprint = provider.footprintPresentation();
                footprint->enabled = true;
                footprint->spineCandles = true;
                footprint->coverage.tick = rest.tick;
                footprint->coverage.timeframeMs = rest.tfMs;
                footprint->coverage.bars[0] = {double(time), double(time + tf), 98, 111};
                footprint->coverage.barCount = 1;
                ++footprint->coverage.revision;
                const auto* spine = submit(rest);
                ASSERT_NE(spine, nullptr);
                EXPECT_NEAR(spine[0].x, rest.xDev(time) + 1, 1e-5);
                EXPECT_NEAR(spine[2].x - spine[0].x, 8, 1e-5);
                footprint->enabled = false;
                footprint->coverage.barCount = 0;
                ++footprint->coverage.revision;
                v = submit(rest);
                ASSERT_NE(v, nullptr);
            }
            auto fromInput = in;
            fromInput.timeEnd = fromInput.timeStart + std::llround(640 * dpr * tf / (columns + 3));
            fromInput.maxPrice = 117.3;
            const auto from = chart_raster::computeRaster(fromInput, {});
            const auto mid = chart_raster::glideRaster(from, rest, time, 106, 0.47);
            ASSERT_TRUE(mid.free);
            ASSERT_FALSE(candle_pixels::axisSnap(mid).x);
            v = submit(mid);
            ASSERT_NE(v, nullptr);
            const double gapF = std::clamp(mid.colPxF - 2.0, 0.0, 1.0);
            const double c = mid.colPxF;
            const double glideWidth = std::max(1.0, std::min({c - 2.0 * gapF,
                std::max(candle_pixels::kCandleBodyFraction * c, std::min(c, 2.0)),
                candle_pixels::kCandleMaxBodyLogicalPx * dpr}));
            EXPECT_NEAR(v[0].x * dpr, mid.xDev(time + tf * 0.5) - glideWidth * 0.5, 1e-4);
            EXPECT_NEAR(v[2].x * dpr, mid.xDev(time + tf * 0.5) + glideWidth * 0.5, 1e-4);
            wick = static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexDataAsColoredPoint2D();
            EXPECT_NEAR((wick[0].x + wick[2].x) * dpr * 0.5, mid.xDev(time + tf * 0.5), 1e-4);
            EXPECT_NEAR(v[0].y * dpr, mid.yDev(108), 1e-4);
            EXPECT_NEAR(v[1].y * dpr, mid.yDev(104), 1e-4);
            const auto timeMid = chart_raster::composeAxes(mid, true, rest, false, rest);
            v = submit(timeMid);
            ASSERT_NE(v, nullptr);
            EXPECT_NEAR(v[0].x * dpr, timeMid.xDev(time + tf * 0.5) - glideWidth * 0.5, 1e-4);
            EXPECT_NEAR(v[2].x * dpr, timeMid.xDev(time + tf * 0.5) + glideWidth * 0.5, 1e-4);
            EXPECT_DOUBLE_EQ(v[0].y, restVertices[0].y());
            EXPECT_DOUBLE_EQ(v[1].y, restVertices[1].y());
            const auto landed = chart_raster::glideRaster(from, rest, time, 106, 1.0);
            ASSERT_FALSE(landed.free);
            v = submit(landed);
            ASSERT_NE(v, nullptr);
            EXPECT_EQ(QPointF(v[0].x, v[0].y), restVertices[0]);
            EXPECT_EQ(QPointF(v[2].x, v[1].y), restVertices[1]);
        }
    }
    delete root;
}

TEST(CandleStyleTest, TranslucentBodiesSubmitPremultipliedColour) {
    // QSGVertexColorMaterial blends One, OneMinusSrcAlpha: a translucent body must
    // carry round(rgb * alpha / 255), or its full RGB adds to the heatmap under it.
    CandleFrameProvider provider;
    CandleGeometryItem item;
    CandleSeriesBuffer buffer;
    constexpr qint64 tf = 60'000, time = 600'000;
    buffer.applyHistory("BTC-USD", 60000, {{time, time + tf, 104, 111, 98, 108, 1, true, 0, false},
                                           {time + tf, time + 2 * tf, 108, 112, 100, 102, 1, true, 0, false}});
    item.setSize({640, 320});
    item.setMappingProvider(&provider);
    item.setCandleBuffer(&buffer);
    item.setSymbol("BTC-USD");
    item.setTimeframeMs(60000);
    item.setUpColor(QColor(46, 189, 133));
    item.setDownColor(QColor(246, 70, 93));
    item.setBodyOpacity(0.5);
    ASSERT_EQ(candle_pixels::bodyAlpha(0.5), 128);
    chart_raster::RasterInputs in;
    in.timeStart = time - tf;
    in.timeEnd = time + 3 * tf;
    in.minPrice = 96;
    in.maxPrice = 114;
    in.tfMs = tf;
    in.tick = 1;
    in.itemWidthLogical = 640;
    in.itemHeightLogical = 320;
    in.dpr = 1;
    const auto raster = chart_raster::computeRaster(in, {});
    auto& f = provider.frame;
    f.raster = raster;
    f.mapping = chart_raster::toMapping(raster);
    f.viewportValid = true;
    f.surfaceDpr = 1;
    f.viewportTimeStart = std::floor(raster.drawnStartMs);
    f.viewportTimeEnd = std::ceil(raster.drawnEndMs);
    const auto rgba = [](const QSGGeometry::ColoredPoint2D& v) {
        return std::array<int, 4>{v.r, v.g, v.b, v.a};
    };
    const auto vertices = [](QSGNode* node) {
        return static_cast<QSGGeometryNode*>(node)->geometry()->vertexDataAsColoredPoint2D();
    };
    const std::array<int, 4> up{23, 95, 67, 128}, down{123, 35, 47, 128};
    QSGNode* root = item.updatePaintNode(nullptr, nullptr);
    ASSERT_EQ(static_cast<QSGGeometryNode*>(root->lastChild())->geometry()->vertexCount(), 12);
    EXPECT_EQ(rgba(vertices(root->lastChild())[0]), up);
    EXPECT_EQ(rgba(vertices(root->lastChild())[6]), down);
    // Wicks stay opaque, so their colour is the straight one.
    EXPECT_EQ(rgba(vertices(root->firstChild())[0]), (std::array<int, 4>{46, 189, 133, 255}));
    EXPECT_EQ(rgba(vertices(root->firstChild())[6]), (std::array<int, 4>{246, 70, 93, 255}));
    item.setCandleStyle(2);
    root = item.updatePaintNode(root, nullptr);
    ASSERT_EQ(static_cast<QSGGeometryNode*>(root->lastChild())->geometry()->vertexCount(), 6);
    EXPECT_EQ(rgba(vertices(root->lastChild())[0]), up);
    delete root;
}

TEST(CandleStyleTest, BodyWidthIsContinuousDuringTimeGlide) {
    for (double dpr : {1.0, 2.0}) {
        constexpr double left = 11.31;
        const auto sample = [&](double c) {
            return candle_pixels::body(left / dpr, (left + c) / dpr, 17.2 / dpr, 23.1 / dpr, dpr, false, true);
        };
        const auto atTwo = sample(2.0);
        const auto restTwo = candle_pixels::body(left / dpr, (left + 2.0) / dpr,
                                                 17.2 / dpr, 23.1 / dpr, dpr, true, true);
        EXPECT_NEAR((atTwo.x.hi - atTwo.x.lo) * dpr,
                    (restTwo.x.hi - restTwo.x.lo) * dpr, 1e-5)
            << "C2 has no gap in either the continuous or rest frame";
        for (double columns : {1.0, 2.0, 2.001, 2.7, 3.0, 3.01, 14.7, 15.0, 15.01, 27.7, 28.0, 28.01, 32.37, 60.2}) {
            SCOPED_TRACE(::testing::Message() << "C=" << columns << " dpr=" << dpr);
            const auto b = sample(columns);
            const double gapF = std::clamp(columns - 2.0, 0.0, 1.0);
            const double width = std::max(1.0, std::min({columns - 2.0 * gapF,
                std::max(columns * candle_pixels::kCandleBodyFraction, std::min(columns, 2.0)),
                candle_pixels::kCandleMaxBodyLogicalPx * dpr}));
            EXPECT_NEAR(b.x.lo * dpr, left + (columns - width) * 0.5, 1e-5);
            EXPECT_NEAR(b.x.hi * dpr, left + (columns + width) * 0.5, 1e-5);
            EXPECT_FLOAT_EQ(b.y.lo * dpr, 17);
            EXPECT_FLOAT_EQ(b.y.hi * dpr, 24);
            const auto next = sample(columns + 0.001);
            EXPECT_LE(std::abs(next.x.lo - b.x.lo) * dpr, 0.00101);
            EXPECT_LE(std::abs(next.x.hi - b.x.hi) * dpr, 0.00101);
        }
    }
}

TEST(CandleStyleTest, SmallColumnWidthsMatchWhenTimeAxisLands) {
    for (double dpr : {1.0, 2.0}) {
        for (double fraction : {0.85, 0.3}) {
            for (int columns : {1, 2, 3}) {
                SCOPED_TRACE(::testing::Message() << "C=" << columns << " dpr=" << dpr
                                                  << " f=" << fraction);
                const double left = 11.31 / dpr;
                const double right = (11.31 + columns) / dpr;
                const auto free = candle_pixels::body(left, right, 10, 20, dpr,
                                                       false, true, fraction, 71);
                const auto rest = candle_pixels::body(left, right, 10, 20, dpr,
                                                       true, true, fraction, 71);
                EXPECT_NEAR((free.x.hi - free.x.lo) * dpr,
                            (rest.x.hi - rest.x.lo) * dpr, 1e-5);
            }
        }
    }
}

// One scene session of the profile layer's TPO look: occupied base rows per period below
// the scene's top row, the session's remaining periods empty.
std::shared_ptr<TpoOverlayRenderer::SessionInput> sceneSession(qint64 start, qint64 end, qint64 period,
                                                               std::vector<std::vector<int>> rows) {
    auto session = std::make_shared<TpoOverlayRenderer::SessionInput>();
    session->startMs = start;
    session->endMs = end;
    session->periodMs = period;
    session->rowsByPeriod = std::move(rows);
    session->rowsByPeriod.resize(size_t((end - start) / period));
    session->version = 1;
    return session;
}

// Run the renderer's retained scene graph geometry on the CPU. The independent
// profile tick and non-bucket session/period times exercise fractional local
// edges even when the chart camera itself is at rest.
void checkTpoPixelGeometry(bool timeFree, bool priceFree, bool hold = false) {
    for (double dpr : {1.0, 1.25, 1.5, 2.0}) {
        {
            SCOPED_TRACE(::testing::Message() << "dpr=" << dpr << " time=" << timeFree << " price=" << priceFree
                                              << " hold=" << hold);
            TpoOverlayRenderer renderer;
            TpoOverlayRenderer::Style style;
            style.rowPx = 4;
            renderer.setStyle(style);
            constexpr qint64 tf = 60'000, start = 600'123, period = 73'111;
            constexpr double tradeTick = 0.7324;
            const std::vector<std::vector<int>> rows{{0, 3}, {0, 2}};
            // Twenty periods: the squares keep their period width beside the histogram slot.
            renderer.setScene({tradeTick, 150, {sceneSession(start, start + 20 * period, period, rows)}});
            chart_raster::RasterInputs in;
            in.timeStart = 560'000;
            in.timeEnd = in.timeStart + 32 * tf;
            in.minPrice = 96;
            in.maxPrice = 112;
            in.tfMs = tf;
            in.tick = 1;
            in.itemWidthLogical = 640;
            in.itemHeightLogical = 320;
            in.dpr = dpr;
            in.anchorFracX = 0;
            const auto rest = chart_raster::computeRaster(in, {});
            auto fromInput = in;
            fromInput.timeEnd += 5 * tf;
            fromInput.maxPrice += 1.3;
            const auto from = chart_raster::computeRaster(fromInput, {});
            const auto mid = hold ? rest : chart_raster::glideRaster(from, rest, start, 108, 0.47);
            const auto camera = chart_raster::composeAxes(mid, timeFree, mid, priceFree, rest);
            ASSERT_EQ(camera.free, timeFree || priceFree);
            const bool snapX = !timeFree || hold, snapY = !priceFree || hold;
            const auto snap = candle_pixels::axisSnap(camera);
            EXPECT_EQ(snap.x, snapX);
            EXPECT_EQ(snap.y, snapY);
            if (timeFree && !hold) EXPECT_NE(camera.drawnStartMs, std::floor(camera.drawnStartMs));
            QQuickWindow window;
            ChartTextAtlas atlas; // text disabled: no texture or GPU required
            QSGNode root;
            const QRectF surface(0, 0, 640, 320);
            renderer.render(&window, &root, true, atlas, false, rest, dpr, true, true, surface);
            const auto nodes = renderer.sessionNodesForTest(start);
            ASSERT_TRUE(nodes.cells && nodes.cellGeometry && nodes.levels && nodes.levelGeometry);
            const QSGTransformNode* transform = nodes.cells;
            const QSGTransformNode* levelTransform = nodes.levels;
            const QSGGeometry* geometry = nodes.cellGeometry->geometry();
            const QSGGeometry* levels = nodes.levelGeometry->geometry();
            const void* storage = geometry->vertexData();
            tpo::ProfileRows profile;
            profile.build(rows, 150, 1);
            const int liveVertices = profile.totalTpos() * 6;
            const auto snapshot = [&] {
                std::vector<QPointF> result;
                const auto* v = geometry->vertexDataAsColoredPoint2D();
                for (int i = 0; i < liveVertices; ++i)
                    result.push_back(transform->matrix().map(QPointF(v[i].x, v[i].y)));
                return result;
            };
            const auto restVertices = snapshot();
            renderer.render(&window, &root, true, atlas, false, camera, dpr, snap.x, snap.y, surface);
            ASSERT_EQ(geometry->vertexData(), storage) << "reuse the warmed geometry through the glide";
            const auto mapping = chart_raster::toMapping(camera);
            const auto edge = [&](double value, bool snapAxis) { return snapAxis ? std::round(value * dpr) / dpr : value; };
            const double basePx = tradeTick * camera.pxPerPrice() / dpr;
            const double periodPx = period * camera.pxPerMs() / dpr;
            const double cellW = periodPx;
            const double tx = edge(mapping.timeToScreenX(start), snapX);
            // Use the absolute trade-bin anchor that the renderer projects;
            // the decimal gridTop can differ by an ulp at a rounding tie.
            const double ty = edge(mapping.priceToScreenY(150 * tradeTick), snapY);
            EXPECT_NEAR(transform->matrix()(0, 3), tx, 1e-5);
            EXPECT_NEAR(transform->matrix()(1, 3), ty, 1e-5);
            const auto* v = geometry->vertexDataAsColoredPoint2D();
            const auto checkQuad = [&](int index, double left, double top, double right, double bottom) {
                EXPECT_NEAR(v[index].x, edge(left, snapX), 1e-5);
                EXPECT_NEAR(v[index].y, edge(top, snapY), 1e-5);
                EXPECT_NEAR(v[index+1].x, edge(right, snapX), 1e-5);
                EXPECT_NEAR(v[index+2].y, edge(bottom, snapY), 1e-5);
            };
            int written = 0;
            {
                // The POC line sits under the cells on the POC row's centre, across the profile.
                const double centre = (150 - (profile.minGroup() + profile.valueArea().poc + 1)) * basePx + basePx * 0.5;
                const auto* line = levels->vertexDataAsColoredPoint2D();
                EXPECT_NEAR(levelTransform->matrix()(1, 3), ty, 1e-5);
                EXPECT_EQ(line[0].x, 0.0f);
                EXPECT_GT(line[1].x, 0.0f);
                EXPECT_LE(line[0].y, centre + 1.0);
                EXPECT_GE(line[2].y, centre - 1.0);
                EXPECT_LT(line[2].y - line[0].y, 1.5);
            }
            for (int row = 0; row < profile.rows(); ++row) {
                const double top = (150 - (profile.minGroup() + row + 1)) * basePx;
                int k = 0;
                profile.forEachPeriod(row, [&](int) {
                    const double left = k * cellW;
                    checkQuad(written, left, top, left + cellW - 1, top + basePx - 1);
                    written += 6;
                    ++k;
                });
            }
            ASSERT_EQ(written, liveVertices);
            for (const auto& point : snapshot()) {
                if (snapX) EXPECT_NEAR(point.x() * dpr, std::round(point.x() * dpr), 1e-4);
                if (snapY) EXPECT_NEAR(point.y() * dpr, std::round(point.y() * dpr), 1e-4);
            }
            if (timeFree || priceFree) {
                const auto landing = chart_raster::glideRaster(from, rest, start, 108, 1.0);
                ASSERT_FALSE(landing.free);
                renderer.render(&window, &root, true, atlas, false, landing, dpr, true, true, surface);
                EXPECT_EQ(snapshot(), restVertices) << "landing geometry equals the initial rest geometry";
                EXPECT_EQ(geometry->vertexData(), storage);
            }
        }
    }
}

TEST(TpoPixelGeometry, SnapsTranslationsAndCellEdgesAtRest) { checkTpoPixelGeometry(false, false); }
TEST(TpoPixelGeometry, KeepsFractionalGlideMappingAndLandsOnRestGeometry) { checkTpoPixelGeometry(true, true); }

// Actual candle submission for the two composed-axis cases. Expectations
// classify the axis under test independently of the production snap helper.
void checkIndependentAxisGeometry(bool timeFree) {
    for (double dpr : {1.0, 1.25, 1.5, 2.0}) {
        chart_raster::RasterInputs in;
        in.timeStart = 560'000;
        in.timeEnd = in.timeStart + 32 * 60'000;
        in.minPrice = 96;
        in.maxPrice = 112;
        in.tfMs = 60'000;
        in.tick = 1;
        in.itemWidthLogical = 640;
        in.itemHeightLogical = 320;
        in.dpr = dpr;
        in.anchorFracX = 0;
        const auto rest = chart_raster::computeRaster(in, {});
        auto fromInput = in;
        fromInput.timeEnd += 5 * 60'000;
        fromInput.maxPrice += 1.3;
        const auto from = chart_raster::computeRaster(fromInput, {});
        const auto mid = chart_raster::glideRaster(from, rest, 600'123, 108, 0.47);
        const auto camera = timeFree ? chart_raster::composeAxes(mid, true, rest, false, rest)
                                    : chart_raster::composeAxes(rest, false, mid, true, rest);
        const auto snap = candle_pixels::axisSnap(camera);
        ASSERT_TRUE(camera.free);
        EXPECT_EQ(snap.x, !timeFree);
        EXPECT_EQ(snap.y, timeFree);
        const auto mapping = chart_raster::toMapping(camera);
        const auto restMapping = chart_raster::toMapping(rest);
        for (double close : {108.37, 104.231, 104.23}) {
            SCOPED_TRACE(::testing::Message() << "dpr=" << dpr << " time=" << timeFree << " close=" << close);
            constexpr qint64 bucket = 600'000;
            constexpr double open = 104.23;
            CandleFrameProvider provider;
            provider.frame.raster = camera;
            provider.frame.mapping = mapping;
            provider.frame.surfaceDpr = dpr;
            provider.frame.viewportValid = true;
            provider.frame.viewportTimeStart = in.timeStart;
            provider.frame.viewportTimeEnd = in.timeEnd;
            CandleSeriesBuffer buffer;
            buffer.applyHistory("BTC-USD", 60000, {{bucket, bucket + 60'000, open, 111, 98, close, 1, true, 0, false}});
            CandleGeometryItem item;
            item.setSize({640, 320});
            item.setMappingProvider(&provider);
            item.setCandleBuffer(&buffer);
            item.setSymbol("BTC-USD");
            item.setTimeframeMs(60000);
            std::unique_ptr<QSGNode> root(item.updatePaintNode(nullptr, nullptr));
            const auto* geometry = static_cast<QSGGeometryNode*>(root->lastChild())->geometry();
            ASSERT_EQ(geometry->vertexCount(), 6);
            const auto* v = geometry->vertexDataAsColoredPoint2D();
            const auto expected = candle_pixels::body(mapping.timeToScreenX(bucket), mapping.timeToScreenX(bucket + 60'000),
                mapping.priceToScreenY(open), mapping.priceToScreenY(close), dpr, !timeFree, timeFree);
            EXPECT_FLOAT_EQ(v[0].x, expected.x.lo);
            EXPECT_FLOAT_EQ(v[2].x, expected.x.hi);
            EXPECT_FLOAT_EQ(v[0].y, expected.y.lo);
            EXPECT_FLOAT_EQ(v[1].y, expected.y.hi);
            const auto atRest = candle_pixels::body(restMapping.timeToScreenX(bucket), restMapping.timeToScreenX(bucket + 60'000),
                restMapping.priceToScreenY(open), restMapping.priceToScreenY(close), dpr);
            if (timeFree) {
                EXPECT_FLOAT_EQ(v[0].y, atRest.y.lo);
                EXPECT_FLOAT_EQ(v[1].y, atRest.y.hi);
            } else {
                EXPECT_FLOAT_EQ(v[0].x, atRest.x.lo);
                EXPECT_FLOAT_EQ(v[2].x, atRest.x.hi);
            }
        }
    }
}
TEST(PixelAxisGeometry, TimeOnlyGlideKeepsPriceGeometrySnapped) {
    checkIndependentAxisGeometry(true);
    checkTpoPixelGeometry(true, false);
}
TEST(PixelAxisGeometry, PriceOnlyGlideKeepsTimeGeometrySnapped) {
    checkIndependentAxisGeometry(false);
    checkTpoPixelGeometry(false, true);
}
TEST(TpoPixelGeometry, HeldEndCameraKeepsBothAxesSnapped) { checkTpoPixelGeometry(true, true, true); }

TEST(TpoPixelGeometry, MinimumCellIsOneDevicePixelAtFractionalDpr) {
    for (double dpr : {1.25, 1.5}) {
        TpoOverlayRenderer renderer;
        TpoOverlayRenderer::Style style;
        style.rowPx = 4;
        renderer.setStyle(style);
        renderer.setScene({0.7324, 150, {sceneSession(600'123, 600'125, 1, {{0}, {0}})}});
        chart_raster::RasterInputs in;
        in.timeStart = 560'000;
        in.timeEnd = in.timeStart + 32 * 60'000;
        in.minPrice = 96;
        in.maxPrice = 112;
        in.tfMs = 60'000;
        in.tick = 1;
        in.itemWidthLogical = 640;
        in.itemHeightLogical = 320;
        in.dpr = dpr;
        const auto camera = chart_raster::computeRaster(in, {});
        QQuickWindow window;
        ChartTextAtlas atlas;
        QSGNode root;
        renderer.render(&window, &root, true, atlas, false, camera, dpr, true, true, {0, 0, 640, 320});
        // The two-period session is narrower than the split gap. It has no
        // space for cells and must not force two overlapping minimum widths.
        const auto tiny = renderer.sessionNodesForTest(600'123);
        ASSERT_TRUE(tiny.cellGeometry);
        EXPECT_EQ(tiny.cellGeometry->geometry()->vertexCount(), 0);

        // Give each occupied period one logical pixel before device snapping.
        renderer.setScene({0.7324, 150, {sceneSession(700'123, 760'123, 3000, {{0}, {0}})}});
        renderer.render(&window, &root, true, atlas, false, camera, dpr, true, true, {0, 0, 640, 320});
        const auto nodes = renderer.sessionNodesForTest(700'123);
        ASSERT_TRUE(nodes.cellGeometry);
        const auto* geometry = nodes.cellGeometry->geometry();
        ASSERT_GE(geometry->vertexCount(), 12);
        const auto* v = geometry->vertexDataAsColoredPoint2D();
        int onePixelCells = 0;
        for (int k = 0; k < 2; ++k) {
            const double width = std::max(1.0, std::round((k + 1) * dpr) - std::round(k * dpr));
            EXPECT_NEAR((v[k*6+1].x - v[k*6].x) * dpr, width, 1e-5);
            onePixelCells += width == 1;
        }
        EXPECT_GE(onePixelCells, 1) << "fixture must exercise a one-device-pixel cell";
    }
}

// TPO letters: the renderer decides with chart::tpoLetterFit and sizes with tpoLetterPx (the
// style's width, floored, capped by the cell's fit, never below the rule's smallest).
TEST(TpoLetters, LetterDecisionAndSize) {
    const chart::ChartTextRule rule;
    const double advance = 0.6;
    auto fit = chart::tpoLetterFit({}, {16, 20, 1, rule}, advance, true);
    ASSERT_TRUE(fit.on);
    EXPECT_EQ(fit.sizePx, 15) << "row 20 - 2 x 2 - 1 spare";
    EXPECT_EQ(chart::tpoLetterPx(fit, rule, 14.6), 14);
    EXPECT_EQ(chart::tpoLetterPx(fit, rule, 30), 15);
    EXPECT_FALSE(chart::tpoLetterFit(fit, {16, 20, 1, rule}, advance, false).on) << "no atlas or letters hidden";
    EXPECT_FALSE(chart::tpoLetterFit({}, {16, 17.5, 1, rule}, advance, true).on) << "turning on needs 18 px rows";
    EXPECT_TRUE(chart::tpoLetterFit(fit, {16, 17, 1, rule}, advance, true).on) << "drawn letters stay at 17 px";
}

// The letter baseline keeps its place in its row: on a device pixel from the snapped row at
// rest; continuous with the row while the price scale is free (translation and scaling).
TEST(TpoLetters, BaselineMovesWithItsRow) {
    const double capMid = -4.3;
    for (const double dpr : {1.0, 2.0}) {
        SCOPED_TRACE(dpr);
        // Free: translation and scaling keep baseline - row centre fixed, no stepping.
        for (double top = 10; top < 12; top += 0.037)
            for (const double h : {17.0, 17.3, 18.9, 21.37})
                ASSERT_NEAR(tpoLetterBaseline(top, h, capMid, false, dpr) - (top + h * 0.5), -capMid, 1e-9) << top << " " << h;
        // At rest: on a device pixel, at a constant offset from the snapped row top for one height.
        std::set<long> offsets;
        for (double top = 10; top < 12; top += 0.037) {
            const double b = tpoLetterBaseline(top, 18.9, capMid, true, dpr);
            ASSERT_NEAR(b * dpr, std::round(b * dpr), 1e-9);
            const double snappedTop = std::round(top * dpr) / dpr;
            offsets.insert(std::lround((b - snappedTop) * dpr));
        }
        EXPECT_LE(offsets.size(), 2u) << "the snapped row's own height step only";
        // Return to rest: the snapped baseline is within half a device pixel of the free one.
        for (double top = 10; top < 12; top += 0.037)
            ASSERT_LE(std::abs(tpoLetterBaseline(top, 18.9, capMid, true, dpr) - tpoLetterBaseline(top, 18.9, capMid, false, dpr)),
                      1.0 / dpr + 1e-9);
    }
}

// Tags follow the newest session that is on screen, at its level prices under
// the current camera: panning to an older session moves the tags to it, and a
// price zoom moves them with the prices (no stale line pixels).
TEST(TpoTags, FollowTheVisibleSessionAtCurrentPrices) {
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 48;
    params.charset = QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz");
    ASSERT_TRUE(atlas.build(params));
    TpoOverlayRenderer renderer;
    TpoOverlayRenderer::Style style;
    style.rowPx = 4;
    renderer.setStyle(style);
    constexpr qint64 hour = 3'600'000, day = 24 * hour, period = 30 * 60'000;
    constexpr qint64 older = 100 * day, newer = older + day;
    constexpr double tick = 1.0, top = 200.0;
    // Older session around 150-160, newer around 120-130: different levels.
    TpoOverlayRenderer::SceneInput scene{tick, 200, {}};
    for (const auto& [start, lo] : {std::pair<qint64, int>{older, 40}, std::pair<qint64, int>{newer, 70}}) {
        std::vector<std::vector<int>> rows(6);
        for (int p = 0; p < 6; ++p)
            for (int row = lo + p; row < lo + 6 + p / 2; ++row) rows[size_t(p)].push_back(row);
        scene.sessions.push_back(sceneSession(start, start + day, period, std::move(rows)));
    }
    renderer.setScene(scene);
    QQuickWindow window;
    QSGNode root;
    const QRectF surface(0, 0, 640, 320);
    auto cameraFor = [](qint64 from, qint64 to, double lo, double hi) {
        chart_raster::RasterInputs in;
        in.timeStart = from;
        in.timeEnd = to;
        in.minPrice = lo;
        in.maxPrice = hi;
        in.tfMs = 30 * 60'000;
        in.tick = 1;
        in.itemWidthLogical = 640;
        in.itemHeightLogical = 320;
        in.dpr = 1.0;
        return chart_raster::computeRaster(in, {});
    };
    auto expectTagsAt = [&](const chart_raster::RasterCamera& camera, qint64 session) {
        renderer.render(&window, &root, true, atlas, true, camera, 1.0, true, true, surface);
        const auto& tags = renderer.tagsForTest();
        EXPECT_EQ(tags.sessionStartMs, session);
        ASSERT_GE(tags.count, 1);
        ASSERT_EQ(tags.levels[0], tpo::Level::Poc);
        // Recompute the POC price from the session's own data, independent of the renderer.
        std::vector<std::vector<int>> rows(6);
        const int lo = session == older ? 40 : 70;
        for (int p = 0; p < 6; ++p)
            for (int row = lo + p; row < lo + 6 + p / 2; ++row) rows[size_t(p)].push_back(row);
        const auto mapping = chart_raster::toMapping(camera);
        const int64_t topAbs = std::llround(top / tick);
        // rowPx 4: the renderer's row group is the smallest 1-2-5 step at least 4 px tall.
        const int group = tpo::rowGroupFor(camera.pxPerPrice() * tick, 4.0);
        tpo::ProfileRows profile;
        profile.build(rows, topAbs, group, 2);
        const double pocTicks = (profile.minGroup() + profile.valueArea().poc + 0.5) * group;
        EXPECT_NEAR(tags.centreY[0], mapping.priceToScreenY(pocTicks * tick), 1.0) << "group=" << group;
    };
    expectTagsAt(cameraFor(newer + 2 * hour, newer + 20 * hour, 100, 220), newer);
    expectTagsAt(cameraFor(older + 2 * hour, older + 20 * hour, 100, 220), older);  // pan to the older session
    expectTagsAt(cameraFor(older + 2 * hour, older + 20 * hour, 130, 180), older);  // price zoom, the newer one off screen
    renderer.render(&window, &root, true, atlas, true, cameraFor(older - 3 * day, older - 2 * day, 100, 220), 1.0,
                    true, true, surface);
    EXPECT_EQ(renderer.tagsForTest().count, 0) << "no session on screen: no tags";
}

// Settings opened over a restored non-default style shows it, and one edit keeps the rest.
TEST(TpoSettings, DialogStartsFromTheCurrentStyleAndEditsOneProperty) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer ugr;
    auto restored = tpo::presetStyle(tpo::Preset::Blocks, tpo::Theme::Sage);
    restored.poc.color = {246, 70, 93, 255};
    restored.cells.width = 0.0;
    ugr.tpo()->setTpoLook(restored);
    HeatmapSettingsDialog dialog(&model, &ugr);
    auto* vah = dialog.findChild<QCheckBox*>("tpoStyle.vah.visible");
    ASSERT_TRUE(vah);
    EXPECT_TRUE(vah->isChecked());
    vah->setChecked(false);
    auto expected = restored;
    expected.vah.visible = false;
    EXPECT_EQ(ugr.tpo()->tpoLook(), expected);
    EXPECT_FALSE(dialog.findChild<QCheckBox*>("tpoStyle.letters.visible")->isChecked());
    EXPECT_FALSE(dialog.findChild<QComboBox*>("tpoStyle.reach")) << "level lines always span the session";
}

TEST(TpoAgentPort, LookFieldsGoThroughTheChartPort) {
    UnifiedGridRenderer ugr;
    const auto port = ugr.agentPort();
    EXPECT_TRUE(ChartAgentPort::isTpoLookKey("tpoPreset"));
    EXPECT_FALSE(ChartAgentPort::isTpoLookKey("tpo"));
    EXPECT_FALSE(ChartAgentPort::isTpoLookKey("tpoLayout")) << "the old TPO layout is gone";
    port.applyTpoLook({{"tpoTheme", "calm"}, {"tpoPreset", "blocks"}});
    EXPECT_EQ(ugr.tpo()->tpoPreset(), "blocks");
    EXPECT_EQ(ugr.tpo()->tpoTheme(), "calm");
    EXPECT_EQ(port.tpoLook(), (QJsonObject{{"tpoTheme", "calm"}, {"tpoPreset", "blocks"}}));
}

TEST(CandleStyleTest, DefaultColoursOpacityAndGeometryCapacity) {
    CandlestickOverlayItem item;
    EXPECT_EQ(item.upColor().name(), "#2ebd85");
    EXPECT_EQ(item.downColor().name(), "#f6465d");
    EXPECT_EQ(item.wickColor(), "auto");
    EXPECT_EQ(item.bodyOpacity(), 1.0);
    EXPECT_EQ(candle_pixels::bodyAlpha(item.bodyOpacity()), 255);
    EXPECT_EQ(item.wickWidth(), 1);
    int capacity = 0;
    QSGGeometry geometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0);
    for (int frame = 0; frame < 100; ++frame) {
        const int previous = capacity;
        candle_pixels::setGeometryCount(geometry, capacity, 6 * (frame % 17 + 1));
        EXPECT_GE(capacity, previous);
        EXPECT_EQ(geometry.vertexCount(), 6 * (frame % 17 + 1));
    }
    const int warmed = capacity;
    const void *data = geometry.vertexData();
    for (int frame = 0; frame < 100; ++frame) {
        candle_pixels::setGeometryCount(geometry, capacity, 6 * (frame % 17 + 1));
        EXPECT_EQ(capacity, warmed);
        EXPECT_EQ(geometry.vertexData(), data);
    }
}

TEST(CandleStyleTest, SettingsValidateAndRoundTripPerChart) {
    TempStore t;
    HeatmapSettingsModel main(t.store, "main", t.config), other(t.store, "other", t.config);
    const auto defaults = main.settings();
    EXPECT_EQ(defaults.candleUpColor, "#2EBD85");
    EXPECT_EQ(defaults.candleDownColor, "#F6465D");
    EXPECT_EQ(defaults.candleWickColor, "auto");
    EXPECT_EQ(defaults.candleBodyOpacity, 1);
    EXPECT_EQ(defaults.candleWickWidth, 1);
    EXPECT_DOUBLE_EQ(defaults.candleBodyFraction, 0.85);
    EXPECT_EQ(defaults.candleMaxBodyPx, 71);
    ASSERT_TRUE(main.apply({{"candleUpColor", "#123ABC"}, {"candleDownColor", "#E45678"},
                            {"candleWickColor", "#F0F0F0"}, {"candleBodyOpacity", 0.65},
                            {"candleWickWidth", 3}, {"candleBodyFraction", 0.6},
                            {"candleMaxBodyPx", 80}}).isEmpty());
    EXPECT_EQ(main.settings().candleUpColor, "#123ABC");
    EXPECT_EQ(main.settings().candleDownColor, "#E45678");
    EXPECT_EQ(main.settings().candleWickColor, "#F0F0F0");
    EXPECT_DOUBLE_EQ(main.settings().candleBodyOpacity, 0.65);
    EXPECT_EQ(main.settings().candleWickWidth, 3);
    EXPECT_DOUBLE_EQ(main.settings().candleBodyFraction, 0.6);
    EXPECT_EQ(main.settings().candleMaxBodyPx, 80);
    auto savedMain = main.settings();
    savedMain.sensitivityReady = true;
    auto savedOther = other.settings();
    savedOther.sensitivityReady = true;
    EXPECT_EQ(t.reload(), savedMain);
    EXPECT_EQ(t.reload("other"), savedOther);
    const auto before = main.settings();
    for (const QJsonObject bad : {QJsonObject{{"candleUpColor", "cyan"}},
                                  QJsonObject{{"candleWickColor", "#12"}},
                                  QJsonObject{{"candleWickWidth", 0}},
                                  QJsonObject{{"candleWickWidth", 1.5}},
                                  QJsonObject{{"candleMaxBodyPx", 1.5}},
                                  QJsonObject{{"candleBodyOpacity", "opaque"}}}) {
        EXPECT_FALSE(main.apply(bad).isEmpty());
        EXPECT_EQ(main.settings(), before);
    }
    ASSERT_TRUE(main.apply({{"candleWickColor", "auto"}}).isEmpty());
    EXPECT_EQ(t.reload().candleWickColor, "auto");
    ASSERT_TRUE(main.apply({{"candleBodyFraction", 2.0}, {"candleMaxBodyPx", 999}}).isEmpty());
    EXPECT_DOUBLE_EQ(t.reload().candleBodyFraction, 1.0);
    EXPECT_EQ(t.reload().candleMaxBodyPx, 120);
    ASSERT_TRUE(main.apply({{"candleBodyFraction", 0.1}, {"candleMaxBodyPx", -7}}).isEmpty());
    EXPECT_DOUBLE_EQ(t.reload().candleBodyFraction, 0.3);
    EXPECT_EQ(t.reload().candleMaxBodyPx, 5);
}

TEST(PaperPositionStyleDialog, AppliesPersistsAndResets) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto* style = child<QComboBox>(dialog, "paperPositionStyle");
    EXPECT_EQ(style->currentData().toString(), "tag");
    style->setCurrentIndex(style->findData("band"));
    EXPECT_EQ(model.settings().paperPositionStyle, "band");
    EXPECT_EQ(t.reload().paperPositionStyle, "band");
    EXPECT_FALSE(model.apply({{"paperPositionStyle", "invalid"}}).isEmpty());
    EXPECT_EQ(model.settings().paperPositionStyle, "band");
    child<QPushButton>(dialog, "resetChart")->click();
    EXPECT_EQ(style->currentData().toString(), "tag");
    EXPECT_EQ(t.reload().paperPositionStyle, "tag");
}

TEST(BubblesOverFootprintDialog, AgentApiAppliesPersistsAndResets) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto* setting = child<QComboBox>(dialog, "bubblesOverFootprint");
    ASSERT_NE(setting, nullptr);
    EXPECT_EQ(setting->currentData().toString(), "over");
    setting->setCurrentIndex(setting->findData("dim"));
    EXPECT_EQ(model.settings().bubblesOverFootprint, "dim");
    EXPECT_EQ(t.reload().bubblesOverFootprint, "dim");
    const AgentApi::Request request{"POST", "/api/v1/heatmap/settings", {},
        R"({"bubblesOverFootprint":"over","persist":false})"};
    const auto validated = AgentApi::validateControl(request, std::nullopt);
    ASSERT_EQ(validated.status, 200);
    ASSERT_TRUE(model.apply(validated.body.heatmapSettings, validated.body.persistHeatmapSettings).isEmpty());
    EXPECT_EQ(setting->currentData().toString(), "over");
    EXPECT_EQ(t.reload().bubblesOverFootprint, "dim");
    EXPECT_FALSE(model.apply({{"bubblesOverFootprint", "under"}}).isEmpty());
    child<QPushButton>(dialog, "resetTrades")->click();
    EXPECT_EQ(setting->currentData().toString(), "over");
    EXPECT_EQ(t.reload().bubblesOverFootprint, "over");
}

TEST(FlowSettingsDialog, EveryControlAppliesPersistsAndResets) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto* fill = child<QComboBox>(dialog, "footprintFill");
    ASSERT_TRUE(fill);
    EXPECT_EQ(fill->currentText(), "Brightness");
    EXPECT_EQ(fill->count(), 3);
    const QJsonObject patch{{"footprintFill", "length"}, {"footprintIntensity", "window"},
        {"footprintCandle", "full"}, {"footprintNumbers", false}, {"footprintDustNotional", 123.45},
        {"flowFooter", true}, {"cvdStripPx", 128}, {"cvdReset", "week"}, {"cvdStyle", "area"}, {"cvdFillAnchor", "edge"}};
    for (auto it = patch.begin(); it != patch.end(); ++it) {
        const auto name = it.key().toUtf8();
        if (it->isString()) {
            auto* control = child<QComboBox>(dialog, name.constData());
            control->setCurrentIndex(control->findData(it->toString()));
        } else if (it->isBool()) child<QCheckBox>(dialog, name.constData())->setChecked(it->toBool());
        else if (it.key() == "cvdStripPx") child<QSpinBox>(dialog, name.constData())->setValue(it->toInt());
        else child<QDoubleSpinBox>(dialog, name.constData())->setValue(it->toDouble());
    }
    const auto saved = heatmap::settingsJson(t.reload());
    for (auto it = patch.begin(); it != patch.end(); ++it) EXPECT_EQ(saved[it.key()], it.value()) << it.key().toStdString();
    EXPECT_EQ(fill->currentText(), "Profile (Length)");
    EXPECT_FALSE(model.apply({{"footprintCandle", "spine"}, {"footprintFill", "unknown"}}).isEmpty());
    EXPECT_EQ(model.settings().footprintCandle, "full");
    EXPECT_EQ(heatmap::settingsJson(t.reload()), saved);
    EXPECT_EQ(dialog.findChildren<QGroupBox*>().size() >= 2, true);
    child<QPushButton>(dialog, "resetFootprint")->click();
    EXPECT_EQ(heatmap::settingsJson(t.reload())["cvdReset"], saved["cvdReset"]);
    child<QPushButton>(dialog, "resetOrderFlow")->click();
    const auto defaults = heatmap::settingsJson(model.defaultSettings());
    const auto reset = heatmap::settingsJson(t.reload());
    for (auto it = patch.begin(); it != patch.end(); ++it) EXPECT_EQ(reset[it.key()], defaults[it.key()]);
    EXPECT_EQ(fill->currentData(), "brightness");
    ASSERT_TRUE(model.apply({{"footprintFill", "both"}, {"footprintDustNotional", 5000}, {"footprintCandle", "full"}}).isEmpty());
    EXPECT_EQ(fill->currentText(), "Both");
    EXPECT_EQ(child<QDoubleSpinBox>(dialog, "footprintDustNotional")->value(), 5000);
    EXPECT_EQ(child<QComboBox>(dialog, "footprintCandle")->currentData(), "full");
}

TEST(CandleStyleTest, ChartControlsApplyLiveAndReset) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *opacity = child<QSpinBox>(dialog, "candleBodyOpacity");
    auto *width = child<QSpinBox>(dialog, "candleWickWidth");
    EXPECT_EQ(opacity->value(), 100);
    EXPECT_EQ(width->value(), 1);
    EXPECT_NE(child<QWidget>(dialog, "candlePreview"), nullptr);
    width->setValue(3);
    opacity->setValue(65);
    EXPECT_EQ(model.settings().candleWickWidth, 3);
    EXPECT_DOUBLE_EQ(model.settings().candleBodyOpacity, 0.65);
    EXPECT_EQ(t.reload().candleWickWidth, 3);
    EXPECT_EQ(t.reload().candleBodyOpacity, 0.65);
    ASSERT_TRUE(model.apply({{"candleUpColor", "#ABCDEF"}}).isEmpty());
    EXPECT_EQ(child<QPushButton>(dialog, "candleUpColor")->text(), "#ABCDEF");
    child<QPushButton>(dialog, "resetCandles")->click();
    EXPECT_EQ(model.settings().candleUpColor, "#2EBD85");
    EXPECT_EQ(width->value(), 1);
    EXPECT_EQ(opacity->value(), 100);
}

TEST(CandleStyleTest, BodyWidthControlsPersistAndReset) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *fraction = dialog.findChild<QSpinBox *>("candleBodyFraction");
    auto *maximum = dialog.findChild<QSpinBox *>("candleMaxBodyPx");
    ASSERT_NE(fraction, nullptr);
    ASSERT_NE(maximum, nullptr);
    EXPECT_EQ(fraction->minimum(), 30);
    EXPECT_EQ(fraction->maximum(), 100);
    EXPECT_EQ(maximum->minimum(), 5);
    EXPECT_EQ(maximum->maximum(), 120);
    EXPECT_EQ(fraction->value(), 85);
    EXPECT_EQ(maximum->value(), 71);
    fraction->setValue(60);
    maximum->setValue(80);
    EXPECT_DOUBLE_EQ(model.settings().candleBodyFraction, 0.6);
    EXPECT_EQ(model.settings().candleMaxBodyPx, 80);
    EXPECT_DOUBLE_EQ(t.reload().candleBodyFraction, 0.6);
    EXPECT_EQ(t.reload().candleMaxBodyPx, 80);
    child<QPushButton>(dialog, "resetCandles")->click();
    EXPECT_EQ(fraction->value(), 85);
    EXPECT_EQ(maximum->value(), 71);
    EXPECT_DOUBLE_EQ(t.reload().candleBodyFraction, 0.85);
    EXPECT_EQ(t.reload().candleMaxBodyPx, 71);
}

TEST(CandleStyleTest, ModelChangesReachTheChartProperties) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    ASSERT_TRUE(model.apply({{"candleUpColor", "#123ABC"}, {"candleWickColor", "#FEDCBA"},
                             {"candleBodyOpacity", 0.4}, {"candleWickWidth", 2}}).isEmpty());
    EXPECT_EQ(renderer.candles()->candleUpColor().name(), "#123abc");
    EXPECT_EQ(renderer.candles()->candleWickColor(), "#FEDCBA");
    EXPECT_DOUBLE_EQ(renderer.candles()->candleBodyOpacity(), 0.4);
    EXPECT_EQ(renderer.candles()->candleWickWidth(), 2);
}

TEST(LadderControls, ChartMenuToggleAndWidthPersistAndReachTheLayers) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    EXPECT_FALSE(model.settings().showLadder);
    EXPECT_EQ(model.settings().ladderWidthPx, 64);
    UnifiedGridRenderer renderer;
    HeaderStripModel header;
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    controls.setHeader(&header);
    QAction *toggle = nullptr;
    QAction *wide = nullptr;
    for (QAction *a : header.chartMenu()->findChildren<QAction *>()) {
        if (a->objectName() == "chartMenuLadder") toggle = a;
        if (a->objectName() == "chartMenuLadderWidthPreset" && a->data().toInt() == 180) wide = a;
    }
    ASSERT_TRUE(toggle && wide);
    EXPECT_FALSE(renderer.layers()->ladderEnabled());
    toggle->trigger();
    EXPECT_TRUE(renderer.layers()->ladderEnabled());
    EXPECT_EQ(renderer.layers()->ladderWidthPx(), 64);
    EXPECT_TRUE(t.reload().showLadder);
    wide->trigger();
    EXPECT_EQ(renderer.layers()->ladderWidthPx(), 180);
    EXPECT_EQ(t.reload().ladderWidthPx, 180);
    controls.refreshChartMenu();
    EXPECT_TRUE(toggle->isChecked());
    EXPECT_TRUE(wide->isChecked());
    // Clamped to 60..240; a process-only layer patch (Agent API) survives an unrelated setting change.
    ASSERT_TRUE(model.apply({{"ladderWidthPx", 500}}).isEmpty());
    EXPECT_EQ(renderer.layers()->ladderWidthPx(), 240);
    EXPECT_FALSE(model.apply({{"ladderWidthPx", 1.5}}).isEmpty());
    renderer.layers()->setLayerEnabled("ladder", false);
    ASSERT_TRUE(model.apply({{"palettePreset", "Fire"}}).isEmpty());
    EXPECT_FALSE(renderer.layers()->ladderEnabled());
    // A new chart starts from the persisted values.
    UnifiedGridRenderer next;
    HeatmapSettingsModel reloaded(t.store, "main", t.config);
    HeatmapChartControls nextControls(&reloaded);
    nextControls.setRenderer(&next);
    EXPECT_TRUE(next.layers()->ladderEnabled());
    EXPECT_EQ(next.layers()->ladderWidthPx(), 240);
}

TEST(LadderControls, WallRadarTurnsTheLadderOnAndItsThresholdPersistsAndClamps) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    EXPECT_FALSE(model.settings().showWallRadar);
    EXPECT_DOUBLE_EQ(model.settings().wallMultiple, 4);
    UnifiedGridRenderer renderer;
    HeaderStripModel header;
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    controls.setHeader(&header);
    QAction *radar = nullptr;
    QAction *six = nullptr;
    int presets = 0;
    for (QAction *a : header.chartMenu()->findChildren<QAction *>()) {
        if (a->objectName() == "chartMenuWallRadar") radar = a;
        if (a->objectName() == "chartMenuWallMultiplePreset") {
            ++presets;
            if (a->data().toDouble() == 6) six = a;
        }
    }
    ASSERT_TRUE(radar && six);
    EXPECT_EQ(presets, 5);
    EXPECT_FALSE(renderer.layers()->wallRadarEnabled()) << "off by default";
    EXPECT_FALSE(renderer.layers()->ladderEnabled());
    radar->trigger();
    EXPECT_TRUE(renderer.layers()->wallRadarEnabled());
    EXPECT_TRUE(renderer.layers()->ladderEnabled()) << "one click shows the walls";
    EXPECT_TRUE(t.reload().showWallRadar);
    EXPECT_TRUE(t.reload().showLadder);
    six->trigger();
    EXPECT_DOUBLE_EQ(renderer.layers()->wallMultiple(), 6);
    EXPECT_DOUBLE_EQ(t.reload().wallMultiple, 6);
    controls.refreshChartMenu();
    EXPECT_TRUE(radar->isChecked());
    EXPECT_TRUE(six->isChecked());
    ASSERT_TRUE(model.apply({{"wallMultiple", 100}}).isEmpty());
    EXPECT_DOUBLE_EQ(model.settings().wallMultiple, 20);
    EXPECT_DOUBLE_EQ(renderer.layers()->wallMultiple(), 20);
    EXPECT_FALSE(model.apply({{"wallMultiple", "x"}}).isEmpty());
    EXPECT_FALSE(model.apply({{"showWallRadar", 1}}).isEmpty());
    // The ladder off keeps the radar setting (inactive until the ladder is back).
    QAction *ladder = nullptr;
    for (QAction *a : header.chartMenu()->findChildren<QAction *>())
        if (a->objectName() == "chartMenuLadder") ladder = a;
    ASSERT_TRUE(ladder);
    ladder->trigger();
    EXPECT_FALSE(renderer.layers()->ladderEnabled());
    EXPECT_TRUE(renderer.layers()->wallRadarEnabled());
    EXPECT_TRUE(t.reload().showWallRadar);
    ladder->trigger();
    // A second chart gets both on attach.
    UnifiedGridRenderer next;
    HeatmapSettingsModel reloaded(t.store, "main", t.config);
    HeatmapChartControls nextControls(&reloaded);
    nextControls.setRenderer(&next);
    EXPECT_TRUE(next.layers()->wallRadarEnabled());
    EXPECT_TRUE(next.layers()->ladderEnabled());
    EXPECT_DOUBLE_EQ(next.layers()->wallMultiple(), 20);
    // Turning the radar off leaves the ladder on.
    radar->trigger();
    EXPECT_FALSE(renderer.layers()->wallRadarEnabled());
    EXPECT_TRUE(renderer.layers()->ladderEnabled());
    EXPECT_FALSE(t.reload().showWallRadar);
}

TEST(HeatmapSettingsModelTest, NamedWorkspacesRestoreButLastSessionNever) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    ASSERT_TRUE(model.apply({{"palettePreset", "Fire"}, {"liveMinIntervalMs", 900}}).isEmpty());
    model.saveLayout("Scalping");
    model.saveLayout("_last_session");
    ASSERT_TRUE(model.apply({{"palettePreset", "Matrix"}, {"liveMinIntervalMs", 300}}).isEmpty());
    QSignalSpy changed(&model, &HeatmapSettingsModel::changed);
    model.restoreLayout("_last_session"); // live per-chart settings win (INV-088)
    EXPECT_EQ(changed.count(), 0);
    EXPECT_EQ(model.settings().palettePreset, "Matrix");
    for (const auto &key : t.keys()) EXPECT_FALSE(key.startsWith("layouts/_last_session")) << key.toStdString();
    model.restoreLayout("Scalping");
    EXPECT_EQ(changed.count(), 1);
    EXPECT_EQ(model.settings().palettePreset, "Fire");
    EXPECT_EQ(model.settings().liveMinIntervalMs, 900);
    EXPECT_EQ(t.reload().palettePreset, "Fire"); // the restored workspace is the chart's settings now
}

TEST(HeatmapSettingsModelTest, ProcessBudgetsValidateApplyAndPersist) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    std::vector<heatmap::HeatmapBudgets> applied;
    bool accept = true;
    model.setBudgetSink([&](const heatmap::HeatmapBudgets &b) {
        applied.push_back(b);
        return accept;
    });
    QSignalSpy changed(&model, &HeatmapSettingsModel::budgetsChanged);
    auto b = model.budgets();
    b.decodedChunks = 600 * MiB;
    b.spanSources = 600 * MiB;
    b.cpuCeiling = 1000 * MiB; // below decoded + spans
    EXPECT_FALSE(model.setBudgets(b).isEmpty());
    EXPECT_TRUE(applied.empty());
    b.cpuCeiling = 1400 * MiB;
    accept = false; // the service refuses: nothing is saved
    EXPECT_FALSE(model.setBudgets(b).isEmpty());
    EXPECT_EQ(t.reloadBudgets().cpuCeiling, model.defaultBudgets().cpuCeiling);
    accept = true;
    EXPECT_TRUE(model.setBudgets(b).isEmpty());
    ASSERT_EQ(applied.size(), 2u);
    EXPECT_EQ(applied.back().cpuCeiling, 1400 * MiB);
    EXPECT_EQ(changed.count(), 1);
    EXPECT_EQ(t.reloadBudgets().decodedChunks, 600 * MiB);
    EXPECT_EQ(t.reloadBudgets().cpuCeiling, 1400 * MiB);
}

// ------------------------------------------------------------------ dialog
HeatmapChartSettings nonDefaults() {
    HeatmapChartSettings s;

    s.manualTick = 500;
    s.palettePreset = "Custom";
    s.bidGradient = {{0, "#000000"}, {0.5, "#103050"}, {1, "#40c0ff"}};
    s.askGradient = {{0, "#000000"}, {1, "#ff8000"}};
    s.sensitivityMin = 0.2;
    s.sensitivityMax = 20;
    s.opacity = 0.75;
    s.crossfadeMs = 0;
    s.showBandEdges = true;
    s.gpuCapBytes = 256 * MiB;
    s.uploadBudgetBytes = 4 * MiB;
    s.prefetchTiles = 3;
    s.liveMinIntervalMs = 1200;
    s.showTelemetry = true;
    return s;
}

TEST(HeatmapSettingsDialogTest, ChartSpinBoxesCommitOnReturnAndEnterWithoutActivatingButtons) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    ASSERT_TRUE(model.apply({{"tradeMinNotional", 100}}).isEmpty());
    QStringList clicks;
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *custom = child<QCheckBox>(dialog, "volumeCustomWidth");
    auto *placement = child<QComboBox>(dialog, "volumePlacement");
    auto *scroll = child<QScrollArea>(dialog, "volumeSettingsScroll");
    ASSERT_TRUE(custom && placement && scroll);
    dialog.resize(590, 540);
    dialog.show();
    dialog.focusVolume(nullptr);
    QCoreApplication::processEvents();

    for (auto *button : dialog.findChildren<QPushButton *>())
        QObject::connect(button, &QPushButton::clicked, &dialog, [&, button] { clicks << button->objectName(); });
    const auto press = [&](QWidget *focus, Qt::Key key) {
        // A default swatch runs a nested event loop. Reject the picker so a regression fails without hanging.
        QTimer guard;
        QObject::connect(&guard, &QTimer::timeout, &dialog, [&] {
            if (auto *modal = qobject_cast<QDialog *>(QApplication::activeModalWidget()); modal && modal != &dialog) {
                ADD_FAILURE() << "Unexpected modal: " << modal->windowTitle().toStdString();
                modal->reject();
            }
        });
        guard.start(0);
        QTest::keyClick(focus, key, key == Qt::Key_Enter ? Qt::KeypadModifier : Qt::NoModifier);
        QCoreApplication::processEvents();
    };
    const auto edit = [&](const char *name, int value, double saved, Qt::Key key) {
        SCOPED_TRACE(::testing::Message() << name << (key == Qt::Key_Return ? " Return" : " Enter"));
        auto *spin = child<QAbstractSpinBox>(dialog, name);
        ASSERT_TRUE(spin && spin->isEnabled());
        auto *line = spin->findChild<QLineEdit *>();
        ASSERT_TRUE(line);
        ASSERT_TRUE(dialog.selectSection(QString(name).startsWith("volume") ? "Volume" :
                                         QString(name).startsWith("candle") ? "Candles" : "Trades"));
        auto *active = qobject_cast<QScrollArea *>(dialog.tabs()->currentWidget());
        ASSERT_TRUE(active && active->isAncestorOf(spin));
        active->ensureWidgetVisible(spin);
        dialog.activateWindow();
        QCoreApplication::processEvents();
        ASSERT_FALSE(line->visibleRegion().isEmpty());
        QTest::mouseClick(line, Qt::LeftButton);
        auto *focus = QApplication::focusWidget();
        ASSERT_TRUE(focus == spin || focus == line);
        const auto before = model.settings();
        QTest::keyClick(focus, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClicks(focus, QString::number(value));
        EXPECT_EQ(model.settings(), before);
        press(focus, key);
        auto expected = heatmap::settingsJson(before);
        expected.insert(name, saved);
        EXPECT_EQ(heatmap::settingsJson(model.settings()), expected);
        EXPECT_EQ(heatmap::settingsJson(t.reload()), expected);
        EXPECT_EQ(spin->property("value").toDouble(), value);
        EXPECT_TRUE(clicks.isEmpty()) << clicks.join(", ").toStdString();
        clicks.clear();
        EXPECT_TRUE(dialog.isVisible());
        EXPECT_EQ(QApplication::focusWidget(), focus);
    };
    for (auto key : {Qt::Key_Return, Qt::Key_Enter}) {
        const int i = key == Qt::Key_Return ? 0 : 1;
        ASSERT_TRUE(dialog.selectSection("Volume"));
        placement->setCurrentIndex(placement->findData("pane"));
        scroll->ensureWidgetVisible(custom);
        QTest::mouseClick(custom, Qt::LeftButton, Qt::NoModifier, QPoint(8, custom->height() / 2));
        ASSERT_TRUE(model.settings().volumeCustomWidth);
        edit("volumeBodyFraction", 53 + i, (53 + i) / 100., key);
        edit("volumeMaxBodyPx", 48 + i, 48 + i, key);
        edit("volumeOpacity", 77 + i, (77 + i) / 100., key);
        edit("volumePanePx", 127 + i, 127 + i, key);
        placement->setCurrentIndex(placement->findData("overlay"));
        edit("volumeBandPercent", 31 + i, 31 + i, key);
        custom->click();
        ASSERT_FALSE(model.settings().volumeCustomWidth);
        edit("candleBodyFraction", 65 + i, (65 + i) / 100., key);
        edit("tradeMinNotional", 125 + i, 125 + i, key);
    }
    ASSERT_TRUE(dialog.selectSection("Volume"));
    auto *reset = child<QPushButton>(dialog, "volumeResetAppearance");
    ASSERT_TRUE(reset);
    dialog.activateWindow();
    QCoreApplication::processEvents();
    reset->setFocus(Qt::TabFocusReason);
    ASSERT_TRUE(reset->hasFocus());
    press(reset, Qt::Key_Return);
    EXPECT_EQ(clicks, QStringList{"volumeResetAppearance"});
    EXPECT_EQ(model.settings().volumeOpacity, model.defaultSettings().volumeOpacity);
    ASSERT_TRUE(dialog.isVisible());
    auto *band = child<QSpinBox>(dialog, "volumeBandPercent");
    ASSERT_TRUE(band);
    band->setFocus();
    QTest::keyClick(band, Qt::Key_Escape);
    EXPECT_FALSE(dialog.isVisible());

    // An explicit default on another tab keeps its normal dialog behaviour.
    auto *live = child<QScrollArea>(dialog, "tickSettingsScroll");
    auto *interval = child<QSpinBox>(dialog, "liveMinIntervalMs");
    auto *close = child<QPushButton>(dialog, "settingsClose");
    ASSERT_TRUE(live && interval && close);
    dialog.tabs()->setCurrentWidget(live);
    dialog.show();
    dialog.activateWindow();
    interval->setFocus();
    close->setDefault(true);
    QCoreApplication::processEvents();
    ASSERT_TRUE(interval->hasFocus());
    press(interval, Qt::Key_Return);
    EXPECT_EQ(clicks, (QStringList{"volumeResetAppearance", "settingsClose"}));
    EXPECT_FALSE(dialog.isVisible());
}

TEST(HeatmapSettingsDialogTest, EveryTabShowsTheModel) {
    TempStore t;
    t.store.save("main", nonDefaults());
    t.store.saveSensitivity("BTC-USD", {0.2, 20});
    HeatmapSettingsModel model(t.store, "main", t.config);
    model.selectSymbol("BTC-USD");
    ASSERT_TRUE(model.apply({{"manualTick", 500}}, false).isEmpty()); // explicit choice, not a chart default
    HeatmapSettingsDialog dialog(&model, nullptr);
    HeatmapChartControls controls(&model);
    controls.setDialog(&dialog);
    QStringList tabs;
    for (int i = 0; i < dialog.tabs()->count(); ++i) tabs << dialog.tabs()->tabText(i);
    EXPECT_EQ(tabs, (QStringList{"Chart", "Candles", "Volume", "Heatmap", "Footprint",
                                 "Order Flow", "Trades", "TPO", "Tick", "Advanced"}));
    // No chart, so nothing offered: the locked $5 shows, marked unavailable, and
    // nothing is selectable.
    auto *preset = child<QComboBox>(dialog, "manualTick");
    EXPECT_EQ(preset->currentData().toLongLong(), 500);
    EXPECT_EQ(preset->currentText(), "$5 (unavailable)");
    EXPECT_EQ(preset->count(), 1);
    EXPECT_FALSE(preset->isEnabled());
    EXPECT_EQ(child<QComboBox>(dialog, "palettePreset")->currentText(), "Custom");
    EXPECT_EQ(child<HeatmapGradientEditor>(dialog, "bidGradient")->stops(), nonDefaults().bidGradient);
    EXPECT_EQ(child<HeatmapGradientEditor>(dialog, "askGradient")->stops(), nonDefaults().askGradient);
    EXPECT_EQ(child<QDoubleSpinBox>(dialog, "sensitivityMin")->value(), 0.2);
    EXPECT_EQ(child<QDoubleSpinBox>(dialog, "sensitivityMax")->value(), 20);
    EXPECT_EQ(child<QDoubleSpinBox>(dialog, "opacity")->value(), 0.75);
    EXPECT_FALSE(child<QCheckBox>(dialog, "smoothZoomOut")->isChecked());
    EXPECT_FALSE(child<QCheckBox>(dialog, "crossfadeOn")->isChecked());
    EXPECT_FALSE(child<QSpinBox>(dialog, "crossfadeMs")->isEnabled());
    EXPECT_EQ(child<QSpinBox>(dialog, "gpuCapBytes")->value(), 256);
    EXPECT_EQ(child<QSpinBox>(dialog, "uploadBudgetBytes")->value(), 4096);
    EXPECT_EQ(child<QSpinBox>(dialog, "decodedChunks")->value(), 512);
    EXPECT_EQ(child<QSpinBox>(dialog, "spanSources")->value(), 256);
    EXPECT_EQ(child<QSpinBox>(dialog, "cpuCeiling")->value(), 1024);
    EXPECT_EQ(child<QSpinBox>(dialog, "liveMinIntervalMs")->value(), 1200);
    EXPECT_TRUE(child<QCheckBox>(dialog, "showTelemetry")->isChecked());
}

TEST(HeatmapSettingsDialogTest, ResetRangeToAutoFitsVisibleLiquidity) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    model.setContextProvider([] { return HeatmapSettingsModel::Context{"ETH-USD", 60'000}; });
    model.selectSymbol("ETH-USD");
    model.notePrice("ETH-USD", 3'000);
    ASSERT_TRUE(model.apply({{"sensitivityMin", 3.0}, {"sensitivityMax", 3000.0}}).isEmpty());
    model.notePrice("ETH-USD", 4'000);
    model.setVisibleLiquidityProvider([](const std::string &)
        -> std::optional<HeatmapSettingsModel::VisibleLiquidity> {
        return HeatmapSettingsModel::VisibleLiquidity{0.8, 800};
    });
    HeatmapSettingsDialog dialog(&model, nullptr);
    child<QPushButton>(dialog, "sensitivityResetAuto")->click();
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMin, 0.8);
    EXPECT_DOUBLE_EQ(model.settings().sensitivityMax, 800);
    EXPECT_DOUBLE_EQ(t.store.loadSensitivity("ETH-USD")->min, 0.8);
    EXPECT_EQ(t.store.loadSensitivity("ETH-USD")->origin, HeatmapSettingsStore::RangeOrigin::Auto);
    EXPECT_DOUBLE_EQ(child<QDoubleSpinBox>(dialog, "sensitivityMin")->value(), 0.8);
}

TEST(HeatmapSettingsDialogTest, EveryVisibleEnabledControlHasATooltip) {
    // Field descriptions are learning-mode help: with it on, every control explains itself.
    TooltipHelp::instance().setExplanatory(true);
    const auto quiet = qScopeGuard([] { TooltipHelp::instance().setExplanatory(false); });
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapSettingsDialog dialog(&model, &renderer);
    // Exercise available presets without requiring a GPU or live provider.
    chartheader::TickSelectorState ticks;
    ticks.enabled = true;
    ticks.offeredUnits = {100, 500};
    ticks.drawnUnits = 100;
    ticks.priceScale = 100;
    dialog.setTickSelectorState(ticks);
    ASSERT_TRUE(model.apply({{"palettePreset", "Custom"}, {"crossfadeMs", 150},
                             {"candleWickColor", "#FFFFFF"}}).isEmpty());
    dialog.show();
    for (int tab = 0; tab < dialog.tabs()->count(); ++tab) {
        dialog.tabs()->setCurrentIndex(tab);
        QCoreApplication::processEvents();
        SCOPED_TRACE(dialog.tabs()->tabText(tab).toStdString());
        int checked = 0;
        for (auto *widget : dialog.findChildren<QWidget *>()) {
            if (!widget->isVisible() || !widget->isEnabled()) continue;
            if (auto *button = qobject_cast<QAbstractButton *>(widget)) {
                if (button->objectName().startsWith("reset")) continue;
                auto *box = qobject_cast<QDialogButtonBox *>(button->parentWidget());
                if (box && box->standardButton(button) == QDialogButtonBox::Close) continue;
            } else if (!qobject_cast<QComboBox *>(widget) && !qobject_cast<QAbstractSpinBox *>(widget) &&
                       !qobject_cast<QAbstractSlider *>(widget)) {
                continue;
            }
            ++checked;
            EXPECT_FALSE(widget->toolTip().trimmed().isEmpty())
                << widget->metaObject()->className() << " name=" << widget->objectName().toStdString();
        }
        EXPECT_GT(checked, 0);
        for (auto *form : dialog.tabs()->widget(tab)->findChildren<QFormLayout *>()) {
            for (int row = 0; row < form->rowCount(); ++row) {
                auto *labelItem = form->itemAt(row, QFormLayout::LabelRole);
                auto *fieldItem = form->itemAt(row, QFormLayout::FieldRole);
                if (!labelItem || !fieldItem) continue;
                auto *label = labelItem->widget();
                auto *field = fieldItem->widget();
                if (!field && fieldItem->layout() && fieldItem->layout()->count())
                    field = fieldItem->layout()->itemAt(0)->widget();
                if (!label || !label->isVisible() || !field || field->toolTip().isEmpty()) continue;
                EXPECT_EQ(label->toolTip(), field->toolTip())
                    << "row=" << row << " field=" << field->objectName().toStdString();
            }
        }
    }
}

TEST(HeatmapSettingsDialogTest, QuietTooltipsDropFieldDescriptionsAndKeepTheDisabledReason) {
    // W-0188: with learning mode off a field's description is empty (its label names it); a
    // dialog built quiet gains every description, on label and field alike, when learning
    // mode turns on, and loses them again when it turns off.
    TooltipHelp::instance().setExplanatory(false);
    const auto quiet = qScopeGuard([] { TooltipHelp::instance().setExplanatory(false); });
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    chartheader::TickSelectorState ticks;
    ticks.enabled = true;
    ticks.priceScale = 100;
    dialog.setTickSelectorState(ticks); // no presets: the reason is live state
    dialog.show();
    QCoreApplication::processEvents();
    auto *gpuCap = dialog.findChild<QSpinBox *>("gpuCapBytes");
    auto *opacity = dialog.findChild<QWidget *>("opacity");
    auto *manualTick = dialog.findChild<QComboBox *>("manualTick");
    ASSERT_NE(gpuCap, nullptr);
    ASSERT_NE(opacity, nullptr);
    ASSERT_NE(manualTick, nullptr);
    const QString noPresets = "No loaded data offers presets yet (the GPU renderer loads them).";
    const auto labelOf = [](QWidget *field) {
        for (auto *form : field->parentWidget()->findChildren<QFormLayout *>())
            if (auto *label = form->labelForField(field)) return label;
        return static_cast<QWidget *>(nullptr);
    };
    ASSERT_NE(labelOf(gpuCap), nullptr);
    EXPECT_TRUE(gpuCap->toolTip().isEmpty()) << gpuCap->toolTip().toStdString();
    EXPECT_TRUE(labelOf(gpuCap)->toolTip().isEmpty());
    EXPECT_TRUE(opacity->toolTip().isEmpty()) << opacity->toolTip().toStdString();
    EXPECT_EQ(manualTick->toolTip(), noPresets);
    // Controls whose description is set after describe() on their row stay quiet too.
    for (const char *name : {"labelCurrencySymbol", "candleWickColor", "candleWickAuto"}) {
        auto *control = dialog.findChild<QWidget *>(name);
        ASSERT_NE(control, nullptr) << name;
        EXPECT_TRUE(control->toolTip().isEmpty()) << name << ": " << control->toolTip().toStdString();
    }
    TooltipHelp::instance().setExplanatory(true);
    EXPECT_EQ(dialog.findChild<QWidget *>("labelCurrencySymbol")->toolTip(),
              "Show a dollar sign before USD liquidity numbers in heatmap cells.");
    EXPECT_TRUE(dialog.findChild<QWidget *>("candleWickAuto")->toolTip().startsWith("Use a fixed wick colour"));
    EXPECT_TRUE(gpuCap->toolTip().startsWith("GPU heatmap cache budget")) << gpuCap->toolTip().toStdString();
    EXPECT_EQ(labelOf(gpuCap)->toolTip(), gpuCap->toolTip());
    EXPECT_TRUE(opacity->toolTip().startsWith("GPU heatmap opacity")) << opacity->toolTip().toStdString();
    EXPECT_EQ(manualTick->toolTip(), noPresets);
    ticks.offeredUnits = {100, 500};
    ticks.drawnUnits = 100;
    dialog.setTickSelectorState(ticks);
    EXPECT_EQ(manualTick->toolTip(), "Choose a heatmap tick for this symbol and timeframe. Presets depend on the loaded data.");
    TooltipHelp::instance().setExplanatory(false);
    EXPECT_TRUE(gpuCap->toolTip().isEmpty());
    EXPECT_TRUE(labelOf(gpuCap)->toolTip().isEmpty());
    EXPECT_TRUE(manualTick->toolTip().isEmpty());
    // Unnamed rows copy their field's tooltip into the label column and follow it.
    int unnamed = 0;
    TooltipHelp::instance().setExplanatory(true);
    for (auto *form : dialog.findChildren<QFormLayout *>())
        for (int row = 0; row < form->rowCount(); ++row) {
            auto *label = form->itemAt(row, QFormLayout::LabelRole) ? qobject_cast<QLabel *>(form->itemAt(row, QFormLayout::LabelRole)->widget()) : nullptr;
            auto *field = form->itemAt(row, QFormLayout::FieldRole) ? form->itemAt(row, QFormLayout::FieldRole)->widget() : nullptr;
            if (!label || !field || !label->text().isEmpty() || field->objectName() == "settingsHelp") continue;
            ++unnamed;
            EXPECT_EQ(label->toolTip(), field->toolTip()) << field->objectName().toStdString();
        }
    EXPECT_GT(unnamed, 0);
}

TEST(HeatmapSettingsDialogTest, TooltipsMatchWhetherTheModeWasSetBeforeOrAfterConstruction) {
    // A direct setToolTip() after describe() would show its text in quiet mode for a dialog
    // built quiet, or lose it on a toggle: every tooltip must depend on the mode only.
    auto &help = TooltipHelp::instance();
    const auto quiet = qScopeGuard([&] { help.setExplanatory(false); });
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    const auto tips = [](const HeatmapSettingsDialog &dialog) {
        QStringList out;
        for (auto *widget : dialog.findChildren<QWidget *>())
            out << widget->metaObject()->className() + QStringLiteral(" ") + widget->objectName() + QStringLiteral(": ") + widget->toolTip();
        return out;
    };
    for (bool first : {false, true}) {
        SCOPED_TRACE(first ? "built in learning mode" : "built quiet");
        help.setExplanatory(first);
        HeatmapSettingsDialog toggled(&model, nullptr);
        help.setExplanatory(!first);
        HeatmapSettingsDialog fresh(&model, nullptr);
        const QStringList a = tips(toggled), b = tips(fresh);
        ASSERT_EQ(a.size(), b.size());
        for (int i = 0; i < a.size(); ++i) EXPECT_EQ(a[i], b[i]);
    }
}

TEST(HeatmapSettingsDialogTest, ShortDialogScrollsToHeatmapControlsWithoutChangingPersistence) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    dialog.resize(520, 480);
    ASSERT_TRUE(model.apply({{"palettePreset", "Custom"}}).isEmpty());
    ASSERT_TRUE(dialog.selectSection("Heatmap"));
    dialog.show();
    QCoreApplication::processEvents();
    EXPECT_LE(dialog.height(), 520);
    auto *scroll = child<QScrollArea>(dialog, "heatmapSettingsScroll");
    auto *opacity = child<QDoubleSpinBox>(dialog, "opacity");
    ASSERT_TRUE(scroll && opacity);
    EXPECT_GT(scroll->verticalScrollBar()->maximum(), 0);
    scroll->ensureWidgetVisible(opacity);
    EXPECT_GT(scroll->verticalScrollBar()->value(), 0);
    opacity->setValue(0.6);
    EXPECT_DOUBLE_EQ(t.reload().opacity, 0.6);
    auto *reset = child<QPushButton>(dialog, "resetHeatmap");
    EXPECT_FALSE(scroll->isAncestorOf(reset)); // in the footer: visible without scrolling
    EXPECT_TRUE(reset->isVisible());
    reset->click();
    EXPECT_DOUBLE_EQ(t.reload().opacity, model.defaultSettings().opacity);
    EXPECT_TRUE(dialog.selectSection("Advanced"));
}

// Only presets loaded data builds are offered; without a chart, the stored
// Manual preset remains visible but unavailable, with no selectable ladder.
TEST(HeatmapSettingsDialogTest, NoAvailabilityOffersNoPresets) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    HeatmapChartControls controls(&model);
    controls.setDialog(&dialog);
    auto *preset = child<QComboBox>(dialog, "manualTick");
    EXPECT_EQ(preset->count(), 1); // the stored Manual choice, no generic ladder
    EXPECT_EQ(preset->currentData().toLongLong(), model.settings().manualTick);
    EXPECT_EQ(preset->currentText(), "$1 (unavailable)");
    EXPECT_FALSE(preset->isEnabled());
    EXPECT_FALSE(preset->placeholderText().isEmpty());
    // Offered presets become selectable; nothing else is added.
    chartheader::TickSelectorState st;
    st.enabled = true;
    st.drawnUnits = 1000;
    st.manualUnits = 1000;
    st.offeredUnits = {1000, 2000, 5000};
    st.suggested = true;
    dialog.setTickSelectorState(st);
    EXPECT_EQ(preset->accessibleName(), "Suggested tick");
    st.suggested = false;
    dialog.setTickSelectorState(st);
    EXPECT_EQ(preset->accessibleName(), "Manual tick");
    EXPECT_EQ(preset->count(), 3);
    EXPECT_TRUE(preset->isEnabled());
    EXPECT_EQ(preset->currentData().toLongLong(), 1000);
}

// History only on the deep $10 grid (rule 4 offers its
// presets) and the default Manual $1: the $1 shows as unavailable, and only the
// offered presets are selectable, in the dialog and the header's tick menu alike.
TEST(HeatmapSettingsDialogTest, DeepOnlyHistoryOffersOnlyItsPresets) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    ASSERT_TRUE(model.apply({{"manualTick", 100}}).isEmpty());
    ASSERT_EQ(model.settings().manualTick, 100); // the configured default, $1
    HeatmapSettingsDialog dialog(&model, nullptr);
    HeaderStripModel header;
    chartheader::TickSelectorState st;
    st.enabled = true;
    st.manualUnits = model.settings().manualTick;
    st.drawnUnits = 100;
    st.offeredUnits = heatmap::manualPresetUnits(std::vector<int64_t>{1000}, 1'000'000); // deep $10 grid
    ASSERT_FALSE(st.offeredUnits.empty());
    dialog.setTickSelectorState(st);
    header.setTickSelectorState(st);
    emit header.controlsMenu()->aboutToShow();
    std::vector<int64_t> menuSelectable;
    for (QAction *preset : header.tickMenu()->findChildren<QAction *>("controlsTickPreset")) {
        if (preset->isChecked()) {
            EXPECT_EQ(preset->data().toLongLong(), 100);
            EXPECT_EQ(preset->text(), "$1 (unavailable)");
        }
        if (preset->isEnabled()) menuSelectable.push_back(preset->data().toLongLong());
    }
    EXPECT_EQ(menuSelectable, st.offeredUnits);
    EXPECT_EQ(header.presetText(), "$1 (unavailable)");
    for (QComboBox *combo : {child<QComboBox>(dialog, "manualTick")}) {
        EXPECT_EQ(combo->currentData().toLongLong(), 100);
        EXPECT_EQ(combo->currentText(), "$1 (unavailable)");
        auto *items = qobject_cast<QStandardItemModel *>(combo->model());
        ASSERT_NE(items, nullptr);
        std::vector<int64_t> selectable;
        for (int i = 0; i < combo->count(); ++i)
            if (items->item(i)->isEnabled()) selectable.push_back(combo->itemData(i).toLongLong());
        EXPECT_EQ(selectable, st.offeredUnits);
        for (const int64_t u : selectable) EXPECT_EQ(u % 1000, 0) << u;
    }
}

TEST(HeatmapSettingsDialogTest, BuildableSavedEthTickStaysHiddenInHeaderAndSettings) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    HeaderStripModel header;
    chartheader::TickSelectorState st;
    st.enabled = true;
    st.manualUnits = 250; // saved ETH 1h $2.50
    st.drawnUnits = 250;
    st.priceScale = 100;
    st.offeredUnits = heatmap::tickMenuPresetUnits("ETH-USD", 100,
        heatmap::manualPresetUnits(std::vector<int64_t>{10}, 10'000));
    st.shownBuildable = true;
    dialog.setTickSelectorState(st);
    header.setTickSelectorState(st);
    emit header.controlsMenu()->aboutToShow();
    EXPECT_EQ(header.presetText(), "$2.5 (hidden)");
    auto *combo = child<QComboBox>(dialog, "manualTick");
    EXPECT_EQ(combo->currentData().toLongLong(), 250);
    EXPECT_EQ(combo->currentText(), "$2.5 (hidden)");
    EXPECT_FALSE(qobject_cast<QStandardItemModel *>(combo->model())->item(combo->currentIndex())->isEnabled());
    bool found = false;
    for (QAction *preset : header.tickMenu()->findChildren<QAction *>("controlsTickPreset")) {
        if (preset->data().toLongLong() != 250) continue;
        found = true;
        EXPECT_TRUE(preset->isChecked());
        EXPECT_FALSE(preset->isEnabled());
        EXPECT_EQ(preset->toolTip(), "Not in the menu for this symbol; still drawn from your saved setting.");
    }
    EXPECT_TRUE(found);
}

// Heatmap reset includes the renderer's tone controls; TPO has
// a reset to the configured tpo values.
TEST(HeatmapSettingsDialogTest, ResetCoversRendererBackedControls) {
    TempStore t;
    t.config.gamma = 0.9;
    t.config.contrast = 1.4;
    t.config.shaderFloor = 0.02;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer ugr;
    ugr.candles()->setHeatmapGamma(2.5);
    ugr.candles()->setHeatmapContrast(3.0);
    ugr.candles()->setHeatmapShaderFloor(0.3);
    ugr.tpo()->setTpoTheme("sage");
    HeatmapSettingsDialog dialog(&model, &ugr);
    ClientTpoConfig tpo; // rainbow
    dialog.setTpoDefaults(tpo);
    child<QPushButton>(dialog, "resetHeatmap")->click();
    EXPECT_NEAR(ugr.candles()->gamma(), 0.9, 1e-9);
    EXPECT_NEAR(ugr.candles()->contrast(), 1.4, 1e-9);
    EXPECT_NEAR(ugr.candles()->shaderFloor(), 0.02, 1e-9);
    EXPECT_EQ(ugr.tpo()->tpoTheme(), "sage"); // other tabs untouched
    child<QPushButton>(dialog, "resetTPO")->click();
    EXPECT_EQ(ugr.tpo()->tpoTheme(), "rainbow");
    EXPECT_NEAR(ugr.candles()->gamma(), 0.9, 1e-9);
}

TEST(HeatmapSettingsDialogTest, EveryWidgetWritesItsSettingLiveAndSaved) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    std::vector<heatmap::HeatmapBudgets> applied;
    model.setBudgetSink([&](const heatmap::HeatmapBudgets &b) { applied.push_back(b); return true; });
    HeatmapSettingsDialog dialog(&model, nullptr);
    HeatmapChartControls controls(&model); // tick actions go through the controls
    model.selectSymbol("BTC-USD");
    model.notePrice("BTC-USD", 100'000);
    model.setContextProvider([] { return HeatmapSettingsModel::Context{"BTC-USD", 60'000}; });
    controls.setDialog(&dialog);
    QSignalSpy changed(&model, &HeatmapSettingsModel::changed);
    // Tick
    chartheader::TickSelectorState offered;
    offered.enabled = true;
    offered.manualUnits = 100;
    offered.offeredUnits = {100, 200, 500, 1000, 2000};
    dialog.setTickSelectorState(offered); // as a chart with loaded data reports
    auto *manual = child<QComboBox>(dialog, "manualTick");
    manual->setCurrentIndex(manual->findData(qlonglong(2000)));
    emit manual->activated(manual->currentIndex());
    // Look
    child<QComboBox>(dialog, "palettePreset")->setCurrentText("Monochrome");
    child<HeatmapGradientEditor>(dialog, "askGradient")->setStopColor(1, "#ff0000"); // selects Custom
    child<QDoubleSpinBox>(dialog, "sensitivityMax")->setValue(80);
    child<QDoubleSpinBox>(dialog, "sensitivityMin")->setValue(0.5);
    child<QDoubleSpinBox>(dialog, "opacity")->setValue(0.6);
    child<QCheckBox>(dialog, "smoothZoomOut")->setChecked(true);
    child<QSpinBox>(dialog, "crossfadeMs")->setValue(400);
    // Budgets
    child<QSpinBox>(dialog, "gpuCapBytes")->setValue(128);
    child<QSpinBox>(dialog, "uploadBudgetBytes")->setValue(2048);
    child<QSpinBox>(dialog, "cpuCeiling")->setValue(2048);
    // Live
    child<QSpinBox>(dialog, "liveMinIntervalMs")->setValue(750);
    // Debug
    child<QCheckBox>(dialog, "showTelemetry")->setChecked(true);

    const auto &s = model.settings();
    EXPECT_EQ(s.manualTick, 2000);
    EXPECT_EQ(s.palettePreset, "Custom");
    EXPECT_EQ(s.askGradient.back().color, "#ff0000");
    EXPECT_EQ(s.sensitivityMin, 0.5);
    EXPECT_EQ(s.sensitivityMax, 80);
    EXPECT_EQ(s.opacity, 0.6);
    EXPECT_TRUE(s.smoothZoomOut);
    EXPECT_EQ(s.crossfadeMs, 400);
    EXPECT_EQ(s.gpuCapBytes, 128 * MiB);
    EXPECT_EQ(s.uploadBudgetBytes, 2 * MiB);
    EXPECT_EQ(s.liveMinIntervalMs, 750);
    EXPECT_TRUE(s.showTelemetry);
    ASSERT_FALSE(applied.empty());
    EXPECT_EQ(applied.back().cpuCeiling, 2048 * MiB);
    EXPECT_EQ(changed.count(), 12); // one live notification per remaining chart-setting edit (CPU budget has its own signal)
    auto saved = s;
    saved.sensitivityMin = 0.05;
    saved.sensitivityMax = 50;
    saved.sensitivitySymbol.clear();
    saved.sensitivityReady = true;
    saved.manualTick = HeatmapChartSettings{}.manualTick;
    EXPECT_EQ(t.reloadTicks().get("BTC-USD", minute), 2000);
    EXPECT_FALSE(t.settings.contains("heatmap/main/manualTick"));
    EXPECT_EQ(t.reload(), saved);
    ASSERT_TRUE(t.store.loadSensitivity("BTC-USD"));
    EXPECT_EQ(t.store.loadSensitivity("BTC-USD")->min, 0.5);
    EXPECT_EQ(t.store.loadSensitivity("BTC-USD")->max, 80);

    // Crossfade off is crossfadeMs 0 (hard switch); on restores the ms value.
    child<QCheckBox>(dialog, "crossfadeOn")->setChecked(false);
    EXPECT_EQ(model.settings().crossfadeMs, 0);
    child<QCheckBox>(dialog, "crossfadeOn")->setChecked(true);
    EXPECT_EQ(model.settings().crossfadeMs, 400);
}

TEST(HeatmapSettingsDialogTest, ValidationUsesTheModelClampsAndRejectsBadInput) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    model.setBudgetSink([](const heatmap::HeatmapBudgets &) { return true; });
    HeatmapSettingsDialog dialog(&model, nullptr);
    // Min above max: the clamp raises max to 2 x min, and the widget shows it.
    child<QDoubleSpinBox>(dialog, "sensitivityMin")->setValue(100);
    EXPECT_EQ(model.settings().sensitivityMax, 200);
    EXPECT_EQ(child<QDoubleSpinBox>(dialog, "sensitivityMax")->value(), 200);
    // The upload budget never exceeds the GPU cap.
    child<QSpinBox>(dialog, "gpuCapBytes")->setValue(4);
    child<QSpinBox>(dialog, "uploadBudgetBytes")->setValue(64 * 1024);
    EXPECT_EQ(model.settings().uploadBudgetBytes, 4 * MiB);
    EXPECT_EQ(child<QSpinBox>(dialog, "uploadBudgetBytes")->value(), 4096);
    // An out-of-order gradient is refused whole: the model and the editor keep the old stops.
    auto *bid = child<HeatmapGradientEditor>(dialog, "bidGradient");
    const auto before = model.settings();
    bid->setStops({{0, "#000000"}, {0.8, "#202020"}, {1, "#00ffff"}});
    auto *middle = qobject_cast<QDoubleSpinBox *>(bid->table()->cellWidget(1, 0));
    ASSERT_NE(middle, nullptr);
    middle->setValue(1.0); // equal to the last stop: not strictly increasing
    EXPECT_EQ(model.settings().bidGradient, before.bidGradient);
    EXPECT_EQ(bid->stops(), before.bidGradient);
    EXPECT_TRUE(dialog.statusText().contains("Invalid gradient")) << dialog.statusText().toStdString();
    // Process budgets: a ceiling below decoded + spans changes nothing.
    child<QSpinBox>(dialog, "cpuCeiling")->setValue(100);
    EXPECT_EQ(model.budgets().cpuCeiling, model.defaultBudgets().cpuCeiling);
    EXPECT_TRUE(dialog.statusText().contains("CPU ceiling")) << dialog.statusText().toStdString();
}

TEST(HeatmapSettingsDialogTest, ResetRestoresOnlyItsTab) {
    TempStore t;
    t.store.save("main", nonDefaults());
    HeatmapSettingsModel model(t.store, "main", t.config);
    model.setBudgetSink([](const heatmap::HeatmapBudgets &) { return true; });
    auto b = model.budgets();
    b.cpuCeiling = 2048 * MiB;
    ASSERT_TRUE(model.setBudgets(b).isEmpty());
    UnifiedGridRenderer renderer;
    renderer.setSize({640, 320});
    renderer.setActiveSymbol("BTC-USD");
    renderer.view()->setTimeframe(int(minute));
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    HeatmapSettingsDialog dialog(&model, &renderer);
    controls.setDialog(&dialog);
    auto *layer = renderer.gpuHeatmapLayer();
    layer->setReferencePrice(100'150); // the reference default is $10, not 100 raw units
    auto snapshot = std::make_shared<heatmap::SpanSet>();
    snapshot->symbol = "BTC-USD";
    snapshot->tfMs = minute;
    snapshot->priceScale = 100;
    snapshot->priceScaleKnown = true;
    snapshot->resolution = {minute, 100, {{epoch, {{"test", heatmap::BucketState::Present,
                                                  {100}, 100, {{0, 100'000'000}}}}}}};
    const heatmap::gpu::ViewWindow view{double(epoch), double(epoch + minute), 100'140, 100'160};
    layer->setSurface(640, 320, 1);
    layer->chooseTickForTest(snapshot, {}, view);
    ASSERT_EQ(layer->manualTickUnits(), 1000);
    ASSERT_TRUE(t.store.saveManualTick("ETH-USD", minute, 50));
    ASSERT_TRUE(t.store.saveManualTick("BTC-USD", 5 * minute, 2500));
    const auto d = model.defaultSettings();
    const auto click = [&](const char *name) { child<QPushButton>(dialog, name)->click(); };

    for (const bool remembered : {false, true}) {
        SCOPED_TRACE(remembered ? "remembered $20" : "reference $10");
        if (remembered) controls.requestTickPreset(2000);
        click("resetTick");
        layer->chooseTickForTest(snapshot, {}, view);
        EXPECT_FALSE(layer->tickMemory().get("BTC-USD", minute));
        EXPECT_FALSE(model.manualTicks().get("BTC-USD", minute));
        EXPECT_FALSE(t.reloadTicks().get("BTC-USD", minute));
        EXPECT_FALSE(t.settings.contains("heatmap/manualTick/BTC-USD/60000"));
        EXPECT_EQ(layer->manualTickUnits(), 1000);
        EXPECT_EQ(layer->tickUnits(), 1000);
        EXPECT_EQ(t.reloadTicks().get("ETH-USD", minute), 50);
        EXPECT_EQ(t.reloadTicks().get("BTC-USD", 5 * minute), 2500);
        heatmap::gpu::HeatmapGpuLayer restarted;
        restarted.setSymbol("BTC-USD");
        restarted.setTimeframeMs(minute);
        restarted.setSurface(640, 320, 1);
        restarted.setTickMemory(t.reloadTicks());
        restarted.setReferencePrice(100'150);
        restarted.chooseTickForTest(snapshot, {}, view);
        EXPECT_EQ(restarted.tickUnits(), 1000) << "restart also uses the reference default";
    }
    auto s = model.settings();
    EXPECT_EQ(s.palettePreset, "Custom"); // other tabs untouched

    click("resetHeatmap");
    s = model.settings();
    EXPECT_EQ(s.palettePreset, d.palettePreset);
    EXPECT_EQ(s.bidGradient, d.bidGradient);
    EXPECT_EQ(s.sensitivityMin, d.sensitivityMin);
    EXPECT_EQ(s.opacity, d.opacity);
    EXPECT_EQ(s.crossfadeMs, d.crossfadeMs);
    EXPECT_EQ(s.showBandEdges, d.showBandEdges);
    EXPECT_EQ(s.gpuCapBytes, 256 * MiB);

    click("resetBudgets");
    s = model.settings();
    EXPECT_EQ(s.gpuCapBytes, d.gpuCapBytes);
    EXPECT_EQ(s.uploadBudgetBytes, d.uploadBudgetBytes);
    EXPECT_EQ(s.prefetchTiles, d.prefetchTiles);
    EXPECT_EQ(model.budgets().cpuCeiling, model.defaultBudgets().cpuCeiling);
    EXPECT_EQ(s.liveMinIntervalMs, 1200);

    click("resetLive");
    EXPECT_EQ(model.settings().liveMinIntervalMs, d.liveMinIntervalMs);
    EXPECT_NE(model.settings().showTelemetry, d.showTelemetry);

    click("resetDebug");
    EXPECT_EQ(model.settings().showTelemetry, d.showTelemetry);
    auto pendingDefaults = d;
    pendingDefaults.sensitivityReady = false;
    pendingDefaults.sensitivitySymbol = "BTC-USD";
    pendingDefaults.manualTick = 2000; // last explicit command payload; the resolved tick above is $10
    EXPECT_EQ(model.settings(), pendingDefaults)
        << QJsonDocument(heatmap::settingsJson(model.settings())).toJson().toStdString();
    EXPECT_EQ(t.reload(), d); // resets are saved
}

// The Agent API path (codec validation, then the model as MainWindowGPU does):
// the dialog and the header follow the settings object's changed() signal.
TEST(HeatmapSettingsDialogTest, ApiChangesReachTheDialogAndHeader) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    HeaderStripModel header;
    HeatmapChartControls controls(&model);
    controls.setHeader(&header);
    controls.setDialog(&dialog);
    AgentApi::Request request{"POST", "/api/v1/heatmap/settings", {},
                              R"({"palettePreset":"Fire","manualTick":1000,"crossfadeMs":0,
                                  "liveMinIntervalMs":2000,"persist":false})"};
    const auto validated = AgentApi::validateControl(request, std::nullopt);
    ASSERT_EQ(validated.status, 200) << validated.message.toStdString();
    ASSERT_TRUE(model.apply(validated.body.heatmapSettings, validated.body.persistHeatmapSettings).isEmpty());
    EXPECT_EQ(child<QComboBox>(dialog, "palettePreset")->currentText(), "Fire");
    EXPECT_EQ(child<QComboBox>(dialog, "manualTick")->currentData().toLongLong(), 1000);
    EXPECT_FALSE(child<QCheckBox>(dialog, "crossfadeOn")->isChecked());
    EXPECT_EQ(child<QSpinBox>(dialog, "liveMinIntervalMs")->value(), 2000);
    EXPECT_FALSE(header.tickAvailable());
    EXPECT_EQ(header.tickSelectorState().shownUnits(), 1000);
    EXPECT_EQ(t.reload().palettePreset, "Tide"); // persist:false
}

// --------------------------------------------------------- setting bindings
// An ordinary control is named after one settings key. It shows the model's value for that
// key, an edit writes that key alone (live and saved), and a change made elsewhere reaches
// the control without being written back.
struct BoundControl {
    const char *key;
    QJsonValue elsewhere; // a non-default value, set through the model
    QVariant shown;       // what the control shows for it
    QVariant edit;        // what the user then sets
    QJsonValue written;   // the setting that edit writes
};
bool sameSetting(const QJsonValue &a, const QJsonValue &b) {
    return a.isDouble() && b.isDouble() ? qAbs(a.toDouble() - b.toDouble()) < 1e-9 : a == b;
}
QString shownBy(QWidget *control) {
    if (auto *box = qobject_cast<QCheckBox *>(control)) return QVariant(box->isChecked()).toString();
    if (auto *combo = qobject_cast<QComboBox *>(control)) return combo->currentData().toString();
    return control->property("value").toString();
}
void editAsUser(QWidget *control, const QVariant &value) {
    if (auto *box = qobject_cast<QCheckBox *>(control)) {
        box->setChecked(value.toBool());
    } else if (auto *combo = qobject_cast<QComboBox *>(control)) {
        const int index = combo->findData(value);
        ASSERT_GE(index, 0) << value.toString().toStdString();
        combo->setCurrentIndex(index);
    } else {
        ASSERT_TRUE(control->setProperty("value", value));
    }
}

TEST(HeatmapSettingsBindings, OrdinaryControlsShowWriteAndFollowTheirOwnKey) {
    const std::vector<BoundControl> controls{
        // Chart
        {"showLabels", false, false, true, true},
        {"labelCurrency", "asset", "asset", "usd", "usd"},
        {"labelCurrencySymbol", true, true, false, false},
        {"footprintFill", "length", "length", "both", "both"},
        {"footprintIntensity", "window", "window", "bar", "bar"},
        {"footprintCandle", "full", "full", "spine", "spine"},
        {"footprintNumbers", false, false, true, true},
        {"footprintDustNotional", 5000.0, 5000.0, 123.45, 123.45},
        {"flowFooter", true, true, false, false},
        {"footerMode", "adaptive", "adaptive", "exact", "exact"},
        {"rsiStripPx", 120, 120, 80, 80},
        {"cvdStripPx", 64, 64, 128, 128},
        {"cvdReset", "week", "week", "day", "day"},
        {"cvdStyle", "area", "area", "line", "line"},
        {"cvdFillAnchor", "edge", "edge", "none", "none"},
        {"tradesAboveCandles", false, false, true, true},
        {"showPriceLine", false, false, true, true},
        {"crosshair", false, false, true, true},
        {"bubblePlacement", "slot", "slot", "auto", "auto"},
        {"showVolumeBars", false, false, true, true},
        {"volumePlacement", "pane", "pane", "overlay", "overlay"},
        {"volumeBandPercent", 19, 19, 31, 31},
        {"volumePanePx", 200, 200, 119, 119},
        {"volumeOpacity", 0.3, 30, 70, 0.7},
        {"candleBodyOpacity", 0.4, 40, 65, 0.65},
        {"candleBodyFraction", 0.5, 50, 60, 0.6},
        {"candleMaxBodyPx", 33, 33, 80, 80},
        {"candleWickWidth", 2, 2, 3, 3},
        {"textPadPx", 6, 6, 4, 4},
        {"showTrades", true, true, false, false},
        {"showLadder", true, true, false, false},
        {"ladderWidthPx", 105, 105, 60, 60},
        {"wallMultiple", 3.5, 3.5, 5, 5},
        {"extendHeatmap", true, true, false, false},
        {"paperPositionStyle", "band", "band", "tag", "tag"},
        {"skipStockWeekends", false, false, true, true},
        {"showStockSessions", false, false, true, true},
        {"stockPremarketOpacity", 0.25, 25, 0, 0},
        {"stockAfterHoursOpacity", 0.5, 50, 100, 1},
        {"stockOvernightOpacity", 0.01, 1, 12, 0.12},
        {"bubblesOverFootprint", "dim", "dim", "over", "over"},
        {"opacity", 0.25, 0.25, 0.6, 0.6},
        {"smoothZoomOut", true, true, false, false},
        // Live, Debug
        {"liveMinIntervalMs", 2000, 2000, 750, 750},
        {"showTelemetry", true, true, false, false},
    };
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    const auto defaults = heatmap::settingsJson(model.defaultSettings());
    QJsonObject elsewhere;
    for (const auto &c : controls) {
        ASSERT_TRUE(defaults.contains(c.key)) << c.key;
        ASSERT_FALSE(sameSetting(defaults[c.key], c.elsewhere)) << c.key << " needs a non-default value";
        ASSERT_FALSE(sameSetting(c.elsewhere, c.written)) << c.key << " needs an edit that changes it";
        elsewhere.insert(c.key, c.elsewhere);
    }
    ASSERT_TRUE(model.apply(elsewhere).isEmpty());
    const auto opened = heatmap::settingsJson(model.settings());
    QSignalSpy changed(&model, &HeatmapSettingsModel::changed);
    HeatmapSettingsDialog dialog(&model, nullptr);

    // Opening shows the saved values and writes nothing.
    EXPECT_EQ(changed.count(), 0);
    EXPECT_EQ(heatmap::settingsJson(model.settings()), opened);
    for (const auto &c : controls) {
        SCOPED_TRACE(c.key);
        auto *control = child<QWidget>(dialog, c.key);
        ASSERT_NE(control, nullptr);
        EXPECT_EQ(shownBy(control), c.shown.toString());
    }

    // An edit writes its own key, and only that key, live and saved.
    for (const auto &c : controls) {
        SCOPED_TRACE(c.key);
        const auto before = heatmap::settingsJson(model.settings());
        const auto notified = changed.count();
        editAsUser(dialog.findChild<QWidget *>(c.key), c.edit);
        const auto after = heatmap::settingsJson(model.settings());
        for (auto it = after.begin(); it != after.end(); ++it) {
            const QJsonValue now = it.value();
            if (it.key() == QLatin1String(c.key))
                EXPECT_TRUE(sameSetting(now, c.written)) << "wrote " << now.toVariant().toString().toStdString();
            else
                EXPECT_EQ(now, before[it.key()]) << "also changed " << it.key().toStdString();
        }
        EXPECT_EQ(changed.count(), notified + 1);
        const QJsonValue saved = heatmap::settingsJson(t.reload())[c.key];
        EXPECT_TRUE(sameSetting(saved, c.written)) << "saved " << saved.toVariant().toString().toStdString();
    }

    // A change made elsewhere, not saved, reaches the control and is not written back.
    for (const auto &c : controls) {
        SCOPED_TRACE(c.key);
        const auto saved = heatmap::settingsJson(t.reload());
        const auto notified = changed.count();
        ASSERT_TRUE(model.apply({{c.key, c.elsewhere}}, false).isEmpty());
        EXPECT_EQ(shownBy(dialog.findChild<QWidget *>(c.key)), c.shown.toString());
        EXPECT_EQ(changed.count(), notified + 1);
        EXPECT_TRUE(sameSetting(heatmap::settingsJson(model.settings())[c.key], c.elsewhere));
        EXPECT_EQ(heatmap::settingsJson(t.reload()), saved);
    }
}

// The keys each Reset restores, in order: what the buttons and tabKeys() must keep. showBandEdges
// and prefetchTiles have no control and are still reset with their tab; Tick and TPO own none.
const QStringList kVolumeAppearanceResetKeys{"volumeBandPercent", "volumeOpacity", "volumeUpColor", "volumeDownColor",
                                             "volumeConnected", "volumeCustomWidth", "volumeBodyFraction", "volumeMaxBodyPx"};
const std::vector<std::pair<const char *, QStringList>> kTabResetKeys{
    {"Chart", {"timeZoneId", "showPriceLine", "crosshair", "paperPositionStyle", "skipStockWeekends", "showStockSessions",
               "stockPremarketColor", "stockPremarketOpacity", "stockAfterHoursColor", "stockAfterHoursOpacity",
               "stockOvernightColor", "stockOvernightOpacity", "textMinPx", "textMaxPx", "textPadPx"}},
    {"Candles", {"candleStyle", "candleUpColor", "candleDownColor", "candleWickColor", "candleBodyOpacity",
                 "candleBodyFraction", "candleMaxBodyPx", "candleWickWidth"}},
    {"Volume", QStringList{"showVolumeBars", "volumePlacement", "volumePanePx"} + kVolumeAppearanceResetKeys},
    {"Heatmap", {"palettePreset", "bidGradient", "askGradient", "opacity", "crossfadeMs", "showBandEdges",
                 "smoothZoomOut", "extendHeatmap", "showLabels", "labelCurrency", "labelCurrencySymbol"}},
    {"Footprint", {"footprintFill", "footprintIntensity", "footprintCandle", "footprintNumbers", "footprintDustNotional"}},
    {"Order Flow", {"flowFooter", "footerMode", "cvdStripPx", "cvdReset", "cvdStyle", "cvdFillAnchor", "rsiStripPx",
                    "showLadder", "ladderWidthPx", "showWallRadar", "wallMultiple"}},
    {"Trades", {"showTrades", "bubblePlacement", "tradeMinNotional", "tradesAboveCandles", "bubblesOverFootprint"}},
    {"Tick", {}},
    {"Budgets", {"gpuCapBytes", "uploadBudgetBytes", "prefetchTiles"}},
    {"Live", {"liveMinIntervalMs"}},
    {"Debug", {"showTelemetry"}},
    {"TPO", {}},
};
// A valid, non-default value for every key above.
QJsonObject everyResetKeyChanged() {
    return {
        {"showTrades", true}, {"showLadder", true}, {"ladderWidthPx", 105}, {"showWallRadar", true},
        {"wallMultiple", 3.5}, {"extendHeatmap", true}, {"candleStyle", "hollow"},
        {"bubblePlacement", "slot"}, {"tradeMinNotional", 250}, {"tradesAboveCandles", false}, {"showPriceLine", false},
        {"crosshair", false}, {"showLabels", false}, {"labelCurrency", "asset"}, {"labelCurrencySymbol", true},
        {"textMinPx", 11}, {"textMaxPx", 20}, {"textPadPx", 4}, {"timeZoneId", "UTC"},
        {"candleUpColor", "#112233"}, {"candleDownColor", "#445566"}, {"candleWickColor", "#778899"},
        {"candleBodyOpacity", 0.5}, {"candleBodyFraction", 0.6}, {"candleMaxBodyPx", 40}, {"candleWickWidth", 2},
        {"showVolumeBars", false}, {"volumePlacement", "pane"}, {"volumePanePx", 120},
        {"footprintFill", "length"}, {"footprintIntensity", "window"}, {"footprintCandle", "full"},
        {"footprintNumbers", false}, {"footprintDustNotional", 123.45}, {"flowFooter", true}, {"cvdStripPx", 128},
        {"footerMode", "adaptive"}, {"rsiStripPx", 84},
        {"cvdReset", "week"}, {"cvdStyle", "area"}, {"cvdFillAnchor", "edge"},
        {"volumeBandPercent", 31}, {"volumeOpacity", 0.7}, {"volumeUpColor", "#FF9900"}, {"volumeDownColor", "#55BBFF"},
        {"volumeConnected", false}, {"volumeCustomWidth", true}, {"volumeBodyFraction", 0.9}, {"volumeMaxBodyPx", 105},
        {"palettePreset", "Custom"}, {"bidGradient", stopsJson({{0, "#000000"}, {0.5, "#103050"}, {1, "#40c0ff"}})},
        {"askGradient", stopsJson({{0, "#000000"}, {1, "#ff8000"}})}, {"opacity", 0.75}, {"crossfadeMs", 400},
        {"showBandEdges", true}, {"smoothZoomOut", true}, {"paperPositionStyle", "band"}, {"bubblesOverFootprint", "dim"},
        {"gpuCapBytes", qint64(256 * MiB)}, {"uploadBudgetBytes", qint64(4 * MiB)}, {"prefetchTiles", 3},
        {"liveMinIntervalMs", 1200}, {"showTelemetry", true},
        {"skipStockWeekends", false},
        {"showStockSessions", false}, {"stockPremarketColor", "#135790"}, {"stockPremarketOpacity", 0.2},
        {"stockAfterHoursColor", "#246801"}, {"stockAfterHoursOpacity", 0.3},
        {"stockOvernightColor", "#975310"}, {"stockOvernightOpacity", 0.4}};
}

TEST(HeatmapSettingsBindings, ResetListsKeepTheirKeysAndOrder) {
    const auto known = heatmap::settingsJson(HeatmapChartSettings{});
    QStringList all;
    for (const auto &[tab, keys] : kTabResetKeys) {
        EXPECT_EQ(HeatmapSettingsDialog::tabKeys(tab), keys) << tab;
        all += HeatmapSettingsDialog::tabKeys(tab);
    }
    EXPECT_TRUE(HeatmapSettingsDialog::tabKeys("chart").isEmpty());
    EXPECT_TRUE(HeatmapSettingsDialog::tabKeys(QString()).isEmpty());
    EXPECT_EQ(all.size(), 71);
    for (const auto &key : all) {
        // A reset skips a key the settings do not know without an error.
        EXPECT_TRUE(known.contains(key)) << key.toStdString();
        EXPECT_EQ(all.count(key), 1) << key.toStdString();
    }
}

TEST(HeatmapSettingsBindings, EachResetRestoresItsOwnKeysAndNoOthers) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    const auto defaults = heatmap::settingsJson(model.defaultSettings());
    const auto everywhere = everyResetKeyChanged();
    for (const auto &[tab, keys] : kTabResetKeys)
        for (const auto &key : keys) {
            ASSERT_TRUE(everywhere.contains(key)) << key.toStdString();
            ASSERT_NE(everywhere[key], defaults[key]) << key.toStdString() << " needs a non-default value";
        }
    const auto resets = [&](const QString &button, const QStringList &keys) {
        SCOPED_TRACE(button.toStdString());
        ASSERT_TRUE(model.apply(everywhere).isEmpty());
        const auto before = heatmap::settingsJson(model.settings());
        auto *reset = dialog.findChild<QPushButton *>(button);
        ASSERT_NE(reset, nullptr);
        reset->click();
        const auto after = heatmap::settingsJson(model.settings());
        const auto saved = heatmap::settingsJson(t.reload());
        for (auto it = after.begin(); it != after.end(); ++it) {
            const QJsonValue now = it.value();
            if (!keys.contains(it.key())) {
                EXPECT_EQ(now, before[it.key()]) << "also reset " << it.key().toStdString();
                continue;
            }
            EXPECT_EQ(now, defaults[it.key()]) << "kept " << it.key().toStdString();
            EXPECT_EQ(saved[it.key()], defaults[it.key()]) << "not saved " << it.key().toStdString();
        }
    };
    for (const auto &[tab, keys] : kTabResetKeys) resets(QStringLiteral("reset") + QString::fromLatin1(tab).remove(' '), keys);
    resets("volumeResetAppearance", kVolumeAppearanceResetKeys);
}

// ------------------------------------------- dialog look (UI brief, SET items)
int countColor(const QImage &image, const QRect &area, const QColor &color) {
    int n = 0;
    for (int y = area.top(); y <= area.bottom(); ++y)
        for (int x = area.left(); x <= area.right(); ++x) n += image.pixelColor(x, y) == color;
    return n;
}

// Exercise the same inherited table padding, font and sizing rules as the desktop.
class SettingsPresentation : public ::testing::Test {
protected:
    void SetUp() override {
        font = QFontDatabase::addApplicationFont(testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf"));
        ASSERT_GE(font, 0);
        const auto families = QFontDatabase::applicationFontFamilies(font);
        ASSERT_FALSE(families.isEmpty());
        qApp->setFont(QFont(families.first(), 10));
        qApp->setStyleSheet(DarkTheme{}.stylesheet());
    }
    void TearDown() override {
        qApp->setFont(previousFont);
        qApp->setStyleSheet(previousStyle);
        if (font >= 0) QFontDatabase::removeApplicationFont(font);
    }
    static void reveal(HeatmapSettingsDialog &dialog, QWidget *field) {
        dialog.resize(600, 720);
        dialog.show();
        for (int i = 0; i < dialog.tabs()->count(); ++i)
            if (dialog.tabs()->widget(i)->isAncestorOf(field)) dialog.tabs()->setCurrentIndex(i);
        QCoreApplication::processEvents();
        auto *scroll = qobject_cast<QScrollArea *>(dialog.tabs()->currentWidget());
        ASSERT_TRUE(scroll && scroll->isAncestorOf(field));
        scroll->ensureWidgetVisible(field);
        QCoreApplication::processEvents();
    }
    static void expectCaptionFits(QPushButton *button) {
        QStyleOptionButton option;
        option.initFrom(button);
        option.text = button->text();
        const auto contents = button->style()->subElementRect(QStyle::SE_PushButtonContents, &option, button);
        EXPECT_GE(contents.width(), button->fontMetrics().horizontalAdvance(button->text()));
    }
    int font = -1;
    QFont previousFont = qApp->font();
    QString previousStyle = qApp->styleSheet();
    TempStore store;
    HeatmapSettingsModel model{store.store, "main", store.config};
};

TEST_F(SettingsPresentation, CandlePreviewDrawsEachNamedStyleAndFollowsColourEdits) {
    UnifiedGridRenderer renderer;
    HeatmapSettingsDialog dialog(&model, &renderer);
    auto *preview = child<QWidget>(dialog, "candlePreview");
    auto *style = child<QComboBox>(dialog, "candleStyle");
    ASSERT_TRUE(preview && style);
    reveal(dialog, preview);
    ASSERT_EQ(style->count(), 3);
    for (int i = 0; i < style->count(); ++i) {
        EXPECT_EQ(style->itemText(i), chartheader::kCandleStyles[i].name);
        EXPECT_FALSE(style->itemIcon(i).isNull());
    }
    ASSERT_GE(preview->visibleRegion().boundingRect().width(), 240);
    ASSERT_GE(preview->height(), 72);
    ASSERT_TRUE(model.apply({{"candleUpColor", "#27BC92"}, {"candleDownColor", "#F34857"}}).isEmpty());
    const auto pixels = [&] {
        QCoreApplication::processEvents();
        return preview->grab().toImage();
    };
    renderer.candles()->setCandleStyle(0);
    const auto filled = pixels();
    const auto upPixels = [](const QImage &image) { return countColor(image, image.rect(), QColor("#27BC92")); };
    EXPECT_GT(upPixels(filled), 100);
    EXPECT_GT(countColor(filled, filled.rect(), QColor("#F34857")), 100);
    renderer.candles()->setCandleStyle(1);
    const auto hollow = pixels();
    EXPECT_GT(upPixels(hollow), 0);
    EXPECT_LT(upPixels(hollow), upPixels(filled));
    style->setCurrentIndex(2);
    const auto line = pixels();
    EXPECT_EQ(renderer.candles()->candleStyle(), 2);
    EXPECT_NE(line, hollow);
    EXPECT_NE(line, filled);
    EXPECT_GT(upPixels(line), 0);
    ASSERT_TRUE(model.apply({{"candleUpColor", "#7ABACE"}}).isEmpty());
    EXPECT_EQ(upPixels(pixels()), 0);
}

TEST_F(SettingsPresentation, ProfileHasARepresentativePreviewAndQuoteUnits) {
    model.selectSymbol("BTC-USD");
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *fill = child<QComboBox>(dialog, "footprintFill");
    auto *dust = child<QDoubleSpinBox>(dialog, "footprintDustNotional");
    ASSERT_TRUE(fill && dust);
    reveal(dialog, fill);
    EXPECT_EQ(fill->itemText(fill->findData("length")), "Profile (Length)");
    EXPECT_TRUE(dust->suffix().contains("USD")) << dust->suffix().toStdString();
    auto *preview = child<QWidget>(dialog, "footprintPreview");
    ASSERT_TRUE(preview);
    ASSERT_GE(preview->visibleRegion().boundingRect().width(), 240);
    const auto initial = preview->grab().toImage();
    fill->setCurrentIndex(fill->findData("length"));
    EXPECT_EQ(store.reload().footprintFill, "length");
    const auto profile = preview->grab().toImage();
    EXPECT_NE(initial, profile);
    child<QCheckBox>(dialog, "footprintNumbers")->click();
    EXPECT_NE(profile, preview->grab().toImage());
    model.selectSymbol("ETH-EUR");
    EXPECT_TRUE(dust->suffix().contains("EUR"));
}

TEST_F(SettingsPresentation, GroupHelpUsesPlainTextForHoverAndClick) {
    HeatmapSettingsDialog dialog(&model, nullptr);
    const auto help = dialog.findChildren<QToolButton *>("settingsHelp");
    ASSERT_FALSE(help.isEmpty());
    for (auto *button : help) {
        const auto text = button->toolTip();
        EXPECT_FALSE(text.isEmpty());
        EXPECT_FALSE(text.contains('<') || text.contains('>')) << text.toStdString();
        EXPECT_FALSE(text.contains("&amp;"));
        EXPECT_EQ(button->accessibleDescription(), text);
    }
}

TEST_F(SettingsPresentation, GradientRowsFitTextAndEditingPreservesTheOtherStops) {
    HeatmapSettingsDialog dialog(&model, nullptr);
    ASSERT_TRUE(model.apply({{"palettePreset", "Custom"},
        {"bidGradient", stopsJson({{0, "#001122"}, {.123456789, "#abcdef80"}, {1, "#22ACFF"}})}}).isEmpty());
    auto *bid = child<HeatmapGradientEditor>(dialog, "bidGradient");
    ASSERT_TRUE(bid);
    reveal(dialog, bid);
    auto *table = bid->table();
    auto *swatch = qobject_cast<QPushButton *>(table->cellWidget(1, 1));
    ASSERT_TRUE(swatch);
    EXPECT_GE(swatch->height(), swatch->fontMetrics().height() + 6);
    EXPECT_GE(swatch->width(), 64);
    EXPECT_EQ(bid->stops(), model.settings().bidGradient);
    auto *hex = qobject_cast<QLineEdit *>(table->cellWidget(1, 2));
    ASSERT_TRUE(hex);
    EXPECT_EQ(hex->text(), "#ABCDEF80");
    EXPECT_GE(hex->height(), hex->fontMetrics().height() + 6);
    hex->setFocus();
    hex->selectAll();
    QTest::keyClicks(hex, "#bada55");
    QTest::keyClick(hex, Qt::Key_Return);
    EXPECT_TRUE(dialog.isVisible());
    EXPECT_EQ(table->cellWidget(1, 2), hex);
    EXPECT_EQ(table->currentRow(), 1);
    const auto saved = store.reload();
    EXPECT_EQ(saved.bidGradient[1].color, "#BADA55");
    EXPECT_DOUBLE_EQ(saved.bidGradient[1].position, .123456789);
    EXPECT_EQ(saved.askGradient, model.defaultSettings().askGradient);
}

TEST_F(SettingsPresentation, LowFadeRoundTripsOnlyTheChosenEndpointIncludingPartialAlpha) {
    ASSERT_TRUE(model.apply({{"palettePreset", "Custom"},
        {"bidGradient", stopsJson({{0, "#1634487D"}, {.57, "#387896"}, {1, "#54DAFF"}})},
        {"askGradient", stopsJson({{0, "#000000"}, {1, "#F96622"}})}}).isEmpty());
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *fade = dialog.findChild<QCheckBox *>("bidGradientFadeLow");
    auto *ask = dialog.findChild<QCheckBox *>("askGradientFadeLow");
    ASSERT_TRUE(fade && ask);
    reveal(dialog, fade);
    EXPECT_FALSE(fade->isChecked());
    EXPECT_FALSE(ask->isChecked());
    const auto before = model.settings();
    fade->click();
    const auto saved = store.reload();
    auto expected = before.bidGradient;
    expected.front().color = "#16344800";
    EXPECT_EQ(saved.bidGradient, expected);
    EXPECT_EQ(saved.askGradient, before.askGradient);
    EXPECT_TRUE(fade->isChecked());
    fade->click();
    EXPECT_EQ(store.reload().bidGradient, before.bidGradient);
    auto *bid = child<HeatmapGradientEditor>(dialog, "bidGradient");
    bid->setStopColor(0, "#23456700");
    ASSERT_TRUE(fade->isChecked());
    fade->click();
    EXPECT_EQ(store.reload().bidGradient.front().color, "#234567");
    EXPECT_FALSE(fade->isChecked());
    EXPECT_EQ(store.reload().askGradient, before.askGradient);
}

TEST_F(SettingsPresentation, CompareBothActiveRampsAndRestoreOnlyOneCustomSide) {
    UnifiedGridRenderer renderer;
    HeatmapSettingsDialog dialog(&model, &renderer);
    ASSERT_TRUE(model.apply({{"palettePreset", "Electric"},
        {"bidGradient", stopsJson({{0, "#001122"}, {1, "#229966"}})},
        {"askGradient", stopsJson({{0, "#112233"}, {1, "#F96622"}})}}).isEmpty());
    auto *palette = child<QComboBox>(dialog, "palettePreset");
    auto *preview = child<QWidget>(dialog, "palettePreview");
    auto *bid = child<HeatmapGradientEditor>(dialog, "bidGradient");
    auto *ask = child<HeatmapGradientEditor>(dialog, "askGradient");
    ASSERT_TRUE(palette && preview && bid && ask);
    reveal(dialog, preview);
    ASSERT_GE(preview->visibleRegion().boundingRect().width(), 240);
    ASSERT_GE(preview->height(), 84);
    EXPECT_FALSE(bid->isVisible());
    EXPECT_FALSE(ask->isVisible());
    const auto electric = preview->grab().toImage();
    palette->setCurrentText("Fire");
    const auto fire = preview->grab().toImage();
    EXPECT_NE(fire, electric);
    renderer.candles()->setHeatmapGamma(1.8);
    EXPECT_NE(fire, preview->grab().toImage());
    child<QPushButton>(dialog, "editCustomGradient")->click();
    EXPECT_EQ(store.reload().palettePreset, "Custom");
    EXPECT_TRUE(bid->isVisible());
    EXPECT_FALSE(ask->isVisible());
    const auto custom = preview->grab().toImage();
    // Both sides share one 512-texel image. The bid half ends at texel 255,
    // which can differ by a channel value from the nominal final stop.
    const auto texels = heatmap::gpu::paletteTexels(heatmap::gpu::gradientsFor(model.settings()));
    for (int high : {255, 511}) {
        const QColor expected(texels[4 * high], texels[4 * high + 1], texels[4 * high + 2]);
        EXPECT_GT(countColor(custom, custom.rect(), expected), 2) << high;
    }
    const auto before = model.settings();
    child<QPushButton>(dialog, "editAskGradient")->click();
    EXPECT_FALSE(bid->isVisible());
    EXPECT_TRUE(ask->isVisible());
    child<QPushButton>(dialog, "askGradientDefaults")->click();
    const auto after = store.reload();
    EXPECT_EQ(after.palettePreset, "Custom");
    EXPECT_EQ(after.askGradient, model.defaultSettings().askGradient);
    EXPECT_EQ(after.bidGradient, before.bidGradient);
    EXPECT_TRUE(ask->isVisible());
    EXPECT_NE(custom, preview->grab().toImage());
}

TEST_F(SettingsPresentation, LiveGradientEditsMatchTheHeatmapAtBothSidesAndPartialOpacity) {
    namespace gpu = heatmap::gpu;
    UnifiedGridRenderer renderer;
    HeatmapSettingsDialog dialog(&model, &renderer);
    ASSERT_TRUE(model.apply({{"palettePreset", "Custom"}, {"opacity", 1},
        {"bidGradient", stopsJson({{0, "#112233"}, {.5, "#33FF33"}, {1, "#118899"}})},
        {"askGradient", stopsJson({{0, "#281710"}, {.5, "#FF4444"}, {1, "#884411"}})}}).isEmpty());
    auto *preview = child<QWidget>(dialog, "palettePreview");
    auto *bid = child<HeatmapGradientEditor>(dialog, "bidGradient");
    auto *ask = child<HeatmapGradientEditor>(dialog, "askGradient");
    ASSERT_TRUE(preview && bid && ask);
    reveal(dialog, preview);
    const auto sample = [&] {
        const auto image = preview->grab().toImage();
        const auto *look = renderer.candles();
        const auto &settings = model.settings();
        const auto palette = gpu::makePalette(gpu::gradientsFor(settings),
            {float(look->gamma()), float(look->contrast()), float(look->shaderFloor())});
        const auto base = chart::ChartLookSettings::chartBackground();
        const int left = preview->fontMetrics().horizontalAdvance("Ask") + 20;
        const int width = preview->width() - left - 10;
        std::array<QColor, 2> middle;
        for (int side : {0, 1}) {
            const int y = preview->height() * (side ? 75 : 40) / 100;
            for (double fraction : {.25, .5, .75}) {
                const int x = left + qRound(width * fraction);
                const int code = 1 + qRound((x + .5 - left) * 511 / width);
                const auto rgba = gpu::legacyRecordingColor(uint16_t(code | (side ? 0x8000 : 0)), {1, 511},
                                                             *palette, float(settings.opacity));
                const auto pixel = image.pixelColor(qFloor(x * image.devicePixelRatio()), qFloor(y * image.devicePixelRatio()));
                // One display column may straddle two adjacent ramp samples.
                EXPECT_NEAR(pixel.red(),   rgba[0] * 255 + (1 - rgba[3]) * base.red(), 5);
                EXPECT_NEAR(pixel.green(), rgba[1] * 255 + (1 - rgba[3]) * base.green(), 5);
                EXPECT_NEAR(pixel.blue(),  rgba[2] * 255 + (1 - rgba[3]) * base.blue(), 5);
                if (fraction == .5) middle[side] = pixel;
            }
        }
        return middle;
    };
    const auto before = sample();
    bid->setStopColor(1, "#DD2266");
    const auto changed = sample();
    EXPECT_NE(changed[0], before[0]);
    EXPECT_EQ(changed[1], before[1]);
    child<QPushButton>(dialog, "editAskGradient")->click();
    ask->setStopColor(1, "#32AEF080");
    const auto edited = sample();
    EXPECT_EQ(edited[0], changed[0]);
    EXPECT_NE(edited[1], changed[1]);
    renderer.candles()->setHeatmapGamma(1.4);
    ASSERT_TRUE(model.apply({{"opacity", .6}}).isEmpty());
    EXPECT_NE(sample(), edited);
}

TEST_F(SettingsPresentation, AcceptingAStalePickerDoesNotOverrideANewPreset) {
    HeatmapSettingsDialog dialog(&model, nullptr);
    ASSERT_TRUE(model.apply({{"palettePreset", "Custom"}}).isEmpty());
    auto *bid = child<HeatmapGradientEditor>(dialog, "bidGradient");
    reveal(dialog, bid);
    auto *swatch = qobject_cast<QPushButton *>(bid->table()->cellWidget(0, 1));
    ASSERT_TRUE(swatch);
    swatch->click();
    auto *picker = bid->findChild<QColorDialog *>();
    ASSERT_TRUE(picker && picker->isVisible());
    const auto saved = model.settings().bidGradient;
    ASSERT_TRUE(model.apply({{"palettePreset", "Fire"}}).isEmpty());
    picker->setCurrentColor(QColor("#AAF300"));
    picker->accept();
    EXPECT_EQ(store.reload().palettePreset, "Fire");
    EXPECT_EQ(store.reload().bidGradient, saved);
}

TEST_F(SettingsPresentation, GradientSelectionAndColourPickerKeepTheActiveRow) {
    HeatmapSettingsDialog dialog(&model, nullptr);
    ASSERT_TRUE(model.apply({{"palettePreset", "Custom"},
        {"bidGradient", stopsJson({{0, "#000000"}, {1, "#FFFFFF"}})}}).isEmpty());
    auto *bid = child<HeatmapGradientEditor>(dialog, "bidGradient");
    reveal(dialog, bid);
    auto *table = bid->table();
    auto *remove = child<QPushButton>(dialog, "bidGradientRemove");
    ASSERT_TRUE(table && remove);
    table->setCurrentCell(0, 0);
    EXPECT_FALSE(remove->isEnabled());
    bid->addStop();
    EXPECT_EQ(table->currentRow(), 1);
    ASSERT_EQ(table->rowCount(), 3);
    EXPECT_DOUBLE_EQ(store.reload().bidGradient[1].position, .5);
    EXPECT_EQ(store.reload().bidGradient[1].color, "#808080");
    EXPECT_TRUE(remove->isEnabled());
    auto *swatch = qobject_cast<QPushButton *>(table->cellWidget(1, 1));
    ASSERT_TRUE(swatch);
    swatch->click();
    auto *picker = bid->findChild<QColorDialog *>();
    ASSERT_TRUE(picker && picker->isVisible());
    picker->setCurrentColor(QColor(0x1A, 0x80, 0xB0, 0x99));
    picker->accept();
    EXPECT_EQ(store.reload().bidGradient[1].color, "#1A80B099");
    EXPECT_EQ(table->currentRow(), 1);
    EXPECT_EQ(table->cellWidget(1, 1), swatch);
    EXPECT_TRUE(dialog.isVisible());
    remove->click();
    EXPECT_EQ(table->rowCount(), 2);
    EXPECT_EQ(store.reload().bidGradient.front().color, "#000000");
    EXPECT_EQ(store.reload().bidGradient.back().color, "#FFFFFF");
    EXPECT_FALSE(remove->isEnabled());
}

TEST_F(SettingsPresentation, SearchFindsTheControlAndEscapeRestoresNavigation) {
    HeatmapSettingsDialog dialog(&model, nullptr);
    dialog.resize(720, 580);
    dialog.show();
    dialog.activateWindow();
    QCoreApplication::processEvents();
    auto *search = child<QLineEdit>(dialog, "settingsSearch");
    auto *rail = child<QListWidget>(dialog, "settingsSections");
    ASSERT_TRUE(search && rail);
    ASSERT_TRUE(rail->isVisible());
    QTest::keySequence(&dialog, QKeySequence::Find);
    ASSERT_TRUE(search->hasFocus());
    QTest::keyClicks(search, "dUsT");
    EXPECT_EQ(dialog.tabs()->tabText(dialog.tabs()->currentIndex()), "Footprint");
    QTest::keyClick(search, Qt::Key_Return);
    auto *dust = child<QDoubleSpinBox>(dialog, "footprintDustNotional");
    ASSERT_TRUE(dust);
    EXPECT_TRUE(dust->hasFocus());
    EXPECT_FALSE(dust->visibleRegion().isEmpty());
    QTest::keyClick(dust, Qt::Key_Escape);
    EXPECT_TRUE(dialog.isVisible());
    EXPECT_TRUE(search->text().isEmpty());
    QTest::keySequence(&dialog, QKeySequence::Find);
    QTest::keyClicks(search, "no-such-field");
    EXPECT_TRUE(child<QLabel>(dialog, "settingsEmpty")->isVisible());
    EXPECT_FALSE(dialog.tabs()->isVisible());
    QTest::keyClick(search, Qt::Key_Escape);
    EXPECT_TRUE(dialog.tabs()->isVisible());
    EXPECT_TRUE(dialog.isVisible());
    QTest::keyClick(search, Qt::Key_Escape);
    EXPECT_FALSE(dialog.isVisible());
}

TEST_F(SettingsPresentation, SectionsExposeTheFeatureAndKeepKeyboardAndCompactNavigation) {
    HeatmapSettingsDialog dialog(&model, nullptr);
    dialog.resize(600, 720);
    dialog.show();
    QCoreApplication::processEvents();
    auto *sections = child<QListWidget>(dialog, "settingsSections");
    auto *picker = child<QComboBox>(dialog, "settingsPicker");
    auto *search = child<QLineEdit>(dialog, "settingsSearch");
    ASSERT_TRUE(sections && picker && search);
    ASSERT_TRUE(sections->isVisible());
    EXPECT_FALSE(picker->isVisible());
    EXPECT_FALSE(dialog.tabs()->tabBar()->isVisible());
    const std::array<const char *, 10> names{"Chart", "Candles", "Volume", "Heatmap", "Footprint",
                                             "Order Flow", "Trades", "TPO", "Tick", "Advanced"};
    const std::array<const char *, 10> controls{"timeZoneId", "candleStyle", "volumePlacement", "sensitivityMin",
                                                 "footprintFill", "flowFooter", "showTrades", "tpoTheme",
                                                 "manualTick", "gpuCapBytes"};
    ASSERT_EQ(sections->count(), names.size());
    for (int i = 0; i < sections->count(); ++i) {
        SCOPED_TRACE(names[i]);
        EXPECT_EQ(sections->item(i)->text(), names[i]);
        sections->setCurrentRow(i);
        EXPECT_EQ(dialog.tabs()->currentIndex(), i);
        auto *field = child<QWidget>(dialog, controls[i]);
        EXPECT_TRUE(field && dialog.tabs()->currentWidget()->isAncestorOf(field));
    }
    sections->setCurrentRow(0);
    sections->setFocus();
    QTest::keyClick(sections, Qt::Key_Down);
    EXPECT_EQ(dialog.tabs()->tabText(dialog.tabs()->currentIndex()), "Candles");
    dialog.resize(480, 440);
    QCoreApplication::processEvents();
    EXPECT_FALSE(sections->isVisible());
    ASSERT_TRUE(picker->isVisible());
    EXPECT_EQ(picker->currentText(), "Candles");
    picker->setCurrentText("Heatmap");
    EXPECT_TRUE(child<QWidget>(dialog, "palettePreview")->isVisible());
    search->setText("cvd");
    EXPECT_EQ(picker->count(), 1);
    EXPECT_EQ(picker->currentText(), "Order Flow");
    dialog.resize(720, 580);
    QCoreApplication::processEvents();
    EXPECT_EQ(sections->currentItem()->text(), "Order Flow");
    EXPECT_EQ(search->text(), "cvd");
}

TEST_F(SettingsPresentation, DirectCandleSettingsFitBothWickButtonsOnFirstGrab) {
    for (const auto size : {QSize(702, 720), QSize(600, 720), QSize(480, 450)}) {
        SCOPED_TRACE(::testing::Message() << size.width() << "x" << size.height());
        HeatmapSettingsDialog dialog(&model, nullptr);
        dialog.resize(size);
        dialog.show();
        // A direct settings:Candles capture selects and grabs in the same event.
        ASSERT_TRUE(dialog.selectSection("Candles"));
        ASSERT_FALSE(dialog.grab().isNull());
        EXPECT_EQ(dialog.size(), size);
        // A field in the next group catches a late change to the height of the first group.
        auto *wickWidth = child<QSpinBox>(dialog, "candleWickWidth");
        ASSERT_TRUE(wickWidth);
        const auto origin = wickWidth->mapTo(&dialog, QPoint{});
        for (const auto *name : {"candleWickColor", "candleWickAuto"}) {
            SCOPED_TRACE(name);
            auto *button = child<QPushButton>(dialog, name);
            ASSERT_TRUE(button && button->isVisible());
            expectCaptionFits(button);
        }
        QCoreApplication::processEvents();
        EXPECT_EQ(wickWidth->mapTo(&dialog, QPoint{}), origin);
    }
}

// macOS renders 10 pt at 10 logical pixels. Exercise its actual text size
// even on an offscreen platform configured for a different logical DPI.
TEST_F(SettingsPresentation, SectionHeadersAndCompoundControlsFitBeforeTheNextEventLoop) {
    for (int pixels : {10, 13}) {
        SCOPED_TRACE(pixels);
        auto font = qApp->font();
        font.setPixelSize(pixels);
        qApp->setFont(font);
        HeatmapSettingsDialog dialog(&model, nullptr);
        auto *title = child<QLabel>(dialog, "settingsHeading");
        auto *rail = child<QListWidget>(dialog, "settingsSections");
        auto *picker = child<QComboBox>(dialog, "settingsPicker");
        auto *search = child<QLineEdit>(dialog, "settingsSearch");
        ASSERT_TRUE(title && rail && picker && search);
        dialog.resize(600, 720);
        dialog.show();
        QCoreApplication::processEvents();
        ASSERT_TRUE(rail->isVisible());
        for (int i = 0; i < rail->count(); ++i) {
            const auto name = rail->item(i)->text();
            SCOPED_TRACE(name.toStdString());
            ASSERT_TRUE(dialog.selectSection(name));
            // Deep links and native captures can inspect this page immediately.
            EXPECT_EQ(title->text(), name);
            EXPECT_GE(title->contentsRect().width() - 2 * title->margin(), title->fontMetrics().horizontalAdvance(name));
            const auto item = rail->visualItemRect(rail->item(i));
            EXPECT_GE(item.height(), 28);
            EXPECT_GE(item.width(), rail->fontMetrics().horizontalAdvance(name) + 26);
            auto *page = qobject_cast<QScrollArea *>(dialog.tabs()->currentWidget());
            ASSERT_TRUE(page);
            for (auto *spin : page->findChildren<QAbstractSpinBox *>()) {
                if (!spin->isVisible()) continue;
                SCOPED_TRACE(spin->objectName().toStdString());
                EXPECT_LE(spin->mapTo(page->viewport(), QPoint{}).x() + spin->width(), page->viewport()->width());
            }
            for (auto *box : page->findChildren<QCheckBox *>()) {
                if (!box->isVisible() || box->text().isEmpty()) continue;
                SCOPED_TRACE(box->text().toStdString());
                QStyleOptionButton style;
                style.initFrom(box);
                style.text = box->text();
                const auto indicator = box->style()->subElementRect(QStyle::SE_CheckBoxIndicator, &style, box);
                const auto text = box->style()->subElementRect(QStyle::SE_CheckBoxContents, &style, box);
                // QMacStyle can report a native check box size with negative
                // layout margins even when QSS paints a 16 px square.
                EXPECT_GE(box->height(), 20);
                EXPECT_GE(box->width(), 16 + 6 + box->fontMetrics().horizontalAdvance(box->text()) + 2);
                EXPECT_TRUE(box->rect().contains(indicator));
                EXPECT_GE(text.left() - indicator.right() - 1, 4);
                EXPECT_GE(text.width(), box->fontMetrics().horizontalAdvance(box->text()));
                EXPECT_GE(text.height(), box->fontMetrics().height());
            }
        }
        ASSERT_TRUE(dialog.selectSection("Heatmap"));
        auto *box = child<QCheckBox>(dialog, "crossfadeOn");
        auto *duration = child<QSpinBox>(dialog, "crossfadeMs");
        ASSERT_TRUE(box && duration);
        EXPECT_GE(duration->mapTo(&dialog, QPoint{}).x() - box->mapTo(&dialog, QPoint{}).x() - box->width(), 6);
        dialog.resize(480, 440);
        QCoreApplication::processEvents();
        ASSERT_TRUE(picker->isVisible());
        ASSERT_TRUE(dialog.selectSection("Chart"));
        search->setFocus();
        for (int i = 0; i < rail->count(); ++i) {
            const auto name = rail->item(i)->text();
            SCOPED_TRACE(name.toStdString());
            EXPECT_EQ(picker->currentText(), name);
            QStyleOptionComboBox option;
            option.initFrom(picker);
            option.currentText = name;
            const auto edit = picker->style()->subControlRect(QStyle::CC_ComboBox, &option,
                                                             QStyle::SC_ComboBoxEditField, picker);
            EXPECT_GE(edit.width(), picker->fontMetrics().horizontalAdvance(name));
            QTest::keyClick(search, Qt::Key_Down);
        }
    }
}

TEST_F(SettingsPresentation, SwatchHexUsesHighContrastInkOnTheActualFill) {
    HeatmapSettingsDialog dialog(&model, nullptr);
    const auto check = [&](const char *name, QColor fill, QColor text) {
        SCOPED_TRACE(name);
        auto *swatch = child<QPushButton>(dialog, name);
        ASSERT_TRUE(swatch);
        reveal(dialog, swatch);
        expectCaptionFits(swatch);
        const auto image = swatch->grab().toImage();
        const auto inside = image.rect().adjusted(5, 5, -5, -5);
        EXPECT_GT(countColor(image, inside, fill), 50);
        // Test rendered pixels, including inherited button styles and antialiasing.
        int inkPixels = 0;
        for (int y = inside.top(); y <= inside.bottom(); ++y)
            for (int x = inside.left(); x <= inside.right(); ++x) {
                const auto c = image.pixelColor(x, y);
                inkPixels += std::abs(c.red() - text.red()) < 60 && std::abs(c.green() - text.green()) < 60
                             && std::abs(c.blue() - text.blue()) < 60;
            }
        EXPECT_GT(inkPixels, 4);
    };
    check("candleUpColor", QColor("#2EBD85"), Qt::black);
    check("candleDownColor", QColor("#F6465D"), Qt::black);
    check("volumeUpColor", QColor("#2EBD85"), Qt::black);
    ASSERT_TRUE(model.apply({{"candleUpColor", "#18304A"}, {"candleWickColor", "#FFFABC"}}).isEmpty());
    check("candleUpColor", QColor("#18304A"), Qt::white);
    check("candleWickColor", QColor("#FFFABC"), Qt::black);
    check("volumeUpColor", QColor("#18304A"), Qt::white);
}

TEST_F(SettingsPresentation, BookAndTradeControlsFollowTheSharedModelAndResetIndependently) {
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *ladder = child<QCheckBox>(dialog, "showLadder");
    auto *walls = child<QCheckBox>(dialog, "showWallRadar");
    auto *width = child<QSpinBox>(dialog, "ladderWidthPx");
    auto *factor = child<QDoubleSpinBox>(dialog, "wallMultiple");
    auto *trades = child<QCheckBox>(dialog, "showTrades");
    auto *extend = child<QCheckBox>(dialog, "extendHeatmap");
    ASSERT_TRUE(ladder && walls && width && factor && trades && extend);
    EXPECT_FALSE(ladder->isChecked());
    QSignalSpy changed(&model, &HeatmapSettingsModel::changed);
    walls->click();
    EXPECT_EQ(changed.count(), 1);
    EXPECT_TRUE(ladder->isChecked());
    EXPECT_TRUE(store.reload().showWallRadar);
    width->setValue(105);
    factor->setValue(3.5);
    trades->click();
    extend->click();
    const auto saved = store.reload();
    EXPECT_EQ(saved.ladderWidthPx, 105);
    EXPECT_DOUBLE_EQ(saved.wallMultiple, 3.5);
    EXPECT_TRUE(saved.showTrades);
    EXPECT_TRUE(saved.extendHeatmap);
    child<QPushButton>(dialog, "resetOrderFlow")->click();
    EXPECT_FALSE(ladder->isChecked());
    EXPECT_FALSE(walls->isChecked());
    EXPECT_TRUE(trades->isChecked());
    EXPECT_TRUE(extend->isChecked());
    EXPECT_EQ(width->value(), model.defaultSettings().ladderWidthPx);
    EXPECT_EQ(factor->value(), model.defaultSettings().wallMultiple);
}

TEST_F(SettingsPresentation, ActiveSymbolUnitsAndSmallLiquidityValuesRemainReadable) {
    model.selectSymbol("BTC-USD");
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *low = child<QDoubleSpinBox>(dialog, "sensitivityMin");
    auto *high = child<QDoubleSpinBox>(dialog, "sensitivityMax");
    auto *dust = child<QDoubleSpinBox>(dialog, "footprintDustNotional");
    auto *trades = child<QDoubleSpinBox>(dialog, "tradeMinNotional");
    ASSERT_TRUE(low && high && dust && trades);
    ASSERT_TRUE(model.apply({{"sensitivityMin", .000000001}, {"sensitivityMax", .0000045},
                             {"tradeMinNotional", 25000}}).isEmpty());
    EXPECT_DOUBLE_EQ(low->value(), .000000001);
    EXPECT_DOUBLE_EQ(high->value(), .0000045);
    for (auto *field : {low, high, dust, trades}) {
        SCOPED_TRACE(field->objectName().toStdString());
        reveal(dialog, field);
        const auto value = field->text();
        EXPECT_TRUE(value.endsWith(field == dust || field == trades ? " USD" : " BTC"));
        auto *edit = field->findChild<QLineEdit *>();
        ASSERT_TRUE(edit);
        EXPECT_GE(edit->contentsRect().width() - edit->textMargins().left() - edit->textMargins().right() - 4,
                  edit->fontMetrics().horizontalAdvance(value));
    }
    model.selectSymbol("ETH-EUR");
    EXPECT_EQ(low->suffix(), " ETH");
    EXPECT_EQ(high->suffix(), " ETH");
    EXPECT_EQ(dust->suffix(), " EUR");
    EXPECT_EQ(trades->suffix(), " EUR");
}

TEST_F(SettingsPresentation, AllFeaturesFitCompactAndDesktopWindowsWithDesktopFontAndTheme) {
    model.selectSymbol("BTC-USD");
    ASSERT_TRUE(model.apply({{"palettePreset", "Custom"}, {"footprintDustNotional", 2500},
                             {"tradeMinNotional", 25000}, {"volumePlacement", "pane"},
                             {"showVolumeBars", true}, {"volumeCustomWidth", true}}).isEmpty());
    HeatmapSettingsDialog dialog(&model, nullptr);
    dialog.show();
    for (auto size : {QSize(600, 720), QSize(480, 450), QSize(860, 640)}) {
        SCOPED_TRACE(::testing::Message() << size.width() << "x" << size.height());
        dialog.resize(size);
        QCoreApplication::processEvents();
        EXPECT_EQ(dialog.size(), size);
        for (int i = 0; i < dialog.tabs()->count(); ++i) {
            dialog.tabs()->setCurrentIndex(i);
            QCoreApplication::processEvents();
            SCOPED_TRACE(dialog.tabs()->tabText(i).toStdString());
            auto *page = qobject_cast<QScrollArea *>(dialog.tabs()->currentWidget());
            ASSERT_TRUE(page);
            EXPECT_EQ(page->horizontalScrollBar()->maximum(), 0)
                << "page=" << page->widget()->minimumSizeHint().width() << " viewport=" << page->viewport()->width();
            for (auto *button : page->findChildren<QAbstractButton *>()) {
                if (!button->isVisible() || button->text().isEmpty()) continue;
                SCOPED_TRACE(button->objectName().toStdString());
                EXPECT_GE(button->width(), button->fontMetrics().horizontalAdvance(button->text()));
                EXPECT_GE(button->height(), button->fontMetrics().height());
            }
            for (auto *spin : page->findChildren<QAbstractSpinBox *>()) {
                if (!spin->isVisible()) continue;
                auto *edit = spin->findChild<QLineEdit *>();
                ASSERT_TRUE(edit);
                SCOPED_TRACE(spin->objectName().toStdString());
                const int available = edit->contentsRect().width() - edit->textMargins().left() - edit->textMargins().right() - 4;
                EXPECT_GE(available, edit->fontMetrics().horizontalAdvance(edit->text())) << edit->text().toStdString();
            }
        }
    }
}

TEST_F(SettingsPresentation, DeepLinksResolveLegacySectionsAndClearOnlyValidSearches) {
    HeatmapSettingsDialog dialog(&model, nullptr);
    dialog.resize(520, 340);
    dialog.show();
    QCoreApplication::processEvents();
    auto *search = child<QLineEdit>(dialog, "settingsSearch");
    ASSERT_TRUE(search);
    search->setText("dust");
    EXPECT_FALSE(dialog.selectSection("footprint"));
    EXPECT_FALSE(dialog.selectSection("Order+Flow"));
    EXPECT_FALSE(dialog.selectSection(""));
    EXPECT_EQ(search->text(), "dust");
    for (const auto &[key, name, field] : std::vector<std::tuple<QString, QString, QString>>{
             {"Chart", "Chart", "timeZoneId"}, {"Look", "Heatmap", "sensitivityMin"},
             {"Live", "Tick", "liveMinIntervalMs"}, {"Debug", "Advanced", "showTelemetry"},
             {"Budgets", "Advanced", "gpuCapBytes"}, {"Order Flow", "Order Flow", "flowFooter"},
             {"CVD", "Order Flow", "cvdStripPx"}, {"RSI", "Order Flow", "rsiStripPx"},
             {"Flow footer", "Order Flow", "flowFooter"},
             {"Volume", "Volume", "showVolumeBars"}, {"Candles", "Candles", "candleStyle"},
             {"Heatmap", "Heatmap", "sensitivityMax"}, {"Trades", "Trades", "showTrades"},
             {"Tick", "Tick", "manualTick"}, {"Advanced", "Advanced", "gpuCapBytes"},
             {"TPO", "TPO", "tpoTheme"}, {"Footprint", "Footprint", "footprintFill"}}) {
        SCOPED_TRACE(key.toStdString());
        ASSERT_TRUE(dialog.selectSection(key));
        QCoreApplication::processEvents();
        EXPECT_TRUE(search->text().isEmpty());
        EXPECT_EQ(dialog.tabs()->tabText(dialog.tabs()->currentIndex()), name);
        auto *control = dialog.findChild<QWidget *>(field);
        ASSERT_TRUE(control);
        EXPECT_FALSE(control->visibleRegion().isEmpty());
    }
}

// SET-1: off is an empty box; on is a white tick on the selection fill with an
// accent border, not a solid accent square.
TEST(HeatmapSettingsDialogLook, CheckedBoxShowsAWhiteTickOnTheSelectionFill) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    ASSERT_TRUE(dialog.selectSection("Heatmap"));
    dialog.show();
    QCoreApplication::processEvents();
    auto *box = child<QCheckBox>(dialog, "showLabels");
    ASSERT_TRUE(box->isChecked());
    QStyleOptionButton option;
    option.initFrom(box);
    const QRect indicator = box->style()->subElementRect(QStyle::SE_CheckBoxIndicator, &option, box);
    ASSERT_GE(indicator.width(), 12);
    const int area = indicator.width() * indicator.height();
    const QImage on = box->grab().toImage();
    int white = 0;
    for (int y = indicator.top(); y <= indicator.bottom(); ++y)
        for (int x = indicator.left(); x <= indicator.right(); ++x) {
            const QColor c = on.pixelColor(x, y);
            white += c.red() > 220 && c.green() > 220 && c.blue() > 220;
        }
    EXPECT_GT(countColor(on, indicator, theme::sel()), area / 4) << "selection fill";
    EXPECT_GT(countColor(on, indicator, theme::accent()), 0) << "accent border";
    EXPECT_LT(countColor(on, indicator, theme::accent()), area / 2) << "not a solid accent square";
    EXPECT_GT(white, 4) << "white tick";
    box->setChecked(false);
    const QImage off = box->grab().toImage();
    EXPECT_GT(countColor(off, indicator, theme::raised()), area / 2) << "empty raised box";
    EXPECT_EQ(countColor(off, indicator, theme::sel()), 0);
}

// Close is the only primary button. Independent reset actions stay in the
// quiet footer. Log settings stays in the Advanced page.
TEST(HeatmapSettingsDialogLook, CloseIsTheOnlyPrimaryAndResetIsAQuietFooterAction) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    dialog.resize(640, 600);
    dialog.show();
    QCoreApplication::processEvents();
    const auto fill = [](QPushButton *button) {
        return button->grab().toImage().pixelColor(button->width() - 3, button->height() / 2);
    };
    auto *close = child<QPushButton>(dialog, "settingsClose");
    ASSERT_TRUE(close);
    EXPECT_EQ(fill(close), theme::primary());
    for (int tab = 0; tab < dialog.tabs()->count(); ++tab) {
        dialog.tabs()->setCurrentIndex(tab);
        QCoreApplication::processEvents();
        const QString name = dialog.tabs()->tabText(tab);
        SCOPED_TRACE(name.toStdString());
        QStringList expected{"reset" + QString(name).remove(' ')};
        if (name == "Tick") expected << "resetLive";
        if (name == "Advanced") expected = {"resetBudgets", "resetDebug"};
        int visibleResets = 0;
        for (auto *button : dialog.findChildren<QPushButton *>()) {
            if (!button->objectName().startsWith("reset") || !button->isVisible()) continue;
            ++visibleResets;
            EXPECT_TRUE(expected.contains(button->objectName()));
            EXPECT_FALSE(dialog.tabs()->isAncestorOf(button));
            EXPECT_LE(button->height(), close->height());
            EXPECT_NE(fill(button), theme::primary());
        }
        EXPECT_EQ(visibleResets, expected.size());
        for (const auto &key : expected) {
            auto *reset = child<QPushButton>(dialog, key.toUtf8().constData());
            ASSERT_TRUE(reset);
            EXPECT_TRUE(reset->isVisible());
            if (key == expected.first()) EXPECT_LT(reset->mapTo(&dialog, QPoint()).x(), dialog.width() / 4);
        }
        for (auto *button : dialog.tabs()->currentWidget()->findChildren<QPushButton *>())
            if (button->isVisible()) EXPECT_NE(fill(button), theme::primary()) << button->objectName().toStdString();
    }
    auto *log = child<QPushButton>(dialog, "logSettings");
    ASSERT_TRUE(log);
    int logTab = -1;
    for (int tab = 0; tab < dialog.tabs()->count(); ++tab)
        if (dialog.tabs()->widget(tab)->isAncestorOf(log)) logTab = tab;
    EXPECT_EQ(dialog.tabs()->tabText(logTab), "Advanced");
}

// SET-4: one form grid on every tab, sections included: a 136 px right-aligned
// label column, 8 px to the fields, 8 px between rows.
TEST(HeatmapSettingsDialogLook, EveryTabSharesOneRightAlignedFormGrid) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapSettingsDialog dialog(&model, &renderer);
    dialog.resize(720, 760);
    dialog.show();
    for (int tab = 0; tab < dialog.tabs()->count(); ++tab) {
        dialog.tabs()->setCurrentIndex(tab);
        QCoreApplication::processEvents();
        SCOPED_TRACE(dialog.tabs()->tabText(tab).toStdString());
        QWidget *page = qobject_cast<QScrollArea *>(dialog.tabs()->widget(tab))->widget();
        std::set<int> labelEnds, fieldStarts;
        QStringList where; // label text @ label end / field start, for a failure message
        int rows = 0;
        for (auto *form : page->findChildren<QFormLayout *>()) {
            EXPECT_EQ(form->horizontalSpacing(), 8);
            EXPECT_EQ(form->verticalSpacing(), 8);
            for (int row = 0; row < form->rowCount(); ++row) {
                auto *labelItem = form->itemAt(row, QFormLayout::LabelRole);
                auto *fieldItem = form->itemAt(row, QFormLayout::FieldRole);
                if (!fieldItem || form->itemAt(row, QFormLayout::SpanningRole)) continue; // a section
                ASSERT_TRUE(labelItem) << "a field without the label column, row " << row;
                auto *label = qobject_cast<QLabel *>(labelItem->widget());
                ASSERT_TRUE(label);
                if (!label->isVisible()) continue;
                ++rows;
                EXPECT_EQ(label->width(), 136) << label->text().toStdString();
                EXPECT_TRUE(label->alignment() & Qt::AlignRight) << label->text().toStdString();
                const int labelEnd = label->mapTo(page, QPoint(label->width(), 0)).x();
                const int fieldStart = form->parentWidget()->mapTo(page, fieldItem->geometry().topLeft()).x();
                labelEnds.insert(labelEnd);
                fieldStarts.insert(fieldStart);
                where << QStringLiteral("%1@%2/%3").arg(label->text()).arg(labelEnd).arg(fieldStart);
            }
        }
        EXPECT_GT(rows, 0);
        EXPECT_EQ(labelEnds.size(), 1u) << "labels end at one x: " << where.join(", ").toStdString();
        EXPECT_EQ(fieldStarts.size(), 1u) << "fields start at one x: " << where.join(", ").toStdString();
        if (labelEnds.size() == 1 && fieldStarts.size() == 1) EXPECT_EQ(*fieldStarts.begin() - *labelEnds.begin(), 8);
    }
}

// SET-2: no permanent help paragraphs; the dialog says one sentence, and each
// group's longer explanation sits behind its "?".
TEST(HeatmapSettingsDialogLook, LongHelpSitsBehindAQuestionMarkPerGroup) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    EXPECT_EQ(child<QLabel>(dialog, "settingsNote")->text(), "Changes take effect immediately.");
    for (int tab = 0; tab < dialog.tabs()->count(); ++tab)
        for (auto *label : dialog.tabs()->widget(tab)->findChildren<QLabel *>())
            EXPECT_FALSE(label->text().contains(". ")) << "a paragraph on " << dialog.tabs()->tabText(tab).toStdString()
                                                       << ": " << label->text().toStdString();
    QStringList help;
    for (auto *button : dialog.findChildren<QToolButton *>("settingsHelp")) {
        EXPECT_EQ(button->text(), "?");
        help << button->toolTip();
    }
    for (const char *phrase : {"Their size grows with the cell", "The first suggestion is near 0.01%",
                               "Picking a preset saves it for this symbol and timeframe",
                               "Choose Adaptive or a manual price per row in Footprint → Tick size",
                               "at most the GPU cap", "each tier is 1..4096 MiB", "back off to at least 5 s",
                               "Theme and style are saved for every chart"})
        EXPECT_TRUE(help.join('\n').contains(phrase)) << phrase;
}

// SET-6: plain names (labels and choices only; keys and values unchanged) and an
// Advanced group for internal tuning.
TEST(HeatmapSettingsDialogLook, PlainNamesAndAnAdvancedGroupForInternals) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    QStringList names;
    for (auto *label : dialog.findChildren<QLabel *>()) names << label->text();
    for (auto *group : dialog.findChildren<QGroupBox *>()) names << group->title();
    for (const char *internal : {"Hysteresis", "Shader", "TPO Bracket", "TPO Session", "device pixels", "Live min",
                                 "(0–1)", "quote currency"})
        for (const auto &name : names) EXPECT_FALSE(name.contains(internal)) << name.toStdString();
    EXPECT_FALSE(dialog.findChild<QGroupBox *>("tickAdvanced"));
    EXPECT_TRUE(child<QGroupBox>(dialog, "lookAdvanced")->title().startsWith("Advanced"));
    for (const char *key : {"footprintFill", "footprintIntensity", "footprintCandle", "cvdReset", "cvdStyle", "cvdFillAnchor"}) {
        auto *combo = child<QComboBox>(dialog, key);
        for (int i = 0; i < combo->count(); ++i)
            EXPECT_NE(combo->itemText(i), combo->itemData(i).toString()) << key << " shows its raw value";
    }
    auto *reset = child<QComboBox>(dialog, "cvdReset");
    EXPECT_EQ(reset->itemText(reset->findData("day")), "Day");
    // The keys stay: picking a plain name still writes the setting value.
    reset->setCurrentIndex(reset->findData("session"));
    EXPECT_EQ(model.settings().cvdReset, "session");
}

// SET-5: fields outside tables share one height and three preferred widths;
// combos with longer choices can grow, and the searchable zone fits full IANA IDs.
TEST(HeatmapSettingsDialogLook, FieldsShareOneHeightAndPreferredWidths) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapSettingsDialog dialog(&model, &renderer);
    chartheader::TickSelectorState ticks;
    ticks.enabled = true;
    ticks.offeredUnits = {100, 500};
    ticks.drawnUnits = 100;
    ticks.priceScale = 100;
    dialog.setTickSelectorState(ticks); // refills the preset combo
    int fields = 0;
    for (auto *field : dialog.tabs()->findChildren<QWidget *>()) {
        if (!qobject_cast<QComboBox *>(field) && !qobject_cast<QAbstractSpinBox *>(field)) continue;
        bool inTable = false;
        for (auto *p = field->parentWidget(); p; p = p->parentWidget()) inTable = inTable || qobject_cast<QTableWidget *>(p);
        if (inTable) continue;
        ++fields;
        SCOPED_TRACE(field->objectName().toStdString());
        EXPECT_EQ(field->minimumHeight(), 24);
        EXPECT_EQ(field->maximumHeight(), 24);
        EXPECT_EQ(field->minimumWidth(), field->maximumWidth());
        if (field->objectName() == "timeZoneId") {
            EXPECT_GE(field->minimumWidth(), field->fontMetrics().horizontalAdvance("America/Argentina/Buenos_Aires") + 30);
            continue;
        }
        if (field->minimumWidth() > 128) {
            EXPECT_TRUE(qobject_cast<QComboBox *>(field) || qobject_cast<QDoubleSpinBox *>(field));
            EXPECT_GE(field->minimumWidth(), HeatmapSettingsDialog::fieldWidth(field));
        } else {
            EXPECT_TRUE(field->minimumWidth() == 72 || field->minimumWidth() == 96 || field->minimumWidth() == 128)
                << field->minimumWidth();
        }
    }
    EXPECT_GT(fields, 30);
    ASSERT_TRUE(dialog.selectSection("Tick"));
    dialog.show();
    QCoreApplication::processEvents();
    auto *spin = child<QComboBox>(dialog, "manualTick");
    const QImage pixels = spin->grab().toImage();
    EXPECT_EQ(pixels.pixelColor(3, spin->height() / 2), theme::raised()) << "raised fill";
    EXPECT_EQ(pixels.pixelColor(spin->width() / 2, 0), theme::line()) << "line border";
}

TEST(HeatmapSettingsDialogLook, EveryComboFitsEveryChoiceAndPagesFitTheViewport) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    dialog.resize(600, 720);
    dialog.setTickSelectorState({}); // "No presets" is painted with no current item.
    dialog.show();
    QCoreApplication::processEvents();

    // A choice is its text plus its icon and Qt's 4 px gap; an icon-only choice is the icon.
    int iconChoices = 0;
    const auto checkCombo = [&iconChoices](QComboBox *combo) {
        SCOPED_TRACE(combo->objectName().toStdString());
        int longest = 0;
        for (int i = 0; i < combo->count(); ++i) {
            const bool icon = !combo->itemIcon(i).isNull();
            iconChoices += icon && !combo->itemText(i).isEmpty();
            longest = std::max(longest, combo->fontMetrics().horizontalAdvance(combo->itemText(i))
                                            + (icon ? combo->iconSize().width() + 4 : 0));
        }
        longest = std::max(longest, combo->fontMetrics().horizontalAdvance(combo->placeholderText()));
        QStyleOptionComboBox option;
        option.initFrom(combo);
        option.editable = combo->isEditable();
        option.currentText = combo->currentText();
        const QRect textRect = combo->style()->subControlRect(QStyle::CC_ComboBox, &option,
                                                               QStyle::SC_ComboBoxEditField, combo);
        EXPECT_GE(combo->width(), longest);
        EXPECT_GE(textRect.width(), longest) << "combo width=" << combo->width()
                                              << " text rectangle=" << textRect.width();
        const int styledWidth = combo->style()->sizeFromContents(QStyle::CT_ComboBox, &option,
                                                                  QSize(longest, combo->height()), combo).width();
        EXPECT_GE(combo->width(), styledWidth) << "combo width=" << combo->width()
                                               << " styled width=" << styledWidth;
    };

    int checked = 0;
    for (int tab = 0; tab < dialog.tabs()->count(); ++tab) {
        dialog.tabs()->setCurrentIndex(tab);
        QCoreApplication::processEvents();
        auto *scroll = qobject_cast<QScrollArea *>(dialog.tabs()->widget(tab));
        ASSERT_NE(scroll, nullptr);
        auto *page = scroll->widget();
        ASSERT_NE(page, nullptr);
        SCOPED_TRACE(dialog.tabs()->tabText(tab).toStdString());
        EXPECT_LE(page->minimumSizeHint().width(), scroll->viewport()->width());
        for (auto *combo : page->findChildren<QComboBox *>()) {
            bool inTable = false;
            for (auto *parent = combo->parentWidget(); parent && parent != page; parent = parent->parentWidget())
                inTable = inTable || qobject_cast<QAbstractItemView *>(parent);
            if (inTable) continue;
            checkCombo(combo);
            ++checked;
        }
    }
    EXPECT_GT(checked, 10);
    EXPECT_GE(iconChoices, 3) << "the candle Style combo holds its icons and their names";
    chartheader::TickSelectorState loading;
    loading.enabled = true;
    dialog.setTickSelectorState(loading); // Also cover the other empty-state placeholder.
    checkCombo(child<QComboBox>(dialog, "manualTick"));
}

// A choice's icon counts toward its combo's width (Qt draws it before the text, 4 px apart):
// text that just fits a preferred width no longer fits once an icon goes in front of it, and
// the field grows to hold both.
TEST(HeatmapSettingsDialogLook, FieldWidthCountsAChoicesIcon) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *page = child<QComboBox>(dialog, "candleStyle")->parentWidget(); // the dialog's field style
    QComboBox combo(page);
    combo.setIconSize(QSize(16, 16));
    combo.ensurePolished();
    const auto styled = [&](int content) {
        QStyleOptionComboBox option;
        option.initFrom(&combo);
        return combo.style()->sizeFromContents(QStyle::CT_ComboBox, &option, QSize(content, 24), &combo).width();
    };
    // The longest text that still fits 96 px with no icon.
    QString text = "W";
    while (styled(combo.fontMetrics().horizontalAdvance(text + "W")) <= 96) text += "W";
    combo.addItem(text);
    ASSERT_EQ(HeatmapSettingsDialog::fieldWidth(&combo), 96) << "the text alone fits 96 px";
    const int withIcon = styled(combo.fontMetrics().horizontalAdvance(text) + 16 + 4);
    ASSERT_GT(withIcon, 96);
    QPixmap pixmap(16, 16);
    pixmap.fill(Qt::red);
    combo.setItemIcon(0, QIcon(pixmap));
    EXPECT_GE(HeatmapSettingsDialog::fieldWidth(&combo), withIcon) << "icon and text both fit";
    // Icon-only: the icon alone, in the narrowest preferred width that holds it.
    combo.clear();
    combo.addItem(QIcon(pixmap), QString());
    const int iconOnly = styled(16 + 4);
    EXPECT_GE(HeatmapSettingsDialog::fieldWidth(&combo), iconOnly) << "the icon is not clipped";
    EXPECT_EQ(HeatmapSettingsDialog::fieldWidth(&combo), iconOnly <= 72 ? 72 : iconOnly <= 96 ? 96 : 128)
        << "the narrowest preferred width that holds it";
}

// SET-7: the dialog is resizable and opens at the size it was left at.
TEST(HeatmapSettingsDialogLook, DialogIsResizableAndRemembersItsSize) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    {
        HeatmapSettingsDialog first(&model, nullptr);
        EXPECT_TRUE(first.isSizeGripEnabled());
        first.show();
        first.resize(701, 553); // inside the offscreen screen (800x600)
        QCoreApplication::processEvents();
        first.close();
    }
    HeatmapSettingsDialog second(&model, nullptr);
    EXPECT_EQ(second.size(), QSize(701, 553));
}

// SET-7: a corrupt, zero, negative or absurd saved size falls back to 600x720;
// any size is clamped to the screen's available area.
TEST(HeatmapSettingsDialogLook, RestoredSizeRejectsBadValuesAndFitsTheScreen) {
    const QRect screen(0, 0, 1920, 1050);
    const QSize fallback(600, 720);
    EXPECT_EQ(HeatmapSettingsDialog::restoredSize(QVariant(), screen), fallback);
    EXPECT_EQ(HeatmapSettingsDialog::restoredSize(QVariant(QStringLiteral("garbage")), screen), fallback);
    EXPECT_EQ(HeatmapSettingsDialog::restoredSize(QVariant(QSize(0, 0)), screen), fallback);
    EXPECT_EQ(HeatmapSettingsDialog::restoredSize(QVariant(QSize(-5, 400)), screen), fallback);
    EXPECT_EQ(HeatmapSettingsDialog::restoredSize(QVariant(QSize(1'000'000, 900)), screen), fallback);
    EXPECT_EQ(HeatmapSettingsDialog::restoredSize(QVariant(QSize(700, 650)), screen), QSize(700, 650));
    EXPECT_EQ(HeatmapSettingsDialog::restoredSize(QVariant(QSize(3000, 2000)), screen), QSize(1920, 1050));
    EXPECT_EQ(HeatmapSettingsDialog::restoredSize(QVariant(), QRect(0, 0, 1280, 600)), QSize(600, 600));
    // Through the dialog, with the isolated QSettings this test binary uses.
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
    for (const QVariant &bad : {QVariant(QStringLiteral("garbage")), QVariant(QSize(0, 0)), QVariant(QSize(99999, 99999))}) {
        settings.setValue("chartSettingsDialog/size", bad);
        settings.sync();
        HeatmapSettingsDialog dialog(&model, nullptr);
        const QRect available = dialog.screen()->availableGeometry();
        EXPECT_EQ(dialog.size(), fallback.boundedTo(available.size())) << bad.toString().toStdString();
    }
}

// SET-8: hex text on colour swatches is upper case at regular weight.
TEST(HeatmapSettingsDialogLook, SwatchHexIsUpperCaseRegularWeight) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *bid = child<HeatmapGradientEditor>(dialog, "bidGradient");
    bid->setStopColor(1, "#00ffff");
    auto *swatch = qobject_cast<QPushButton *>(bid->table()->cellWidget(1, 1));
    ASSERT_TRUE(swatch);
    auto *hex = qobject_cast<QLineEdit *>(bid->table()->cellWidget(1, 2));
    ASSERT_TRUE(hex);
    EXPECT_EQ(hex->text(), "#00FFFF");
    hex->ensurePolished();
    EXPECT_EQ(hex->font().weight(), QFont::Normal);
    EXPECT_EQ(swatch->accessibleDescription(), hex->text());
    EXPECT_EQ(model.settings().bidGradient.back().color, "#00ffff"); // the value keeps its spelling
    ASSERT_TRUE(model.apply({{"candleWickColor", "#abcdef"}}).isEmpty());
    auto *wick = child<QPushButton>(dialog, "candleWickColor");
    EXPECT_EQ(wick->text(), wick->text().toUpper());
    for (QPushButton *button : {swatch, wick}) {
        button->ensurePolished();
        EXPECT_EQ(button->font().weight(), QFont::Normal);
    }
    for (auto *colour : dialog.findChildren<QToolButton *>())
        if (colour->objectName().endsWith(".color")) EXPECT_EQ(colour->text(), colour->text().toUpper());
}

// Moving among the feature pages never shifts or clips a section name.
TEST(HeatmapSettingsDialogLook, RailRowsKeepTheSameWidthAndFitTheirNames) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    dialog.resize(720, 600);
    dialog.show();
    auto *rail = child<QListWidget>(dialog, "settingsSections");
    ASSERT_TRUE(rail && rail->isVisible());
    std::set<int> widths;
    for (int selected = 0; selected < rail->count(); ++selected) {
        dialog.tabs()->setCurrentIndex(selected);
        QCoreApplication::processEvents();
        EXPECT_EQ(rail->currentRow(), selected);
        for (int row = 0; row < rail->count(); ++row) {
            auto *item = rail->item(row);
            const auto box = rail->visualItemRect(item);
            widths.insert(box.width());
            EXPECT_GE(box.width(), rail->fontMetrics().horizontalAdvance(item->text()) + 24);
            EXPECT_GE(box.height(), rail->fontMetrics().height() + 8);
        }
    }
    EXPECT_EQ(widths.size(), 1u);
}

// Qt fixes the scene graph backend at the first QQuickWindow of the process,
// shown or not. The tests below construct plain windows, so main() selects the
// rhi backend first; otherwise every OffscreenQuick after them fails with
// "Scenegraph already initialized, setBackend() request ignored".
TEST(OffscreenQuickTest, CreatesAfterAPlainQuickWindowBecauseMainSelectedTheBackend) {
    if (const QString why = lab::gpuUnavailableReason(); !why.isEmpty())
        GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
    QQuickWindow plain; // never shown; still initializes the scene graph adaptation
    lab::OffscreenQuick scene;
    QString error;
    EXPECT_TRUE(scene.create(QSize(64, 64), &error)) << error.toStdString();
}

TEST(TradeBubbleControls, SiblingOverlayConsumesLatestFrameAndOwnsTypedNode) {
    UnifiedGridRenderer renderer;
    renderer.setActiveSymbol("BTC-USD");
    HeatmapChartSettings settings; settings.showTrades=true;
    renderer.setHeatmapChartSettings(settings);
    Trade trade{}; trade.product_id="BTC-USD"; trade.price=150; trade.size=1; trade.side=AggressorSide::Buy;
    trade.timestamp=std::chrono::system_clock::time_point(std::chrono::milliseconds(1500));
    renderer.onTradeReceived(trade);
    QQuickWindow window, secondWindow; // No showing, rendering, Metal or GPU needed.
    TradeBubbleOverlayItem overlay;
    overlay.setParentItem(window.contentItem());
    overlay.setRenderer(&renderer);
    auto link=TradeBubbleOverlayTest::link(overlay);
    auto* root=TradeBubbleOverlayTest::root(overlay,nullptr); // Item synchronized first.
    ASSERT_NE(link->node,nullptr);
    auto* original=link->node;
    root->prependChildNode(new QSGNode); // Sibling order is irrelevant.
    TimeAxisMapping m; m.valid=true; m.drawRect={0,0,640,320}; m.srcRect={0,0,10,100};
    m.viewStartMs=m.dataStartMs=1000; m.viewEndMs=2000; m.appendMs=100;
    m.viewMinPrice=100; m.viewMaxPrice=m.dataMaxPrice=200; m.tickSize=1;
    TradeBubbleRendererTest::publish(renderer,m); // UGR synchronized afterwards.
    ASSERT_TRUE(QMetaObject::invokeMethod(&window,"afterSynchronizing",Qt::DirectConnection));
    EXPECT_EQ(link->node,original);
    ASSERT_EQ(original->usedVertexCount(),6);
    EXPECT_NEAR(static_cast<const float*>(original->geometry()->vertexData())[0],320-trade_bubbles::Layout::radius(150,renderer.tradeBubbleRenderFrame()->options.reference.p95),1e-4);
    m.srcRect.translate(1,0); m.viewStartMs+=100; m.viewEndMs+=100;
    TradeBubbleRendererTest::publish(renderer,m);
    ASSERT_TRUE(QMetaObject::invokeMethod(&window,"afterSynchronizing",Qt::DirectConnection));
    EXPECT_FLOAT_EQ(original->translation()(0,3),-64);
    EXPECT_EQ(original->rebuildCount(),1);
    EXPECT_EQ(TradeBubbleOverlayTest::root(overlay,root),root);
    delete root;
    EXPECT_EQ(link->node,nullptr);
    ASSERT_TRUE(QMetaObject::invokeMethod(&window,"afterSynchronizing",Qt::DirectConnection));
    root=TradeBubbleOverlayTest::root(overlay,nullptr);
    ASSERT_TRUE(QMetaObject::invokeMethod(&window,"afterSynchronizing",Qt::DirectConnection));
    EXPECT_EQ(link->node->usedVertexCount(),6);
    overlay.setParentItem(secondWindow.contentItem());
    auto secondLink=TradeBubbleOverlayTest::link(overlay);
    EXPECT_NE(secondLink,link);
    root=TradeBubbleOverlayTest::root(overlay,root);
    EXPECT_EQ(link->node,nullptr);
    ASSERT_NE(secondLink->node,nullptr);
    ASSERT_TRUE(QMetaObject::invokeMethod(&secondWindow,"afterSynchronizing",Qt::DirectConnection));
    EXPECT_EQ(secondLink->node->usedVertexCount(),6);
    link=secondLink;
    overlay.setRenderer(nullptr);
    ASSERT_TRUE(QMetaObject::invokeMethod(&secondWindow,"afterSynchronizing",Qt::DirectConnection));
    EXPECT_EQ(link->node->usedVertexCount(),0);
    delete root;
    overlay.setParentItem(nullptr);
}

TEST(TradeBubbleControls, LayerOrderUsesRealQmlBindingAndPersistedChartApiSetting) {
    TempStore t;
    HeatmapSettingsModel model(t.store,"main",t.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    HeatmapSettingsDialog dialog(&model,&renderer);
    auto* check=child<QCheckBox>(dialog,"tradesAboveCandles");
    ASSERT_NE(check,nullptr);
    EXPECT_TRUE(check->isChecked());
    EXPECT_TRUE(renderer.candles()->tradesAboveCandles());
    QFile source(testpaths::qsource("libs/gui/qml/DepthChartView.qml"));
    ASSERT_TRUE(source.open(QIODevice::ReadOnly));
    const auto qml=source.readAll();
    const auto start=qml.indexOf("\n        TradeBubbleOverlayItem {");
    ASSERT_GE(start,0);
    const auto end=qml.indexOf("\n        }",start + 1);
    ASSERT_GT(end,start);
    // Execute the actual item's bindings, without loading unrelated chart services.
    qmlRegisterType<TradeBubbleOverlayItem>("Sentinel.Charts",1,0,"TradeBubbleOverlayItem");
    QQmlEngine engine; engine.rootContext()->setContextProperty("unifiedGridRenderer",&renderer);
    QQmlComponent component(&engine);
    component.setData("import QtQuick\nimport Sentinel.Charts 1.0\nItem {\n"+qml.mid(start,end-start+10)+"\n}",QUrl());
    std::unique_ptr<QObject> root(component.create());
    ASSERT_NE(root,nullptr) << component.errorString().toStdString();
    auto* overlay=root->findChild<TradeBubbleOverlayItem*>("tradeBubbleOverlay");
    ASSERT_NE(overlay,nullptr);
    EXPECT_EQ(overlay->parentItem(), &renderer);
    EXPECT_DOUBLE_EQ(overlay->z(), chart::depth(chart::ChartDepth::BubblesAbove));
    check->setChecked(false);
    EXPECT_FALSE(model.settings().tradesAboveCandles);
    EXPECT_FALSE(t.reload().tradesAboveCandles);
    EXPECT_FALSE(renderer.candles()->tradesAboveCandles());
    EXPECT_DOUBLE_EQ(overlay->z(), chart::depth(chart::ChartDepth::BubblesBelow));
    const AgentApi::Request request{"POST","/api/v1/heatmap/settings",{},
        R"({"tradesAboveCandles":true,"persist":false})"};
    const auto validated=AgentApi::validateControl(request,std::nullopt);
    ASSERT_EQ(validated.status,200);
    ASSERT_TRUE(model.apply(validated.body.heatmapSettings,validated.body.persistHeatmapSettings).isEmpty());
    EXPECT_TRUE(check->isChecked());
    EXPECT_DOUBLE_EQ(overlay->z(), chart::depth(chart::ChartDepth::BubblesAbove));
    EXPECT_FALSE(t.reload().tradesAboveCandles); // transient API patch
    EXPECT_TRUE(t.reload("other").tradesAboveCandles);
    EXPECT_FALSE(model.apply({{"tradesAboveCandles","yes"}}).isEmpty());
    check->setChecked(false);
    child<QPushButton>(dialog,"resetTrades")->click();
    EXPECT_TRUE(check->isChecked());
    EXPECT_TRUE(t.reload().tradesAboveCandles);
    EXPECT_TRUE(check->isEnabled());
}

TEST(PriceLineControls, ToggleDefaultsOnAndRoundTripsThroughStoreDialogApiAndLayer) {
    TempStore t;
    HeatmapSettingsModel model(t.store,"main",t.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    HeatmapSettingsDialog dialog(&model,&renderer);
    auto* check=child<QCheckBox>(dialog,"showPriceLine");
    ASSERT_NE(check,nullptr);
    EXPECT_EQ(check->text(),"Live price line");
    EXPECT_TRUE(check->isChecked());
    EXPECT_TRUE(heatmap::HeatmapChartSettings{}.showPriceLine);
    EXPECT_TRUE(renderer.candles()->showPriceLine());
    check->setChecked(false);
    EXPECT_FALSE(model.settings().showPriceLine);
    EXPECT_FALSE(t.reload().showPriceLine);
    EXPECT_FALSE(renderer.candles()->showPriceLine()) << "applied live, no restart";
    const AgentApi::Request request{"POST","/api/v1/heatmap/settings",{},R"({"showPriceLine":true,"persist":false})"};
    const auto validated=AgentApi::validateControl(request,std::nullopt);
    ASSERT_EQ(validated.status,200);
    ASSERT_TRUE(model.apply(validated.body.heatmapSettings,validated.body.persistHeatmapSettings).isEmpty());
    EXPECT_TRUE(check->isChecked());
    EXPECT_TRUE(renderer.candles()->showPriceLine());
    EXPECT_TRUE(heatmap::settingsJson(model.settings())["showPriceLine"].toBool()) << "heatmap/state settings";
    EXPECT_FALSE(t.reload().showPriceLine); // transient API patch
    EXPECT_FALSE(model.apply({{"showPriceLine","yes"}}).isEmpty());
    check->setChecked(false);
    child<QPushButton>(dialog,"resetChart")->click();
    EXPECT_TRUE(check->isChecked());
    EXPECT_TRUE(t.reload().showPriceLine);
    EXPECT_TRUE(renderer.candles()->showPriceLine());
}

// Settings > Chart > Stock sessions: on by default at a faint 8% each, applied live, saved, reset.
TEST(StockSessionControls, DefaultsEditsAndResetReachTheChartAndTheStore) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    HeatmapSettingsDialog dialog(&model, &renderer);
    auto *show = child<QCheckBox>(dialog, "showStockSessions");
    auto *premarket = child<QSpinBox>(dialog, "stockPremarketOpacity");
    auto *swatch = child<QPushButton>(dialog, "stockPremarketColor");
    ASSERT_TRUE(show && premarket && swatch);
    using Fill = std::array<QRgb, 3>;
    const auto drawn = [&] {
        const auto &fill = renderer.candles()->stockSessionStyle().fill;
        return Fill{fill[0].rgba(), fill[1].rgba(), fill[2].rgba()};
    };
    const Fill defaults{qRgba(255, 152, 0, 20), qRgba(38, 100, 255, 20), qRgba(213, 0, 255, 20)};
    EXPECT_TRUE(show->isChecked());
    EXPECT_EQ(premarket->value(), 8);
    EXPECT_EQ(swatch->text(), "#FF9800");
    EXPECT_EQ(child<QPushButton>(dialog, "stockAfterHoursColor")->text(), "#2664FF");
    EXPECT_EQ(child<QPushButton>(dialog, "stockOvernightColor")->text(), "#D500FF");
    EXPECT_EQ(drawn(), defaults);
    premarket->setValue(100);
    EXPECT_EQ(drawn(), (Fill{qRgba(255, 152, 0, 255), defaults[1], defaults[2]})) << "live, and only its own band";
    premarket->setValue(0);
    EXPECT_EQ(qAlpha(drawn()[0]), 0) << "0% hides this band";
    EXPECT_EQ(drawn()[1], defaults[1]);
    EXPECT_DOUBLE_EQ(t.reload().stockPremarketOpacity, 0);
    ASSERT_TRUE(model.apply({{"stockPremarketColor", "#102030"}, {"stockPremarketOpacity", 0.5}}).isEmpty());
    EXPECT_EQ(swatch->text(), "#102030");
    EXPECT_EQ(premarket->value(), 50);
    EXPECT_EQ(drawn()[0], qRgba(16, 32, 48, 128));
    show->setChecked(false);
    EXPECT_EQ(drawn(), Fill{}) << "one switch hides all three";
    EXPECT_FALSE(premarket->isEnabled());
    EXPECT_FALSE(t.reload().showStockSessions);
    EXPECT_EQ(t.reload().stockPremarketColor, "#102030") << "the switch keeps the look";
    show->setChecked(true);
    EXPECT_EQ(drawn()[0], qRgba(16, 32, 48, 128));
    EXPECT_TRUE(premarket->isEnabled());
    const auto before = model.settings();
    EXPECT_FALSE(model.apply({{"stockPremarketColor", "orange"}}).isEmpty());
    EXPECT_FALSE(model.apply({{"stockPremarketOpacity", "8%"}}).isEmpty());
    EXPECT_EQ(model.settings(), before);
    ASSERT_TRUE(model.apply({{"stockOvernightOpacity", 7}}).isEmpty());
    EXPECT_DOUBLE_EQ(t.reload().stockOvernightOpacity, 1) << "clamped";
    child<QPushButton>(dialog, "resetChart")->click();
    EXPECT_EQ(drawn(), defaults);
    EXPECT_EQ(premarket->value(), 8);
    EXPECT_EQ(t.reload().stockPremarketColor, "#FF9800");
    EXPECT_DOUBLE_EQ(t.reload().stockPremarketOpacity, 0.08);
    EXPECT_DOUBLE_EQ(t.reload().stockOvernightOpacity, 0.08);
    // A chart that attaches later starts from the saved look.
    ASSERT_TRUE(model.apply({{"stockAfterHoursOpacity", 0.2}}).isEmpty());
    UnifiedGridRenderer next;
    controls.setRenderer(&next);
    EXPECT_EQ(next.candles()->stockSessionStyle().fill[1].alpha(), 51);
    controls.setRenderer(nullptr);
}

TEST_F(SettingsPresentation, StockSessionsAreFoundByPlainWordsAndFitTheCompactDialog) {
    HeatmapSettingsDialog dialog(&model, nullptr);
    dialog.resize(720, 580);
    dialog.show();
    QCoreApplication::processEvents();
    auto *search = child<QLineEdit>(dialog, "settingsSearch");
    ASSERT_TRUE(search);
    const struct { const char *query, *control; } finds[]{
        {"stock sessions", "showStockSessions"}, {"extended hours", "showStockSessions"},
        {"premarket", "stockPremarketColor"}, {"pre-market", "stockPremarketColor"},
        {"after hours", "stockAfterHoursColor"}, {"after-hours colour", "stockAfterHoursColor"},
        {"postmarket", "stockAfterHoursColor"}, {"overnight", "stockOvernightColor"},
        {"overnight opacity", "stockOvernightOpacity"}};
    for (const auto &[query, control] : finds) {
        SCOPED_TRACE(query);
        search->clear();
        dialog.tabs()->setCurrentIndex(3);
        search->setFocus();
        search->setText(query);
        EXPECT_EQ(dialog.tabs()->tabText(dialog.tabs()->currentIndex()), "Chart");
        QTest::keyClick(search, Qt::Key_Return);
        ASSERT_TRUE(dialog.focusWidget());
        EXPECT_EQ(dialog.focusWidget()->objectName(), control);
    }
    search->clear();
    ASSERT_TRUE(model.apply({{"stockPremarketOpacity", 1.0}}).isEmpty());
    for (const auto size : {QSize(480, 450), QSize(600, 720)}) {
        SCOPED_TRACE(size.width());
        dialog.resize(size);
        ASSERT_TRUE(dialog.selectSection("Chart"));
        QCoreApplication::processEvents();
        EXPECT_EQ(dialog.size(), size) << "no wider than before";
        auto *page = qobject_cast<QScrollArea *>(dialog.tabs()->currentWidget());
        ASSERT_TRUE(page);
        EXPECT_EQ(page->horizontalScrollBar()->maximum(), 0);
        for (const char *name : {"stockPremarketColor", "stockAfterHoursColor", "stockOvernightColor"})
            expectCaptionFits(child<QPushButton>(dialog, name));
        auto *edit = child<QSpinBox>(dialog, "stockPremarketOpacity")->findChild<QLineEdit *>();
        ASSERT_TRUE(edit);
        EXPECT_EQ(edit->text(), "100%");
        EXPECT_GE(edit->contentsRect().width() - 4, edit->fontMetrics().horizontalAdvance("100%"));
    }
}

// Settings > Chart > Daily stocks: weekends are skipped by default. The switch moves the open chart
// at once, keeps the dates and prices it shows, asks for no candles and is saved.
TEST(StockWeekendControls, OneSettingDefaultsOnAndRoundTripsThroughDialogApiStoreAndChart) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    CandleSeriesBuffer buffer;
    UnifiedGridRenderer renderer;
    renderer.setSize({640, 320});
    renderer.setCandleBuffer(&buffer);
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    constexpr qint64 day = 86'400'000, monday = 1'797'829'200'000; // Dec 21, 2026 in New York
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int week = -8; week < 2; ++week)
        for (int i = 0; i < 5; ++i) {
            const qint64 start = monday + (week * 7 + i) * day + (week < -7 ? -3'600'000 : 0); // Oct 26: daylight time
            bars.push_back({start, start + day, 100, 105, 95, 101, 1, true});
        }
    renderer.setActiveSymbol("EQ:AAPL");
    renderer.view()->setTimeframe(day);
    buffer.replaceObserved("EQ:AAPL", day, bars);
    renderer.view()->setViewport(monday - 14 * day, monday + 10 * day, 50, 150);
    QSignalSpy pages(&buffer, &CandleSeriesBuffer::candlesDirty);
    HeatmapSettingsDialog dialog(&model, &renderer);
    auto *check = child<QCheckBox>(dialog, "skipStockWeekends");
    ASSERT_NE(check, nullptr);
    EXPECT_EQ(check->text(), "Skip weekends");
    const auto chartIs = [&](bool on) {
        EXPECT_EQ(renderer.view()->property("skipsWeekends").toBool(), on);
        const auto data = AgentApi::viewportJson(renderer.agentPort().snapshot())["data"].toObject();
        EXPECT_EQ(data["axis"].toString(), on ? "weekdays" : "elapsed");
        EXPECT_EQ(check->isChecked(), on);
        EXPECT_EQ(heatmap::settingsJson(model.settings())["skipStockWeekends"].toBool(), on);
        EXPECT_EQ(renderer.view()->getVisibleTimeStart(), monday - 14 * day);
        EXPECT_EQ(renderer.view()->getVisibleTimeEnd(), monday + 10 * day);
        EXPECT_EQ(renderer.view()->getMinPrice(), 50);
        EXPECT_EQ(renderer.view()->getMaxPrice(), 150);
        EXPECT_FALSE(renderer.view()->autoScrollEnabled());
    };
    const auto saved = [&] { return heatmap::settingsJson(t.reload())["skipStockWeekends"].toBool(); };
    chartIs(true);
    check->setChecked(false);
    chartIs(false);
    EXPECT_FALSE(saved());
    check->setChecked(true);
    chartIs(true);
    EXPECT_TRUE(saved());
    const AgentApi::Request request{"POST", "/api/v1/heatmap/settings", {}, R"({"skipStockWeekends":false,"persist":false})"};
    const auto validated = AgentApi::validateControl(request, std::nullopt);
    ASSERT_EQ(validated.status, 200);
    ASSERT_TRUE(model.apply(validated.body.heatmapSettings, validated.body.persistHeatmapSettings).isEmpty());
    chartIs(false);
    EXPECT_TRUE(saved()) << "a transient patch";
    EXPECT_FALSE(model.apply({{"skipStockWeekends", "no"}}).isEmpty());
    check->setChecked(true);
    check->setChecked(false);
    child<QPushButton>(dialog, "resetChart")->click();
    chartIs(true);
    EXPECT_TRUE(pages.isEmpty()) << "the candles are only placed again";
    // A chart that attaches later starts from the saved choice.
    ASSERT_TRUE(model.apply({{"skipStockWeekends", false}}).isEmpty());
    UnifiedGridRenderer next;
    controls.setRenderer(&next);
    next.setActiveSymbol("EQ:AAPL");
    next.view()->setTimeframe(day);
    EXPECT_FALSE(next.view()->property("skipsWeekends").toBool());
    controls.setRenderer(nullptr);
}

TEST_F(SettingsPresentation, StockWeekendsAreFoundByPlainWords) {
    HeatmapSettingsDialog dialog(&model, nullptr);
    dialog.resize(480, 450);
    dialog.show();
    QCoreApplication::processEvents();
    auto *search = child<QLineEdit>(dialog, "settingsSearch");
    ASSERT_TRUE(search);
    for (const char *query : {"skip weekends", "daily stocks", "saturday", "trading days", "weekday"}) {
        SCOPED_TRACE(query);
        search->clear();
        dialog.tabs()->setCurrentIndex(3);
        search->setFocus();
        search->setText(query);
        EXPECT_EQ(dialog.tabs()->tabText(dialog.tabs()->currentIndex()), "Chart");
        QTest::keyClick(search, Qt::Key_Return);
        ASSERT_TRUE(dialog.focusWidget());
        EXPECT_EQ(dialog.focusWidget()->objectName(), "skipStockWeekends");
    }
    EXPECT_EQ(dialog.size(), QSize(480, 450));
}

// The pointer mode is one saved boolean (crosshair, default on): the header's pointer
// toggle, Settings > Chart > Crosshair and the Agent API all write it, and the chart's
// input (hover, cursor, guides) follows at once, without a restart.
TEST(CrosshairControls, OneSettingDefaultsOnAndRoundTripsThroughHeaderDialogApiStoreAndChart) {
    TempStore t;
    HeatmapSettingsModel model(t.store,"main",t.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    HeaderStripModel header;
    controls.setHeader(&header);
    controls.syncNow();
    HeatmapSettingsDialog dialog(&model,&renderer);
    auto* check=child<QCheckBox>(dialog,"crosshair");
    ASSERT_NE(check,nullptr);
    EXPECT_EQ(check->text(),"Crosshair");
    EXPECT_TRUE(HeatmapSettingsDialog::tabKeys("Chart").contains("crosshair"));
    const auto chartIs=[&](bool on) {
        EXPECT_EQ(renderer.candles()->crosshair(),on);
        EXPECT_EQ(renderer.acceptHoverEvents(),on) << "hover feeds the guides only in crosshair mode";
        EXPECT_EQ(renderer.cursor().shape(),on ? Qt::CrossCursor : Qt::ArrowCursor);
        EXPECT_EQ(header.crosshair(),on) << "the header's buttons show the setting";
        EXPECT_EQ(check->isChecked(),on) << "the dialog shows the setting";
        EXPECT_EQ(model.settings().crosshair,on);
    };
    EXPECT_TRUE(heatmap::HeatmapChartSettings{}.crosshair);
    chartIs(true);
    header.selectPointer(false); // the toggle, to the arrow
    chartIs(false);
    EXPECT_FALSE(t.reload().crosshair) << "saved";
    header.selectPointer(true); // the toggle, back to the crosshair
    chartIs(true);
    EXPECT_TRUE(t.reload().crosshair);
    check->setChecked(false);
    chartIs(false);
    EXPECT_FALSE(t.reload().crosshair);
    const AgentApi::Request request{"POST","/api/v1/heatmap/settings",{},R"({"crosshair":true,"persist":false})"};
    const auto validated=AgentApi::validateControl(request,std::nullopt);
    ASSERT_EQ(validated.status,200);
    ASSERT_TRUE(model.apply(validated.body.heatmapSettings,validated.body.persistHeatmapSettings).isEmpty());
    chartIs(true);
    EXPECT_TRUE(heatmap::settingsJson(model.settings())["crosshair"].toBool()) << "heatmap/state settings";
    EXPECT_FALSE(t.reload().crosshair); // transient API patch
    EXPECT_FALSE(model.apply({{"crosshair","yes"}}).isEmpty());
    check->setChecked(false);
    child<QPushButton>(dialog,"resetChart")->click();
    chartIs(true);
    EXPECT_TRUE(t.reload().crosshair);
    controls.setRenderer(nullptr);
    QSignalSpy selected(&header,&HeaderStripModel::crosshairSelected);
    header.selectPointer(false);
    EXPECT_TRUE(selected.isEmpty()) << "no chart attached: the buttons do nothing";
    EXPECT_TRUE(model.settings().crosshair);
}

TEST(ChartRenderConnections, DisconnectedBeforeHeatmapDependencyDestruction) {
    QQuickWindow window;
    auto* renderer = new UnifiedGridRenderer(window.contentItem());
    bool inspected = false;
    QObject::connect(renderer->gpuHeatmapLayer(), &QObject::destroyed, &window, [&] {
        inspected = true;
        // This runs inside the UGR destructor body, before QObject's automatic
        // receiver cleanup. A true return would reveal a still-live connection.
        EXPECT_FALSE(QObject::disconnect(&window, &QQuickWindow::beforeSynchronizing, renderer, nullptr));
        EXPECT_FALSE(QObject::disconnect(&window, &QQuickWindow::afterRendering, renderer, nullptr));
    }, Qt::DirectConnection);
    delete renderer;
    EXPECT_TRUE(inspected);
}

TEST(ChartRenderConnections, RebindingDropsBothOldWindowRenderConnections) {
    QQuickWindow first, second;
    auto* renderer = new UnifiedGridRenderer(first.contentItem());
    renderer->setParentItem(second.contentItem());
    EXPECT_FALSE(QObject::disconnect(&first, &QQuickWindow::beforeSynchronizing, renderer, nullptr));
    EXPECT_FALSE(QObject::disconnect(&first, &QQuickWindow::afterRendering, renderer, nullptr));
    // The replacement window must still have both callbacks wired.
    EXPECT_TRUE(QObject::disconnect(&second, &QQuickWindow::beforeSynchronizing, renderer, nullptr));
    EXPECT_TRUE(QObject::disconnect(&second, &QQuickWindow::afterRendering, renderer, nullptr));
    delete renderer;
}

TEST(TradeBubbleControls, PublishKeepsTapeSettingsAndSignalOrder) {
    UnifiedGridRenderer renderer;
    renderer.setActiveSymbol("BTC-USD");
    Trade trade{};
    trade.product_id = "BTC-USD"; trade.price = 100; trade.size = 2;
    trade.trade_id = "feed-sequence";
    trade.timestamp = std::chrono::system_clock::time_point(std::chrono::milliseconds(1791030896789LL));
    renderer.onTradeReceived(trade);
    const auto frame = renderer.tradeBubbleRenderFrame();
    const auto tape = frame->tape;
    ASSERT_EQ(tape->samples().size(), 1u);
    int signalCount = 0;
    QObject::connect(renderer.candles(), &chart::ChartLookSettings::tradeBubbleSettingsChanged, &renderer, [&] {
        ++signalCount;
        EXPECT_TRUE(TradeBubbleRendererTest::enabled(renderer));
        EXPECT_EQ(TradeBubbleRendererTest::threshold(renderer), 0);
        EXPECT_FALSE(renderer.candles()->tradesAboveCandles());
    });
    heatmap::HeatmapChartSettings settings;
    settings.showTrades = true; settings.tradeMinNotional = 1234; settings.tradesAboveCandles = false;
    renderer.setHeatmapChartSettings(settings);
    EXPECT_EQ(signalCount, 1);
    renderer.setHeatmapChartSettings(settings);
    EXPECT_EQ(signalCount, 1);
    TimeAxisMapping mapping;
    mapping.viewStartMs = 100; mapping.viewEndMs = 200;
    mapping.viewMinPrice = 90; mapping.viewMaxPrice = 110;
    TradeBubbleRendererTest::publish(renderer, mapping);
    EXPECT_EQ(frame, renderer.tradeBubbleRenderFrame());
    EXPECT_EQ(frame->tape, tape);
    EXPECT_TRUE(frame->enabled);
    EXPECT_EQ(frame->options.minimum, 1234);
    EXPECT_EQ(frame->mapping.viewStartMs, 100);
    EXPECT_EQ(frame->mapping.viewMaxPrice, 110);
}

TEST(TradeBubbleControls, GuiIngestionKeepsHiddenSessionTradesAndIsolatesSymbols) {
    UnifiedGridRenderer renderer;
    renderer.setActiveSymbol("BTC-USD");
    Trade t{};
    t.product_id = "BTC-USD"; t.price = 100; t.size = 2; t.side = AggressorSide::Buy;
    t.trade_id = "live-123";
    t.timestamp = std::chrono::system_clock::time_point(std::chrono::milliseconds(1791030896789LL));
    EXPECT_FALSE(TradeBubbleRendererTest::enabled(renderer));
    renderer.onTradeReceived(t);
    renderer.onTradeReceived(t); // Subscribe/reconnect snapshot replay of same ID.
    ASSERT_EQ(TradeBubbleRendererTest::count(renderer), 1);
    EXPECT_EQ(TradeBubbleRendererTest::firstTime(renderer), 1791030896789LL);
    heatmap::HeatmapChartSettings settings;
    settings.showTrades = true; settings.tradeMinNotional = 1000; settings.bubblePlacement = "slot";
    renderer.setHeatmapChartSettings(settings);
    EXPECT_TRUE(TradeBubbleRendererTest::enabled(renderer));
    EXPECT_EQ(TradeBubbleRendererTest::threshold(renderer), 1000);
    EXPECT_EQ(TradeBubbleRendererTest::count(renderer), 1);
    TimeAxisMapping mapping;
    mapping.valid = true;
    mapping.viewStartMs = 1791030896000.; mapping.viewEndMs = 1791030897000.;
    mapping.appendMs = 60000; mapping.srcRect.setWidth(20); mapping.drawRect.setWidth(400);
    TradeBubbleRendererTest::publish(renderer, mapping);
    const auto frame = renderer.tradeBubbleRenderFrame();
    EXPECT_EQ(frame->options.mode, chart::bubbles::Mode::Slot);
    EXPECT_EQ(frame->options.minimum, 1000);
    EXPECT_NEAR(frame->options.reference.p95, 215.269, .01);
    const auto updates = TradeBubbleRendererTest::referenceUpdates(renderer);
    TradeBubbleRendererTest::publish(renderer, mapping);
    EXPECT_EQ(TradeBubbleRendererTest::referenceUpdates(renderer), updates);
    t.trade_id = "live-124"; t.price = 200;
    t.timestamp += std::chrono::seconds(1);
    renderer.onTradeReceived(t);
    TradeBubbleRendererTest::publish(renderer, mapping);
    EXPECT_EQ(TradeBubbleRendererTest::referenceUpdates(renderer), updates); // outside the window
    mapping.viewStartMs += 1000; mapping.viewEndMs += 1000;
    TradeBubbleRendererTest::publish(renderer, mapping);
    EXPECT_EQ(TradeBubbleRendererTest::referenceUpdates(renderer), updates);
    EXPECT_TRUE(frame->referencePending.load());
    QTest::qWait(260);
    TradeBubbleRendererTest::publish(renderer, mapping);
    EXPECT_FALSE(frame->referencePending.load());
    EXPECT_NEAR(frame->options.reference.p95, 430.539, .01);
    EXPECT_EQ(TradeBubbleRendererTest::referenceUpdates(renderer), updates + 1);
    renderer.view()->setTimeframe(300000);
    EXPECT_EQ(TradeBubbleRendererTest::count(renderer), 2);
    t.product_id = "ETH-USD";
    renderer.onTradeReceived(t);
    EXPECT_EQ(TradeBubbleRendererTest::count(renderer), 2);
    renderer.setActiveSymbol("ETH-USD");
    EXPECT_EQ(TradeBubbleRendererTest::count(renderer), 0);
    renderer.onTradeReceived(t);
    EXPECT_EQ(TradeBubbleRendererTest::count(renderer), 1);
}

TEST(TradeBubbleControls, GearTogglePresetsAndApiSharePersistedChartSettings) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeaderStripModel header;
    HeatmapChartControls controls(&model);
    controls.setHeader(&header);
    auto* toggle = header.chartMenu()->findChild<QAction*>("chartMenuTrades");
    ASSERT_NE(toggle, nullptr);
    EXPECT_FALSE(toggle->isChecked());
    toggle->trigger();
    EXPECT_TRUE(model.settings().showTrades);
    EXPECT_TRUE(t.reload().showTrades);
    auto* sizes = header.chartMenu()->findChild<QMenu*>("chartMenuTradeSize");
    ASSERT_NE(sizes, nullptr);
    auto actions = sizes->actions();
    ASSERT_EQ(actions.size(), 6);
    actions[3]->trigger();
    EXPECT_EQ(model.settings().tradeMinNotional, 1000);
    EXPECT_EQ(t.reload().tradeMinNotional, 1000);
    AgentApi::Request request{"POST", "/api/v1/heatmap/settings", {},
        R"({"showTrades":false,"tradeMinNotional":10000,"bubblePlacement":"auto","persist":false})"};
    const auto validated = AgentApi::validateControl(request, std::nullopt);
    ASSERT_EQ(validated.status, 200);
    ASSERT_TRUE(model.apply(validated.body.heatmapSettings, validated.body.persistHeatmapSettings).isEmpty());
    EXPECT_EQ(model.settings().bubblePlacement, "auto");
    EXPECT_EQ(t.reload().bubblePlacement, "individual");
    controls.refreshChartMenu();
    EXPECT_FALSE(toggle->isChecked());
    EXPECT_TRUE(actions[4]->isChecked());
    EXPECT_TRUE(t.reload().showTrades);
    EXPECT_EQ(t.reload().tradeMinNotional, 1000);
    controls.refreshChartMenu();
    EXPECT_TRUE(toggle->isEnabled());
    EXPECT_TRUE(sizes->menuAction()->isEnabled());
}

TEST(TradeBubbleControls, DialogPlacementAndMinimumPersistAndResetWithTrades) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto* placement = dialog.findChild<QComboBox*>("bubblePlacement");
    auto* minimum = dialog.findChild<QDoubleSpinBox*>("tradeMinNotional");
    ASSERT_NE(placement, nullptr);
    ASSERT_NE(minimum, nullptr);
    EXPECT_EQ(placement->currentData().toString(), "individual");
    EXPECT_FALSE(minimum->isEnabled());
    auto* minimumMode = dialog.findChild<QComboBox*>("tradeMinNotionalMode");
    ASSERT_NE(minimumMode,nullptr);
    EXPECT_EQ(minimumMode->currentData().toInt(), 0);
    placement->setCurrentIndex(placement->findData("slot"));
    minimumMode->setCurrentIndex(1);
    EXPECT_EQ(model.settings().tradeMinNotional,-1);
    minimumMode->setCurrentIndex(0);
    EXPECT_EQ(model.settings().tradeMinNotional,0);
    minimumMode->setCurrentIndex(2);
    minimum->setValue(1234);
    EXPECT_EQ(t.reload().bubblePlacement, "slot");
    EXPECT_EQ(t.reload().tradeMinNotional, 1234);
    ASSERT_TRUE(model.apply({{"bubblePlacement", "auto"}, {"tradeMinNotional", 4321}}, false).isEmpty());
    EXPECT_EQ(placement->currentData().toString(), "auto");
    EXPECT_EQ(minimum->value(), 4321);
    ASSERT_TRUE(model.resetKeys(HeatmapSettingsDialog::tabKeys("Trades")).isEmpty());
    EXPECT_EQ(t.reload().bubblePlacement, "individual");
    EXPECT_EQ(t.reload().tradeMinNotional, 0);
}

TEST(TradeBubbleControls, StyleSlidersPersistPerProductAndReset) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    model.selectSymbol("BTC-USD");
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto store = std::make_shared<chart::TradeBubbleStyleStore>(t.settings);
    dialog.setBubbleStyleStore(store);
    auto* opacity = child<QSlider>(dialog, "bubbleStyle.buy.opacity");
    auto* radius = child<QSlider>(dialog, "bubbleStyle.buy.width");
    auto* ring = child<QSlider>(dialog, "bubbleStyle.ring.width");
    auto* minimum = child<QSlider>(dialog, "bubbleStyle.minimumBaseSize");
    ASSERT_TRUE(opacity && radius && ring && minimum);
    EXPECT_EQ(opacity->value(),40); EXPECT_EQ(radius->value(),180);
    EXPECT_EQ(ring->value(),10); EXPECT_EQ(minimum->value(),380);
    opacity->setValue(63); radius->setValue(240); ring->setValue(7); minimum->setValue(500);
    const auto saved = store->load("BTC-USD");
    EXPECT_DOUBLE_EQ(saved.buy.opacity,.63); EXPECT_DOUBLE_EQ(saved.buy.width,24);
    EXPECT_DOUBLE_EQ(saved.ring.width,.7); EXPECT_DOUBLE_EQ(saved.minimumBaseSize,.5);
    child<QSlider>(dialog,"bubbleStyle.sell.opacity")->setValue(22);
    child<QSlider>(dialog,"bubbleStyle.sell.width")->setValue(120);
    child<QSlider>(dialog,"bubbleStyle.ring.opacity")->setValue(80);
    child<QCheckBox>(dialog,"bubbleStyle.ring.visible")->setChecked(false);
    EXPECT_DOUBLE_EQ(store->load("BTC-USD").sell.opacity,.22);
    EXPECT_DOUBLE_EQ(store->load("BTC-USD").sell.width,12);
    EXPECT_DOUBLE_EQ(store->load("BTC-USD").ring.opacity,.8);
    EXPECT_FALSE(store->load("BTC-USD").ring.visible);
    model.selectSymbol("ETH-USD");
    child<QDoubleSpinBox>(dialog,"bubbleStyle.minimumBaseSizeValue")->setValue(3);
    EXPECT_DOUBLE_EQ(store->load("ETH-USD").minimumBaseSize,3);
    EXPECT_DOUBLE_EQ(store->load("BTC-USD").minimumBaseSize,.5);
    model.selectSymbol("BTC-USD");
    child<QPushButton>(dialog,"resetTrades")->click();
    EXPECT_EQ(store->load("BTC-USD"),trade_bubbles::StyleModel{});
    EXPECT_EQ(opacity->value(),40); EXPECT_EQ(radius->value(),180);
    EXPECT_EQ(minimum->value(),380);
    EXPECT_DOUBLE_EQ(store->load("ETH-USD").minimumBaseSize,3);
}

TEST(TradeBubbleControls, AppearanceSlidersLeaveAutomaticMinimumUnpinned) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    model.selectSymbol("BTC-USD");
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto store = std::make_shared<chart::TradeBubbleStyleStore>(t.settings);
    dialog.setBubbleStyleStore(store);
    child<QSlider>(dialog,"bubbleStyle.buy.opacity")->setValue(60);
    EXPECT_FALSE(store->hasMinimum("BTC-USD"));
    child<QSlider>(dialog,"bubbleStyle.minimumBaseSize")->setValue(500);
    EXPECT_TRUE(store->hasMinimum("BTC-USD"));
    EXPECT_DOUBLE_EQ(store->load("BTC-USD").minimumBaseSize,.5);
    child<QSlider>(dialog,"bubbleStyle.sell.width")->setValue(240);
    EXPECT_DOUBLE_EQ(store->load("BTC-USD").minimumBaseSize,.5);
    child<QPushButton>(dialog,"resetTrades")->click();
    child<QSlider>(dialog,"bubbleStyle.ring.opacity")->setValue(70);
    EXPECT_FALSE(store->hasMinimum("BTC-USD"));
}

// ----------------------------------------------------------- telemetry dock
TEST(HeatmapTelemetryDockTest, PollsAt4HzOnlyWhileVisible) {
    HeatmapTelemetryDock dock;
    int calls = 0;
    dock.setProvider([&]() -> std::optional<QVariantMap> {
        ++calls;
        return QVariantMap{{"mode", "auto"}, {"tick", 5.0}, {"residentBytes", 3.0 * MiB}};
    });
    EXPECT_EQ(dock.timer()->interval(), 250);
    EXPECT_FALSE(dock.timer()->isActive()); // hidden: no polling
    calls = 0;
    dock.show();
    QElapsedTimer clock;
    clock.start();
    QTest::qWait(1100);
    const double expected = 1 + double(clock.elapsed()) / 250.0; // one on show, then the timer
    EXPECT_GE(calls, int(expected) - 1);
    EXPECT_LE(calls, int(expected) + 1);
    EXPECT_EQ(dock.valueText("tick"), "$5");
    EXPECT_EQ(dock.valueText("residentBytes").left(6), "3.0 MB");
    EXPECT_FALSE(dock.disabledShown());
    dock.hide();
    const int hidden = calls;
    QTest::qWait(600);
    EXPECT_EQ(calls, hidden);
    // nullopt (no chart layer): the disabled state.
    dock.setProvider([] { return std::optional<QVariantMap>{}; });
    EXPECT_TRUE(dock.disabledShown());
}

TEST(HeatmapTelemetryDockTest, VisibilityFollowsShowTelemetry) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapChartControls controls(&model);
    HeatmapTelemetryDock dock;
    dock.hide();
    controls.setTelemetryDock(&dock);
    EXPECT_TRUE(dock.isHidden());
    ASSERT_TRUE(model.apply({{"showTelemetry", true}}).isEmpty()); // e.g. the API or the Debug tab
    EXPECT_FALSE(dock.isHidden());
    dock.close(); // the title-bar close button
    EXPECT_FALSE(model.settings().showTelemetry);
    EXPECT_FALSE(t.reload().showTelemetry);
    dock.toggleViewAction()->trigger(); // View menu
    EXPECT_FALSE(dock.isHidden());
    EXPECT_TRUE(model.settings().showTelemetry);
    EXPECT_TRUE(t.reload().showTelemetry);
}

// A tabified dock polls only while its tab is current, and
// the API's telemetryVisible is that exposure, not the saved preference.
TEST(HeatmapTelemetryDockTest, TabifiedBehindAnotherTabItDoesNotPoll) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapChartControls controls(&model);
    QMainWindow window;
    window.setCentralWidget(new QWidget);
    auto *other = new QDockWidget("Other", &window);
    other->setObjectName("other");
    other->setWidget(new QLabel("other"));
    auto *dock = new HeatmapTelemetryDock(&window);
    window.addDockWidget(Qt::RightDockWidgetArea, other);
    window.addDockWidget(Qt::RightDockWidgetArea, dock);
    window.tabifyDockWidget(other, dock);
    controls.setTelemetryDock(dock);
    ASSERT_TRUE(model.apply({{"showTelemetry", true}}).isEmpty());
    window.resize(1200, 800);
    window.show();
    dock->raise();
    QTest::qWait(50);
    ASSERT_TRUE(dock->exposed());
    EXPECT_TRUE(dock->timer()->isActive());
    EXPECT_TRUE(controls.uiState()["telemetryVisible"].toBool());
    other->raise(); // the user selects the other tab
    QTest::qWait(50);
    EXPECT_FALSE(dock->exposed());
    EXPECT_FALSE(dock->timer()->isActive());
    const uint64_t polls = dock->refreshCount();
    QTest::qWait(600);
    EXPECT_EQ(dock->refreshCount(), polls);
    EXPECT_FALSE(controls.uiState()["telemetryVisible"].toBool());
    EXPECT_TRUE(controls.uiState()["telemetryPreferred"].toBool());
    EXPECT_TRUE(model.settings().showTelemetry); // a tab switch is not a preference change
    ASSERT_TRUE(model.apply({{"opacity", 0.5}}).isEmpty()); // an unrelated change does not raise it
    QTest::qWait(50);
    EXPECT_FALSE(dock->exposed());
    dock->raise();
    QTest::qWait(50);
    EXPECT_TRUE(dock->exposed());
    EXPECT_TRUE(dock->timer()->isActive());
}

// --------------------------------------------------------- GPU chart cases
QTemporaryDir *fixtureDir = nullptr;

class HeatmapChartUi : public testing::Test {
protected:
    std::unique_ptr<lab::OffscreenQuick> scene;
    UnifiedGridRenderer *ugr = nullptr;
    std::unique_ptr<TempStore> temp;
    std::unique_ptr<HeatmapSettingsModel> model;
    std::unique_ptr<HeatmapChartControls> controls;
    std::unique_ptr<HeaderStripModel> header;
    QString error;
    QImage image;
    const int64_t viewLo = epoch + 2 * kHourMs, viewHi = epoch + 2 * kHourMs + 40 * minute;
    void SetUp() override {
        if (const QString why = lab::gpuUnavailableReason(); !why.isEmpty())
            GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
        scene = std::make_unique<lab::OffscreenQuick>();
        ASSERT_TRUE(scene->create(QSize(640, 320), &error)) << error.toStdString();
        ugr = new UnifiedGridRenderer(scene->window()->contentItem());
        ugr->setSize(QSizeF(640, 320));
        ugr->setHeatmapService(&lab::LabData::instance().service());
        ugr->setActiveSymbol("BTC-USD");
        ugr->view()->setTimeframe(int(minute));
        temp = std::make_unique<TempStore>();
        model = std::make_unique<HeatmapSettingsModel>(temp->store, "main", temp->config);
        controls = std::make_unique<HeatmapChartControls>(model.get());
        header = std::make_unique<HeaderStripModel>();
        controls->setHeader(header.get());
        controls->setRenderer(ugr);
    }
    void TearDown() override {
        controls.reset();
        delete ugr;
        ugr = nullptr;
        if (scene) scene->renderFrame(&error);
        scene.reset();
    }
    heatmap::gpu::HeatmapGpuLayer &layer() const { return *ugr->gpuHeatmapLayer(); }
    void gpuOn() { ugr->view()->setViewport(viewLo, viewHi, 99'900, 100'300); }
    template <class Done> bool pump(int ms, Done done) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < ms) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            ugr->update();
            image = scene->renderFrame(&error);
            if (image.isNull()) return false;
            if (done()) return true;
        }
        return false;
    }
    bool settle() {
        int streak = 0;
        return pump(30'000, [&] {
            const auto &st = layer().tileStats();
            streak = layer().settled() && !st.crossfading.load() && !st.holding.load() ? streak + 1 : 0;
            return streak >= 3;
        });
    }
    // Lets the controls' coalescing timers run (0 ms sync, 250 ms indicator).
    void syncUi() {
        pump(300, [] { return false; });
    }
    // The header's tick menu: its presets, and a pick as a user's.
    std::vector<int64_t> comboUnits() const {
        std::vector<int64_t> out;
        for (const auto &entry : chartheader::tickPresetEntries(header->tickSelectorState())) out.push_back(entry.units);
        return out;
    }
    void pick(int64_t units) {
        emit header->controlsMenu()->aboutToShow();
        for (QAction *preset : header->tickMenu()->findChildren<QAction *>("controlsTickPreset"))
            if (preset->data().toLongLong() == units) return preset->trigger();
        ADD_FAILURE() << "no preset " << units;
    }
    bool tickEnabled() const { return header->tickAvailable() && header->modeState().tickLayerOn(); }
    int64_t shownTick() const { return header->tickSelectorState().shownUnits(); }
};

// The tick selector is disabled with a reason while no chart is attached.
TEST_F(HeatmapChartUi, TickSelectorIsDisabledWithoutAChartWithAReason) {
    controls->setRenderer(nullptr);
    syncUi();
    EXPECT_FALSE(tickEnabled());
    EXPECT_FALSE((tickEnabled() && !header->tickSelectorState().offeredUnits.empty()));
    EXPECT_TRUE(header->tickToolTip().contains("No chart"));
    controls->setRenderer(ugr);
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    syncUi();
    EXPECT_TRUE(tickEnabled());
    EXPECT_TRUE((tickEnabled() && !header->tickSelectorState().offeredUnits.empty()));
}

TEST_F(HeatmapChartUi, ReferenceDefaultAndPresetsFollowTheLoadedData) {
    gpuOn();
    EXPECT_TRUE(layer().offeredTickUnits().empty()); // nothing loaded yet
    ASSERT_TRUE(settle()) << error.toStdString();
    syncUi();
    const int64_t drawn = layer().tickUnits();
    ASSERT_GT(drawn, 0);
    EXPECT_EQ(shownTick(), drawn);
    EXPECT_EQ(header->presetText(), chartheader::tickText(drawn, layer().priceScale()));
    // Rule 4 option B: what some loaded data builds; the finest is the near $1 grid.
    const auto offered = layer().offeredTickUnits();
    ASSERT_FALSE(offered.empty());
    EXPECT_EQ(comboUnits(), offered);
    const auto apiPresets = layer().state().value("offeredPresets").toArray();
    ASSERT_EQ(apiPresets.size(), int(offered.size()));
    for (int i = 0; i < apiPresets.size(); ++i) EXPECT_EQ(apiPresets[i].toInteger(), offered[size_t(i)]);
    EXPECT_EQ(offered.front(), 100);
    EXPECT_EQ(offered, (std::vector<int64_t>{100, 200, 500, 1000, 2000, 2500, 5000, 10'000, 20'000}));
    // Zooming out coarsens only the drawn fallback; the header keeps the Manual choice.
    ugr->view()->setViewport(viewLo, viewHi, 95'000, 105'000);
    ASSERT_TRUE(settle()) << error.toStdString();
    syncUi();
    EXPECT_GT(layer().tickUnits(), drawn);
    EXPECT_EQ(shownTick(), layer().manualTickUnits());
}

TEST_F(HeatmapChartUi, ManualLockIsRememberedPerSymbolAndTimeframe) {
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    syncUi();
    pick(500);
    EXPECT_EQ(layer().manualTickUnits(), 500);
    ASSERT_TRUE(settle()) << error.toStdString();
    EXPECT_EQ(layer().tickUnits(), 500);
    syncUi();
    EXPECT_EQ(shownTick(), 500);

    ugr->view()->setTimeframe(int(5 * minute));
    syncUi();
    pick(1000);
    ugr->view()->setTimeframe(int(minute)); // back: this timeframe's lock
    syncUi();
    EXPECT_EQ(layer().manualTickUnits(), 500);
    EXPECT_EQ(shownTick(), 500);
    ugr->view()->setTimeframe(int(5 * minute));
    syncUi();
    EXPECT_EQ(shownTick(), 1000);
    const auto saved = temp->reloadTicks(); // shared by every chart (owner decision 5)
    EXPECT_EQ(saved.get("BTC-USD", minute).value_or(0), 500);
    EXPECT_EQ(saved.get("BTC-USD", 5 * minute).value_or(0), 1000);
}

// Rule 2: a locked $1 over rows only the deep $10 grid covers is veiled, and the
// header says so (the resolution indicator as the tick's warning).
TEST_F(HeatmapChartUi, TheHeaderNamesVeiledAvailability) {
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    syncUi();
    EXPECT_FALSE(!header->tickWarning().isEmpty());
    pick(100);
    ugr->view()->setViewport(viewLo, viewHi, 100'400, 100'700); // above the near band, inside the deep book
    ASSERT_TRUE(settle()) << error.toStdString();
    syncUi();
    const QString indicator = layer().resolutionIndicator();
    ASSERT_FALSE(indicator.isEmpty());
    EXPECT_TRUE(!header->tickWarning().isEmpty());
    EXPECT_EQ(header->tickWarning(), indicator);
    EXPECT_TRUE(header->tickToolTip().contains(indicator));
    EXPECT_EQ(controls->uiState()["toolbar"].toObject()["veiled"].toBool(), true);
}

// The Time zone setting re-labels the resolution notice at once, through the chart's
// controls (no restart), and states the active zone; UTC returns the original text.
TEST_F(HeatmapChartUi, TimeZoneSettingRelabelsTheResolutionNotice) {
    ASSERT_TRUE(model->apply({{"timeZoneId", "UTC"}}).isEmpty());
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    pick(100);
    ugr->view()->setViewport(viewLo, viewHi, 100'400, 100'700); // veiled, as above
    ASSERT_TRUE(settle()) << error.toStdString();
    syncUi();
    const QString utc = layer().resolutionIndicator();
    ASSERT_TRUE(utc.contains(" UTC (")) << utc.toStdString();
    DisplayTime::instance().setLocalZone(QTimeZone("Asia/Kolkata"));
    ASSERT_TRUE(model->apply({{"timeZoneId", "local"}}).isEmpty());
    syncUi();
    const QString local = layer().resolutionIndicator();
    EXPECT_TRUE(local.contains(" UTC+5:30 (")) << local.toStdString();
    EXPECT_NE(local.section(" in ", 1), utc.section(" in ", 1)) << "the times are local";
    EXPECT_EQ(header->tickWarning(), local);
    ASSERT_TRUE(model->apply({{"timeZoneId", "UTC"}}).isEmpty());
    syncUi();
    EXPECT_EQ(layer().resolutionIndicator(), utc);
    // A system zone change in Local mode reaches the cached header text through the
    // controls on its own (no settings change, no explicit sync).
    static QByteArray system; // outlives the test even if an assertion returns early
    system = "America/New_York";
    DisplayTime::instance().setSystemZoneIdSource([] { return system; });
    DisplayTime::instance().setLocalZone(QTimeZone()); // follow the (fake) system zone
    ASSERT_TRUE(model->apply({{"timeZoneId", "local"}}).isEmpty());
    syncUi();
    ASSERT_TRUE(header->tickWarning().contains(" UTC-")) << header->tickWarning().toStdString();
    system = "Asia/Kolkata";
    ASSERT_TRUE(DisplayTime::instance().refreshSystemZone());
    syncUi(); // pumps events only
    EXPECT_TRUE(header->tickWarning().contains(" UTC+5:30 (")) << header->tickWarning().toStdString();
    EXPECT_EQ(header->tickWarning(), layer().resolutionIndicator());
    ASSERT_TRUE(model->apply({{"timeZoneId", "UTC"}}).isEmpty());
    DisplayTime::instance().setSystemZoneIdSource({});
    DisplayTime::instance().setLocalZone(QTimeZone());
}

// Selected zone names fit without horizontal scrolling, including long IANA IDs.
TEST(HeatmapSettingsDialogLook, TimeZoneSelectedTextFitsAndStartsAtTheLeftEdge) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto* zone = child<QComboBox>(dialog, "timeZoneId");
    ASSERT_TRUE(zone && zone->lineEdit());
    EXPECT_EQ(zone->lineEdit()->cursorPosition(), 0); // initial Local selection
    EXPECT_GE(zone->minimumWidth(), zone->fontMetrics().horizontalAdvance("Local (system)") + 30);
    dialog.show();
    QCoreApplication::processEvents();
    const auto margins = zone->lineEdit()->textMargins();
    const int textWidth = zone->lineEdit()->contentsRect().width() - margins.left() - margins.right() - 4;
    for (int index = 0; index < zone->count(); ++index)
        EXPECT_GE(textWidth, zone->lineEdit()->fontMetrics().horizontalAdvance(zone->itemText(index)))
            << zone->itemText(index).toStdString();
    for (const auto* id : {"UTC", "America/Argentina/Buenos_Aires", "local"}) {
        SCOPED_TRACE(id);
        const int index = zone->findData(id);
        ASSERT_GE(index, 0);
        zone->setCurrentIndex(index);
        emit zone->activated(index);
        QCoreApplication::processEvents();
        const auto text = zone->itemText(index);
        EXPECT_EQ(zone->lineEdit()->text(), text);
        EXPECT_EQ(zone->lineEdit()->cursorPosition(), 0);
        zone->lineEdit()->setCursorPosition(text.size()); // a scrolled edit before an API/model refresh
        dialog.refreshFromModel();
        EXPECT_EQ(zone->lineEdit()->cursorPosition(), 0);
    }
}

// The picker offers the full IANA set and filters without committing search text.
TEST(HeatmapSettingsDialogLook, TimeZonePickerSearchAndRestart) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *zone = child<QComboBox>(dialog, "timeZoneId");
    ASSERT_TRUE(zone);
    EXPECT_EQ(zone->currentData().toString(), "local");
    EXPECT_EQ(zone->itemText(0), "Local (system)");
    EXPECT_EQ(zone->itemText(1), "UTC");
    for (const auto& id : QTimeZone::availableTimeZoneIds())
        EXPECT_GE(zone->findData(QString::fromUtf8(id)), 0) << id.constData();
    EXPECT_TRUE(HeatmapSettingsDialog::tabKeys("Chart").contains("timeZoneId"));
    ASSERT_TRUE(zone->isEditable());
    zone->lineEdit()->selectAll();
    QTest::keyClicks(zone->lineEdit(), "kAtHmAnDu");
    auto* completer = zone->completer();
    ASSERT_TRUE(completer);
    EXPECT_EQ(completer->completionCount(), 1);
    EXPECT_EQ(completer->currentCompletion(), "Asia/Kathmandu");
    EXPECT_EQ(model.settings().timeZoneId, "local") << "searching does not save";
    const int index = zone->findData("Asia/Kathmandu");
    ASSERT_GE(index, 0);
    zone->setCurrentIndex(index);
    emit zone->activated(index);
    EXPECT_EQ(model.settings().timeZoneId, "Asia/Kathmandu");
    t.settings.sync();
    QSettings restarted(t.settings.fileName(), QSettings::IniFormat);
    HeatmapSettingsStore store(restarted);
    HeatmapSettingsModel reopened(store, "main", t.config);
    HeatmapSettingsDialog reopenedDialog(&reopened, nullptr);
    EXPECT_EQ(reopened.settings().timeZoneId, "Asia/Kathmandu");
    EXPECT_EQ(child<QComboBox>(reopenedDialog, "timeZoneId")->currentData().toString(), "Asia/Kathmandu");
    ASSERT_TRUE(model.apply({{"timeZoneId", "UTC"}}).isEmpty());
    dialog.refreshFromModel();
    EXPECT_EQ(zone->currentData().toString(), "UTC");
    EXPECT_FALSE(model.apply({{"timeZoneId", "Not/A_Zone"}}).isEmpty());
    EXPECT_EQ(model.settings().timeZoneId, "UTC");
    zone->lineEdit()->selectAll();
    QTest::keyClicks(zone->lineEdit(), "no-such-zone");
    EXPECT_EQ(completer->completionCount(), 0);
    emit zone->lineEdit()->editingFinished();
    EXPECT_EQ(zone->currentText(), "UTC");
    EXPECT_EQ(model.settings().timeZoneId, "UTC");
}

// The retired `timeZone` key is neither read nor cleaned up: it stays in the file
// after every read and write path, so a read never writes.
TEST(HeatmapSettingsDialogLook, TimeZoneDefaultsLocalAndIgnoresOldKey) {
    TempStore t;
    EXPECT_EQ(t.reload().timeZoneId, "local");
    t.settings.setValue("heatmap/main/timeZone", "utc");
    EXPECT_EQ(t.reload().timeZoneId, "local");
    EXPECT_TRUE(t.settings.contains("heatmap/main/timeZone"));
    t.store.save("main", t.reload());
    EXPECT_TRUE(t.settings.contains("heatmap/main/timeZone"));
    t.settings.setValue("layouts/lab/heatmap/main/timeZone", "utc");
    EXPECT_EQ(t.store.restoreLayout("lab", "main", t.config).timeZoneId, "local");
    EXPECT_TRUE(t.settings.contains("layouts/lab/heatmap/main/timeZone"));
    HeatmapSettingsModel model(t.store, "main", t.config);
    EXPECT_FALSE(model.apply({{"timeZone", "utc"}}).isEmpty());
    EXPECT_EQ(heatmap::settingsSchema()["timeZoneId"].toObject()["default"].toString(), "local");
}

TEST(HeatmapSettingsDialogLook, TimeZoneSettingsReachDisplayTimeWithoutRenderer) {
    TempStore t;
    auto& display = DisplayTime::instance();
    display.setLocalZone(QTimeZone("Asia/Tokyo"));
    const auto cleanup = qScopeGuard([&display] {
        display.setZone("UTC");
        display.setLocalZone(QTimeZone());
    });
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapChartControls controls(&model);
    EXPECT_EQ(display.zoneId(), "local");
    EXPECT_EQ(display.timeZone().id(), "Asia/Tokyo");
    ASSERT_TRUE(model.apply({{"timeZoneId", "Asia/Kathmandu"}}).isEmpty());
    controls.syncNow();
    EXPECT_EQ(display.zoneId(), "Asia/Kathmandu");
    EXPECT_EQ(display.format(0, "HH:mm"), "05:30"); // before Nepal's 1986 offset change
}

TEST(HeatmapSettingsDialogLook, TimeZoneUnavailableBackendFallsBackAndPersistsLocal) {
    auto& display = DisplayTime::instance();
    ASSERT_TRUE(display.setZone("UTC"));
    display.setNamedZoneResolver([](const QByteArray& id) {
        return id == "America/New_York" ? QTimeZone{} : QTimeZone(id);
    });
    const auto cleanup = qScopeGuard([&] { display.setNamedZoneResolver({}); display.setZone("UTC"); });
    ASSERT_TRUE(heatmap::availableTimeZoneIds().contains("America/New_York"));
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    ASSERT_TRUE(model.apply({{"timeZoneId", "America/New_York"}}).isEmpty());
    HeatmapChartControls controls(&model); // failure when opening a saved profile
    HeatmapSettingsDialog dialog(&model, nullptr);
    EXPECT_EQ(display.zoneId(), "local");
    EXPECT_EQ(model.settings().timeZoneId, "local");
    EXPECT_EQ(t.reload().timeZoneId, "local");
    ASSERT_TRUE(model.apply({{"timeZoneId", "UTC"}}).isEmpty());
    ASSERT_TRUE(model.apply({{"timeZoneId", "America/New_York"}}).isEmpty()); // runtime API/picker change
    EXPECT_EQ(display.zoneId(), "local");
    EXPECT_EQ(model.settings().timeZoneId, "local");
    EXPECT_EQ(t.reload().timeZoneId, "local");
    EXPECT_EQ(child<QComboBox>(dialog, "timeZoneId")->currentData().toString(), "local");
}

TEST(HeatmapSettingsDialogLook, TimeZoneCvdModesDefaultAndRestart) {
    TempStore t;
    EXPECT_EQ(t.reload().cvdReset, "visible");
    // A stored choice wins over the default, in the chart and in a named layout.
    t.settings.setValue("heatmap/main/cvdReset", "day");
    EXPECT_EQ(t.reload().cvdReset, "day");
    t.store.saveLayout("kept", "main", t.config);
    t.settings.setValue("heatmap/main/cvdReset", "visible");
    EXPECT_EQ(t.store.restoreLayout("kept", "main", t.config).cvdReset, "day");
    for (const auto* removed : {"utcDay", "tpoSession", "none"}) {
        t.settings.setValue("heatmap/main/cvdReset", removed);
        EXPECT_EQ(t.reload().cvdReset, "visible") << removed;
        t.settings.setValue("heatmap/main/cvdReset", "week");
        t.settings.setValue("layouts/lab/heatmap/main/cvdReset", removed);
        EXPECT_EQ(t.store.restoreLayout("lab", "main", t.config).cvdReset, "visible") << removed;
    }
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    EXPECT_EQ(renderer.layers()->cvdReset(), "visible");
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer); controls.syncNow();
    HeatmapSettingsDialog dialog(&model, &renderer);
    auto* reset = child<QComboBox>(dialog, "cvdReset");
    ASSERT_TRUE(reset);
    EXPECT_EQ(reset->count(), 4);
    EXPECT_EQ(reset->currentData().toString(), "visible");
    const QStringList values{"visible", "day", "week", "session"};
    const QStringList labels{"Visible window", "Day", "Week", "Session"};
    for (int i = 0; i < values.size(); ++i) {
        EXPECT_EQ(reset->itemData(i).toString(), values[i]);
        EXPECT_EQ(reset->itemText(i), labels[i]);
        reset->setCurrentIndex(i); controls.syncNow();
        EXPECT_EQ(QString::fromStdString(model.settings().cvdReset), values[i]);
        EXPECT_EQ(renderer.layers()->cvdReset(), values[i]);
        t.settings.sync();
        QSettings restarted(t.settings.fileName(), QSettings::IniFormat);
        HeatmapSettingsStore store(restarted);
        HeatmapSettingsModel reopened(store, "main", t.config);
        EXPECT_EQ(QString::fromStdString(reopened.settings().cvdReset), values[i]);
    }
}

TEST(HeatmapSettingsDialogLook, TimeZoneChangeReanchorsCvdSessionHistory) {
    auto& display = DisplayTime::instance();
    const auto before = display.zoneId();
    const auto cleanup = qScopeGuard([&] { display.setZone(before); });
    ASSERT_TRUE(display.setZone("UTC"));
    TempStore store;
    HeatmapSettingsModel model(store.store, "main", store.config);
    ASSERT_TRUE(model.apply({{"timeZoneId", "UTC"}, {"cvdReset", "session"}, {"flowFooter", true}}).isEmpty());
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer); controls.syncNow();
    const auto at = QDateTime(QDate(2026, 3, 8), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch();
    const auto midnight = at - 12 * 3600000;
    // The Session reset follows the market profile session (day, week, month).
    for (const auto& [mode, type] : {std::pair{"day", "day"}, {"day", "week"}, {"week", "day"}, {"week", "month"},
                                    {"session", "day"}, {"session", "week"}, {"session", "month"}}) {
        ASSERT_TRUE(model.apply({{"cvdReset", mode}, {"profileSession", type}}).isEmpty()); controls.syncNow();
        ASSERT_TRUE(model.apply({{"timeZoneId", "UTC"}}).isEmpty()); controls.syncNow();
        const auto utcAnchor = renderer.agentPort().cvdHistoryAnchor(at, 60000);
        QSignalSpy history(renderer.layers(), &chart::LayerVisibility::cvdHistoryChanged);
        ASSERT_TRUE(model.apply({{"timeZoneId", "America/New_York"}}).isEmpty()); controls.syncNow();
        EXPECT_EQ(history.count(), 1) << type;
        EXPECT_EQ(renderer.agentPort().cvdHistoryAnchor(at, 60000), utcAnchor + 5 * 3600000) << type;
        if (QString(mode) == "day" || (QString(mode) == "session" && QString(type) == "day")) EXPECT_EQ(utcAnchor, midnight);
    }
    // Visible mode has no history prefix.
    QSignalSpy history(renderer.layers(), &chart::LayerVisibility::cvdHistoryChanged);
    ASSERT_TRUE(model.apply({{"cvdReset", "visible"}}).isEmpty()); controls.syncNow(); history.clear();
    ASSERT_TRUE(model.apply({{"timeZoneId", "UTC"}}).isEmpty()); controls.syncNow();
    EXPECT_EQ(history.count(), 0);
    EXPECT_EQ(renderer.agentPort().cvdHistoryAnchor(at, 60000), -1);
}

// Dialog and header preset actions share the same symbol/timeframe memory.
TEST_F(HeatmapChartUi, DialogTickActionsAreTheHeaders) {
    HeatmapSettingsDialog dialog(model.get(), ugr);
    controls->setDialog(&dialog);
    auto *preset = child<QComboBox>(dialog, "manualTick");
    const auto pickInDialog = [&](int64_t units) {
        const int index = preset->findData(qlonglong(units));
        ASSERT_GE(index, 0) << units;
        preset->setCurrentIndex(index);
        emit preset->activated(index); // a user's pick (also of the shown tick)
    };
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    syncUi();
    pickInDialog(500); // remember $5 for BTC/1m
    EXPECT_EQ(layer().manualTickUnits(), 500);
    syncUi();
    pickInDialog(2000); // the explicit $20 replaces the remembered $5
    EXPECT_EQ(layer().manualTickUnits(), 2000);
    EXPECT_EQ(temp->reloadTicks().get("BTC-USD", minute).value_or(0), 2000);
    EXPECT_EQ(layer().manualTickUnits(), 2000);
    // A fresh 5m view uses its reference default; selecting it records it explicitly.
    ugr->view()->setTimeframe(int(5 * minute));
    ASSERT_TRUE(settle()) << error.toStdString();
    const int64_t drawn = layer().tickUnits();
    ASSERT_GT(drawn, 0);
    ASSERT_NE(drawn, model->settings().manualTick); // the chart-wide value would differ
    EXPECT_EQ(layer().manualTickUnits(), drawn);
    pickInDialog(drawn);
    EXPECT_EQ(temp->reloadTicks().get("BTC-USD", 5 * minute).value_or(0), drawn);
}

TEST_F(HeatmapChartUi, TelemetryDockShowsTheLayerAt4HzWithNoPerFrameWork) {
    HeatmapTelemetryDock dock;
    controls->setRenderer(nullptr);
    controls->setTelemetryDock(&dock);
    ASSERT_TRUE(model->apply({{"showTelemetry", true}}).isEmpty());
    ASSERT_TRUE(dock.isVisible());
    ASSERT_TRUE(dock.timer()->isActive());
    dock.refresh();
    EXPECT_TRUE(dock.disabledShown()) << "no chart attached";
    controls->setRenderer(ugr); // rebinds the dock's provider
    gpuOn();
    ASSERT_TRUE(settle()) << error.toStdString();
    dock.refresh();
    EXPECT_FALSE(dock.disabledShown());
    EXPECT_EQ(dock.findChild<QLabel*>("telemetry.mode"), nullptr);
    EXPECT_EQ(dock.findChild<QLabel*>("telemetry.minRowPx"), nullptr);
    EXPECT_EQ(dock.findChild<QLabel*>("telemetry.hysteresis"), nullptr);
    EXPECT_EQ(dock.valueText("tick"), chartheader::tickText(layer().tickUnits(), layer().priceScale()));
    EXPECT_NE(dock.valueText("residentBytes").left(6), "0.0 MB");
    EXPECT_EQ(dock.valueText("settled"), "yes");
    // Frames do not drive the dock: only its 4 Hz timer does.
    const uint64_t before = dock.refreshCount();
    QElapsedTimer clock;
    clock.start();
    int frames = 0;
    pump(60'000, [&] { return ++frames >= 120 && clock.elapsed() >= 1000; });
    const double elapsed = double(clock.elapsed());
    const uint64_t polls = dock.refreshCount() - before;
    EXPECT_GE(frames, 120);
    EXPECT_LE(double(polls), elapsed / 250.0 + 2) << "frames=" << frames << " ms=" << elapsed;
    EXPECT_GE(double(polls), elapsed / 250.0 - 2) << "frames=" << frames << " ms=" << elapsed;
}

TEST_F(HeatmapChartUi, LiveMinIntervalReachesTheController) {
    gpuOn();
    ASSERT_TRUE(model->apply({{"liveMinIntervalMs", 1500}}).isEmpty());
    auto *controller = layer().controller();
    ASSERT_NE(controller, nullptr);
    int seen = 0;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 5000 && seen != 1500) {
        QCoreApplication::processEvents();
        lab::LabData::instance().service().onData([&] { seen = controller->liveMinInterval(); });
    }
    EXPECT_EQ(seen, 1500);
}
} // namespace

int main(int argc, char **argv) {
    // Renderer-owned style stores use the process default; keep these isolated too.
    QTemporaryDir styleSettings;
    if (styleSettings.isValid()) isolatedSettingsPath = QFileInfo(styleSettings.path()).canonicalFilePath();
    if (isolatedSettingsPath.isEmpty()) {
        std::cerr << "cannot create the temporary settings directory: " << styleSettings.errorString().toStdString() << std::endl;
        return 1;
    }
    restoreIsolatedSettings();
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    Q_INIT_RESOURCE(sentinel_svg_resources); // the dialog's checkbox tick and field chevrons
    lab::selectQuickSceneGraph(); // before any QQuickWindow: Qt fixes the backend at the first one
    ::testing::InitGoogleTest(&argc, argv);
    std::cout << "[sentinel] " << lab::describeRhi().toStdString() << std::endl;
    fixtureDir = new QTemporaryDir;
    if (!fixtureDir->isValid()) {
        std::cerr << "cannot create the temporary recording directory: " << fixtureDir->errorString().toStdString() << std::endl;
        return 1;
    }
    writeRecording(*fixtureDir, 4 * 60);
    lab::LabData::configure(fixtureDir->path().toStdString(), epoch + 4 * kHourMs);
    return RUN_ALL_TESTS();
}

TEST(CandleStyleTest, VolumeControlsRoundTripClampResetAndDriveRealQmlVisibility) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    HeatmapSettingsDialog dialog(&model, &renderer);
    auto* show = child<QCheckBox>(dialog, "showVolumeBars");
    auto* band = child<QSpinBox>(dialog, "volumeBandPercent");
    auto* opacity = child<QSpinBox>(dialog, "volumeOpacity");
    ASSERT_TRUE(show && band && opacity);
    EXPECT_TRUE(show->isChecked()); EXPECT_EQ(band->value(), 22); EXPECT_EQ(opacity->value(), 45);
    EXPECT_EQ(band->minimum(), 10); EXPECT_EQ(band->maximum(), 40);
    EXPECT_EQ(opacity->minimum(), 10); EXPECT_EQ(opacity->maximum(), 100);
    QFile source(testpaths::qsource("libs/gui/qml/DepthChartView.qml"));
    ASSERT_TRUE(source.open(QIODevice::ReadOnly));
    const auto qml = source.readAll();
    const auto start = qml.indexOf("\n        VolumeBarOverlayItem {");
    ASSERT_GE(start, 0);
    const auto end = qml.indexOf("\n        }", start + 1);
    ASSERT_GT(end, start);
    qmlRegisterType<VolumeBarOverlayItem>("Sentinel.Charts", 1, 0, "VolumeBarOverlayItem");
    QQmlEngine engine;
    engine.rootContext()->setContextProperty("unifiedGridRenderer", &renderer);
    engine.rootContext()->setContextProperty("dataSource", nullptr);
    QQmlComponent component(&engine);
    component.setData("import QtQuick\nimport Sentinel.Charts 1.0\nItem { id: root; property bool showCandles: true; property string symbol: 'BTC-USD'\n"
                      + qml.mid(start, end - start + 10) + "\n}", QUrl());
    std::unique_ptr<QObject> root(component.create());
    ASSERT_NE(root, nullptr) << component.errorString().toStdString();
    auto* volume = root->findChild<VolumeBarOverlayItem*>("volumeBarOverlay");
    ASSERT_NE(volume, nullptr);
    EXPECT_TRUE(volume->isVisible());
    ASSERT_TRUE(model.apply({{"candleUpColor", "#123456"}, {"candleDownColor", "#abcdef"},
                             {"candleBodyFraction", 0.5}, {"candleMaxBodyPx", 9}}).isEmpty());
    EXPECT_EQ(volume->upColor(), QColor("#123456"));
    EXPECT_EQ(volume->downColor(), QColor("#abcdef"));
    EXPECT_DOUBLE_EQ(volume->bodyFraction(), 0.5);
    EXPECT_EQ(volume->maxBodyPx(), 9);
    ASSERT_TRUE(model.apply({{"volumeCustomWidth", true},
                             {"volumeBodyFraction", renderer.candles()->candleBodyFraction()},
                             {"volumeMaxBodyPx", renderer.candles()->candleMaxBodyPx()}}).isEmpty());
    EXPECT_DOUBLE_EQ(volume->bodyFraction(), 0.5);
    EXPECT_EQ(volume->maxBodyPx(), 9);
    ASSERT_TRUE(model.apply({{"volumeCustomWidth", false}}).isEmpty());
    const QJsonObject custom{{"volumeUpColor", "#ff9900"}, {"volumeDownColor", "#55bbff"},
                             {"volumeCustomWidth", true}, {"volumeBodyFraction", 0.9}, {"volumeMaxBodyPx", 105}};
    ASSERT_TRUE(model.apply(custom).isEmpty());
    HeatmapSettingsModel reopened(t.store, "main", t.config);
    const auto saved = heatmap::settingsJson(reopened.settings());
    for (auto it = custom.begin(); it != custom.end(); ++it) EXPECT_EQ(saved[it.key()], it.value());
    EXPECT_FALSE(model.apply({{"volumeUpColor", "bad"}, {"volumeMaxBodyPx", 44}}).isEmpty());
    EXPECT_EQ(heatmap::settingsJson(t.reload()), saved);
    ASSERT_TRUE(model.apply({{"candleUpColor", "#654321"}, {"candleDownColor", "#fedcba"},
                             {"candleBodyFraction", 0.4}, {"candleMaxBodyPx", 7}}).isEmpty());
    EXPECT_EQ(volume->upColor(), QColor("#ff9900"));
    EXPECT_EQ(volume->downColor(), QColor("#55bbff"));
    EXPECT_DOUBLE_EQ(volume->bodyFraction(), 0.9);
    EXPECT_EQ(volume->maxBodyPx(), 105);
    EXPECT_EQ(renderer.candles()->candleUpColor(), QColor("#654321"));
    EXPECT_EQ(renderer.candles()->candleMaxBodyPx(), 7);
    ASSERT_TRUE(model.apply({{"showVolumeBars", false}, {"volumeUpColor", "auto"},
                             {"volumeCustomWidth", false}}).isEmpty());
    EXPECT_FALSE(volume->isVisible());
    EXPECT_EQ(volume->upColor(), QColor("#654321"));
    EXPECT_EQ(volume->downColor(), QColor("#55bbff"));
    EXPECT_DOUBLE_EQ(volume->bodyFraction(), 0.4);
    EXPECT_EQ(volume->maxBodyPx(), 7);
    EXPECT_EQ(renderer.candles()->candleDownColor(), QColor("#fedcba"));
    ASSERT_TRUE(model.apply(custom).isEmpty());
    EXPECT_FALSE(volume->isVisible());
    ASSERT_TRUE(model.resetKeys(custom.keys()).isEmpty());
    EXPECT_FALSE(t.reload().showVolumeBars);
    EXPECT_EQ(volume->upColor(), QColor("#654321"));
    EXPECT_EQ(volume->downColor(), QColor("#fedcba"));
    EXPECT_DOUBLE_EQ(volume->bodyFraction(), 0.4);
    EXPECT_EQ(volume->maxBodyPx(), 7);
    ASSERT_TRUE(model.apply(custom).isEmpty());
    show->setChecked(true);
    band->setValue(31); opacity->setValue(70);
    EXPECT_DOUBLE_EQ(t.reload().volumeBandPercent, 31);
    EXPECT_DOUBLE_EQ(t.reload().volumeOpacity, 0.7);
    EXPECT_DOUBLE_EQ(volume->volumeBandPercent(), 31);
    EXPECT_DOUBLE_EQ(volume->volumeOpacity(), 0.7);
    show->setChecked(false);
    EXPECT_FALSE(t.reload().showVolumeBars); EXPECT_FALSE(volume->isVisible());
    EXPECT_FALSE(band->isEnabled()); EXPECT_FALSE(opacity->isEnabled());
    ASSERT_TRUE(root->setProperty("showCandles", false));
    EXPECT_FALSE(volume->isVisible());
    ASSERT_TRUE(model.resetKeys(custom.keys()).isEmpty());
    EXPECT_FALSE(t.reload().showVolumeBars);
    EXPECT_EQ(volume->upColor(), QColor("#654321"));
    EXPECT_EQ(volume->downColor(), QColor("#fedcba"));
    EXPECT_DOUBLE_EQ(volume->bodyFraction(), 0.4);
    EXPECT_EQ(volume->maxBodyPx(), 7);
    ASSERT_TRUE(model.apply(custom).isEmpty());
    show->setChecked(true);
    EXPECT_TRUE(t.reload().showVolumeBars);
    EXPECT_TRUE(volume->isVisible());
    ASSERT_TRUE(root->setProperty("showCandles", true));
    EXPECT_TRUE(volume->isVisible());
    ASSERT_TRUE(model.apply({{"volumeBandPercent", 999}, {"volumeOpacity", -1}}).isEmpty());
    EXPECT_DOUBLE_EQ(t.reload().volumeBandPercent, 40); EXPECT_DOUBLE_EQ(t.reload().volumeOpacity, 0.1);
    ASSERT_TRUE(model.apply({{"volumeBandPercent", -1}, {"volumeOpacity", 999}}).isEmpty());
    EXPECT_DOUBLE_EQ(t.reload().volumeBandPercent, 10); EXPECT_DOUBLE_EQ(t.reload().volumeOpacity, 1);
    EXPECT_FALSE(model.apply({{"showVolumeBars", "yes"}}).isEmpty());
    EXPECT_FALSE(model.apply({{"volumeOpacity", "opaque"}}).isEmpty());
    EXPECT_EQ(t.reload("other").volumeBandPercent, 22);
    child<QPushButton>(dialog, "resetVolume")->click();
    EXPECT_TRUE(t.reload().showVolumeBars); EXPECT_EQ(band->value(), 22); EXPECT_EQ(opacity->value(), 45);
    const auto reset = heatmap::settingsJson(t.reload());
    const auto defaults = heatmap::settingsJson(model.defaultSettings());
    for (auto it = custom.begin(); it != custom.end(); ++it) EXPECT_EQ(reset[it.key()], defaults[it.key()]);
    EXPECT_EQ(volume->upColor(), renderer.candles()->candleUpColor());
    EXPECT_EQ(volume->maxBodyPx(), renderer.candles()->candleMaxBodyPx());
    EXPECT_DOUBLE_EQ(volume->volumeBandPercent(), 22); EXPECT_DOUBLE_EQ(volume->volumeOpacity(), 0.45);
}

TEST(CandleStyleTest, VolumeEditorsFitTheirValuesAndSuffixesInBothPlacements) {
    const int font = QFontDatabase::addApplicationFont(testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf"));
    ASSERT_GE(font, 0);
    const auto previousFont = qApp->font();
    const auto previousStyle = qApp->styleSheet();
    const auto restore = qScopeGuard([&] {
        qApp->setFont(previousFont);
        qApp->setStyleSheet(previousStyle);
        QFontDatabase::removeApplicationFont(font);
    });
    const auto families = QFontDatabase::applicationFontFamilies(font);
    ASSERT_FALSE(families.isEmpty());
    qApp->setFont(QFont(families.first(), 10));
    qApp->setStyleSheet(DarkTheme{}.stylesheet());
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *placement = child<QComboBox>(dialog, "volumePlacement");
    auto *scroll = child<QScrollArea>(dialog, "volumeSettingsScroll");
    ASSERT_TRUE(placement && scroll);
    dialog.resize(590, 540);
    dialog.show();
    dialog.focusVolume(nullptr);
    QCoreApplication::processEvents();

    const auto check = [&](const char *key, int value, const QString &suffix, bool enabled) {
        SCOPED_TRACE(key);
        auto *spin = child<QSpinBox>(dialog, key);
        ASSERT_TRUE(spin);
        EXPECT_EQ(spin->isEnabled(), enabled);
        EXPECT_EQ(spin->value(), value);
        auto *edit = spin->findChild<QLineEdit *>();
        ASSERT_TRUE(edit && edit->isVisible());
        const auto text = QString::number(value) + suffix;
        EXPECT_EQ(edit->text(), text);
        const auto margins = edit->textMargins();
        const int cursor = std::max(1, edit->style()->pixelMetric(QStyle::PM_TextCursorWidth, nullptr, edit));
        // QLineEdit also leaves two pixels inside each edge of the text area.
        const int available = edit->contentsRect().width() - margins.left() - margins.right() - 4 - cursor;
        EXPECT_GE(available, edit->fontMetrics().horizontalAdvance(text))
            << text.toStdString() << " in a " << edit->width() << " px editor, spin width " << spin->width()
            << ", size hint " << spin->sizeHint().width();
    };
    for (const QSize size : {QSize(590, 540), QSize(600, 720)}) {
        dialog.resize(size);
        for (bool maximum : {false, true}) {
            ASSERT_TRUE(model.apply({{"volumeCustomWidth", true}, {"volumeBodyFraction", maximum ? 1. : .3},
                {"volumeMaxBodyPx", maximum ? 120 : 5}, {"volumeOpacity", maximum ? 1. : .1},
                {"volumeBandPercent", maximum ? 40 : 10}, {"volumePanePx", maximum ? 400 : 24}}).isEmpty());
            for (bool pane : {false, true}) {
                const QString mode = pane ? "pane" : "overlay";
                SCOPED_TRACE(::testing::Message() << size.width() << " px, " << mode.toStdString());
                auto expected = model.settings();
                expected.volumePlacement = mode.toStdString();
                placement->setCurrentIndex(placement->findData(mode));
                QCoreApplication::processEvents();
                EXPECT_EQ(placement->currentData().toString(), mode);
                EXPECT_EQ(model.settings(), expected);
                EXPECT_LE(scroll->widget()->minimumSizeHint().width(), scroll->viewport()->width());
                EXPECT_EQ(scroll->horizontalScrollBar()->maximum(), 0);
                check("volumeBandPercent", maximum ? 40 : 10, "%", !pane);
                check("volumePanePx", maximum ? 400 : 24, " px", pane);
                check("volumeOpacity", maximum ? 100 : 10, "%", true);
                check("volumeBodyFraction", maximum ? 100 : 30, "%", true);
                check("volumeMaxBodyPx", maximum ? 120 : 5, " px", true);
            }
        }
    }
}

TEST(CandleStyleTest, VolumePaneControlsKeepOverlaySizingUntilFullVolumeReset) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    HeatmapSettingsDialog dialog(&model, &renderer);
    auto *placement = child<QComboBox>(dialog, "volumePlacement");
    auto *pane = child<QSpinBox>(dialog, "volumePanePx");
    auto *band = child<QSpinBox>(dialog, "volumeBandPercent");
    auto *show = child<QCheckBox>(dialog, "showVolumeBars");
    ASSERT_TRUE(placement && pane && band && show);
    ASSERT_EQ(placement->count(), 2);
    EXPECT_EQ(placement->currentData().toString(), "overlay");
    EXPECT_EQ(pane->minimum(), 24);
    EXPECT_EQ(pane->maximum(), 400);
    EXPECT_EQ(pane->value(), 64);
    EXPECT_TRUE(band->isEnabled());
    EXPECT_FALSE(pane->isEnabled());
    band->setValue(33);
    placement->setCurrentIndex(placement->findData("pane"));
    EXPECT_FALSE(band->isEnabled());
    EXPECT_TRUE(pane->isEnabled());
    pane->setValue(119);
    EXPECT_EQ(renderer.candles()->property("volumePlacement").toString(), "pane");
    EXPECT_EQ(renderer.candles()->property("volumePanePx").toInt(), 119);
    const auto before = model.settings();
    EXPECT_FALSE(model.apply({{"volumePlacement", "window"}, {"volumePanePx", 201}}).isEmpty());
    EXPECT_EQ(model.settings(), before);
    show->click();
    EXPECT_FALSE(pane->isEnabled());
    EXPECT_FALSE(band->isEnabled());
    {
        HeatmapSettingsModel reopened(t.store, "main", t.config);
        HeatmapSettingsDialog next(&reopened, nullptr);
        EXPECT_EQ(child<QComboBox>(next, "volumePlacement")->currentData().toString(), "pane");
        EXPECT_EQ(child<QSpinBox>(next, "volumePanePx")->value(), 119);
        EXPECT_FALSE(child<QCheckBox>(next, "showVolumeBars")->isChecked());
    }
    show->click();
    placement->setCurrentIndex(placement->findData("overlay"));
    EXPECT_EQ(band->value(), 33);
    EXPECT_TRUE(band->isEnabled());
    EXPECT_FALSE(pane->isEnabled());
    placement->setCurrentIndex(placement->findData("pane"));
    child<QPushButton>(dialog, "volumeResetAppearance")->click();
    EXPECT_EQ(band->value(), 22);
    EXPECT_EQ(pane->value(), 119);
    EXPECT_EQ(placement->currentData().toString(), "pane");
    child<QPushButton>(dialog, "resetVolume")->click();
    EXPECT_EQ(pane->value(), 64);
    EXPECT_EQ(placement->currentData().toString(), "overlay");
    EXPECT_EQ(heatmap::settingsJson(t.reload())["volumePlacement"], "overlay");
    EXPECT_EQ(heatmap::settingsJson(t.reload())["volumePanePx"], 64);
}

TEST(CandleStyleTest, VolumeAppearanceControlsResetOnlyVolumeStyle) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapSettingsDialog dialog(&model, &renderer);
    auto *custom = child<QCheckBox>(dialog, "volumeCustomWidth");
    auto *width = child<QSpinBox>(dialog, "volumeBodyFraction");
    auto *cap = child<QSpinBox>(dialog, "volumeMaxBodyPx");
    auto *reset = child<QPushButton>(dialog, "volumeResetAppearance");
    auto *up = child<QPushButton>(dialog, "volumeUpAuto");
    ASSERT_TRUE(custom && width && cap && reset && up);
    ASSERT_TRUE(model.apply({{"candleBodyFraction", .56}, {"candleMaxBodyPx", 35},
                             {"volumeUpColor", "#ffaa00"}, {"volumeDownColor", "#33ccff"}}).isEmpty());
    EXPECT_FALSE(width->isEnabled());
    custom->click();
    EXPECT_TRUE(width->isEnabled());
    EXPECT_DOUBLE_EQ(t.reload().volumeBodyFraction, .56);
    EXPECT_EQ(t.reload().volumeMaxBodyPx, 35);
    width->setValue(70);
    cap->setValue(80);
    custom->click();
    custom->click();
    EXPECT_DOUBLE_EQ(t.reload().volumeBodyFraction, .7);
    EXPECT_EQ(t.reload().volumeMaxBodyPx, 80);
    ASSERT_TRUE(model.resetKeys({"volumeCustomWidth", "volumeBodyFraction", "volumeMaxBodyPx"}).isEmpty());
    ASSERT_TRUE(model.apply({{"candleBodyFraction", .61}, {"candleMaxBodyPx", 46}}).isEmpty());
    custom->click();
    EXPECT_DOUBLE_EQ(t.reload().volumeBodyFraction, .61);
    EXPECT_EQ(t.reload().volumeMaxBodyPx, 46);
    up->click();
    EXPECT_EQ(t.reload().volumeUpColor, "auto");
    EXPECT_EQ(t.reload().volumeDownColor, "#33ccff");
    ASSERT_TRUE(model.apply({{"showVolumeBars", false}, {"volumeOpacity", .3}, {"volumeBandPercent", 19}}).isEmpty());
    reset->click();
    const auto s = t.reload();
    EXPECT_FALSE(s.showVolumeBars);
    EXPECT_FALSE(s.volumeCustomWidth);
    EXPECT_EQ(s.volumeDownColor, "auto");
    EXPECT_EQ(s.volumeOpacity, model.defaultSettings().volumeOpacity);
    EXPECT_EQ(s.volumeBandPercent, model.defaultSettings().volumeBandPercent);
    EXPECT_DOUBLE_EQ(s.candleBodyFraction, .61);
    EXPECT_EQ(s.candleMaxBodyPx, 46);
}

TEST(CandleStyleTest, JoinedVolumeSurvivesCustomWidthsAndReloadWithoutChangingCandles) {
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *join = child<QCheckBox>(dialog, "volumeConnected");
    auto *custom = child<QCheckBox>(dialog, "volumeCustomWidth");
    ASSERT_TRUE(join && custom);
    ASSERT_TRUE(join->isChecked());
    const auto fraction = model.settings().candleBodyFraction;
    join->click();
    EXPECT_FALSE(t.reload().volumeConnected);
    custom->click();
    ASSERT_FALSE(join->isEnabled());
    custom->click();
    ASSERT_TRUE(join->isEnabled());
    EXPECT_FALSE(join->isChecked());
    join->click();
    custom->click();
    EXPECT_FALSE(join->isChecked());
    EXPECT_TRUE(t.reload().volumeConnected);
    custom->click();
    EXPECT_TRUE(join->isChecked());
    EXPECT_DOUBLE_EQ(t.reload().candleBodyFraction, fraction);
}

TEST(CandleStyleTest, VolumeAppearancePreservesAConfiguredIndependentPair) {
    TempStore t;
    t.config.volumeCustomWidth = true;
    t.config.volumeBodyFraction = .44;
    t.config.volumeMaxBodyPx = 24;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapSettingsDialog dialog(&model, nullptr);
    auto *custom = child<QCheckBox>(dialog, "volumeCustomWidth");
    ASSERT_TRUE(custom && custom->isChecked());
    custom->click();
    custom->click();
    EXPECT_DOUBLE_EQ(t.reload().volumeBodyFraction, .44);
    EXPECT_EQ(t.reload().volumeMaxBodyPx, 24);
}
