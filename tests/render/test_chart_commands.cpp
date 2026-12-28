// Exercise the shared Order flow menu and the price-axis menu in the real chart scene.
#include "UnifiedGridRenderer.h"
#include "config/GuiConfigStore.hpp"
#include "mainwindow/HeatmapChartControls.hpp"
#include "mainwindow/QmlSceneController.h"
#include "models/ChartInstrument.hpp"
#include "models/PriceAxisModel.hpp"
#include "models/TimeAxisModel.hpp"
#include "themes/FontManager.hpp"
#include "themes/ThemeManager.hpp"
#include "widgets/ChartDock.hpp"
#include "widgets/HeaderStripModel.hpp"
#include <QAction>
#include <QApplication>
#include <QDir>
#include <QImage>
#include <QMainWindow>
#include <QMenu>
#include <QQmlContext>
#include <QQmlEngine>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <gtest/gtest.h>

namespace {
void capture(const QString& name, const QImage& image) {
    const auto dir = qEnvironmentVariable("SENTINEL_COMMAND_SHOTS");
    if (!dir.isEmpty()) EXPECT_TRUE(image.save(QDir(dir).filePath(name + ".png")));
}

class ChartKeys : public testing::Test {
protected:
    QMainWindow host;
    ChartDock* dock = new ChartDock(&host);
    HeaderStripModel* model = dock->header();
    QQuickView* view = dock->qquickView();
    QQuickItem* root = nullptr;

    void SetUp() override {
        host.addDockWidget(Qt::RightDockWidgetArea, dock);
        view->rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject*>(nullptr));
        view->rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject*>(nullptr));
        view->setSource(QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
        ASSERT_EQ(view->status(), QQuickView::Ready);
        root = view->rootObject();
        root->setProperty("headerModel", QVariant::fromValue<QObject*>(model));
        model->searchProvider = [](QString) { return QtFuture::makeReadyValueFuture(QVariantList{}); };
        host.resize(1024, 460);
        host.show();
        host.activateWindow();
        dock->qmlContainer()->setFocus();
        view->requestActivate();
        root->forceActiveFocus();
        ASSERT_TRUE(QTest::qWaitFor([&] { return root->hasActiveFocus() && view->isExposed(); }));
    }
};

TEST_F(ChartKeys, OrderFlowUsesTheChartDefaultAndSharesBothMenus) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QSettings ini(dir.filePath("settings.ini"), QSettings::IniFormat);
    heatmap::HeatmapSettingsStore store(ini);
    heatmap::HeatmapSettingsModel settings(store, "main", ClientHeatmapConfig{});
    auto* canvas = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    ASSERT_TRUE(canvas);
    HeatmapChartControls controls(&settings);
    controls.setRenderer(canvas);
    controls.setHeader(model);
    auto* layers = canvas->layers();
    EXPECT_EQ(layers->footerMode(), "exact");
    auto* gear = model->chartMenu();
    auto* flow = gear->findChild<QMenu*>("chartMenuOrderFlow");
    ASSERT_TRUE(flow);
    auto* show = flow->findChild<QAction*>("chartMenuFlowFooter");
    auto* cells = flow->findChild<QAction*>("chartMenuFlowCells");
    auto* adaptive = flow->findChild<QAction*>("chartMenuFlowAdaptive");
    ASSERT_TRUE(show && cells && adaptive);
    ASSERT_TRUE(cells->actionGroup() && adaptive->actionGroup() == cells->actionGroup());
    layers->writeFlowFooter(true);
    auto* button = model->control("headerSettings");
    ASSERT_TRUE(button);
    QTest::mouseClick(view, Qt::LeftButton, {}, button->mapToScene(button->boundingRect().center()).toPoint());
    ASSERT_TRUE(QTest::qWaitFor([&] { return gear->isVisible(); }));
    EXPECT_TRUE(show->isChecked());
    EXPECT_TRUE(cells->isChecked());
    EXPECT_FALSE(adaptive->isChecked());
    gear->setActiveAction(flow->menuAction());
    QTest::keyClick(gear, Qt::Key_Right);
    ASSERT_TRUE(QTest::qWaitFor([&] { return flow->isVisible(); }));
    capture("order-flow", flow->grab().toImage());
    QTest::mouseClick(flow, Qt::LeftButton, {}, flow->actionGeometry(adaptive).center());
    EXPECT_EQ(layers->footerMode(), "adaptive");
    EXPECT_TRUE(layers->flowFooter());
    model->showControlsMenu();
    auto* all = model->controlsMenu();
    ASSERT_TRUE(QTest::qWaitFor([&] { return all->isVisible(); }));
    ASSERT_TRUE(all->actions().contains(flow->menuAction()));
    EXPECT_TRUE(adaptive->isChecked());
    EXPECT_FALSE(cells->isChecked());
    all->setActiveAction(flow->menuAction());
    QTest::keyClick(all, Qt::Key_Right);
    ASSERT_TRUE(QTest::qWaitFor([&] { return flow->isVisible(); }));
    flow->setActiveAction(cells);
    QTest::keyClick(flow, Qt::Key_Return);
    EXPECT_EQ(layers->footerMode(), "exact");
    EXPECT_TRUE(layers->flowFooter());
    show->trigger();
    EXPECT_FALSE(layers->flowFooter());
    EXPECT_FALSE(settings.settings().flowFooter);
    // Both menus read the current layer settings on opening.
    ASSERT_TRUE(settings.apply({{"flowFooter", true}}).isEmpty());
    EXPECT_TRUE(layers->flowFooter());
    emit gear->aboutToShow();
    EXPECT_TRUE(show->isChecked());
    ASSERT_TRUE(settings.apply({{"flowFooter", false}}).isEmpty());
    EXPECT_FALSE(layers->flowFooter());
    emit all->aboutToShow();
    EXPECT_FALSE(show->isChecked());
    layers->setFooterMode("adaptive");
    emit gear->aboutToShow();
    EXPECT_TRUE(adaptive->isChecked());
    EXPECT_FALSE(cells->isChecked());
    adaptive->trigger();
    EXPECT_TRUE(layers->flowFooter());
    EXPECT_EQ(layers->footerMode(), "adaptive");
    model->setAvailableTimeframes(instrument::equityIntervals, true);
    emit gear->aboutToShow();
    EXPECT_FALSE(flow->menuAction()->isVisible());
    model->setAvailableTimeframes({});
    controls.setRenderer(nullptr);
    emit all->aboutToShow();
    EXPECT_FALSE(flow->menuAction()->isVisible());
    controls.setRenderer(canvas);
    controls.setMenuHooks({});
    emit all->aboutToShow();
    auto* replacement = gear->findChild<QMenu*>("chartMenuOrderFlow");
    ASSERT_TRUE(replacement);
    EXPECT_TRUE(replacement->menuAction()->isVisible());
    EXPECT_TRUE(replacement->menuAction()->isEnabled());
    EXPECT_TRUE(all->actions().contains(replacement->menuAction()));
    int count = 0;
    for (auto* action : all->actions()) count += action->text() == "Order flow";
    EXPECT_EQ(count, 1);
    controls.setRenderer(nullptr);
}

TEST_F(ChartKeys, PriceAxisOwnsTheLabelMenuAndTogglesEachRowIndependently) {
    auto* canvas = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    auto* axis = root->findChild<QQuickItem*>("priceAxisControl");
    ASSERT_TRUE(canvas && axis && axis->isVisible());
    auto* layers = canvas->layers();
    EXPECT_TRUE(layers->lastPrice());
    EXPECT_FALSE(layers->barCountdown());
    QSignalSpy changes(layers, &chart::LayerVisibility::axisLabelsChanged);
    const auto center = [](QQuickItem* item) {
        return item->mapToScene(item->boundingRect().center()).toPoint();
    };
    QTest::mouseClick(view, Qt::RightButton, {}, center(canvas));
    EXPECT_FALSE(QApplication::activePopupWidget());
    for (int row : {0, 1}) {
        QTest::mouseClick(view, Qt::RightButton, {}, center(axis));
        ASSERT_TRUE(QTest::qWaitFor([] { return QApplication::activePopupWidget() != nullptr; }));
        auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        ASSERT_TRUE(menu);
        ASSERT_EQ(menu->objectName(), "priceAxisMenu");
        const auto actions = menu->actions();
        ASSERT_EQ(actions.size(), 2);
        EXPECT_EQ(actions[0]->text(), "Last price");
        EXPECT_EQ(actions[1]->text(), "Countdown");
        EXPECT_EQ(actions[0]->isChecked(), row == 0);
        EXPECT_FALSE(actions[1]->isChecked());
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(actions[row]).center());
        ASSERT_TRUE(QTest::qWaitFor([] { return QApplication::activePopupWidget() == nullptr; }));
        EXPECT_FALSE(layers->lastPrice());
        EXPECT_EQ(layers->barCountdown(), row == 1);
        EXPECT_EQ(changes.size(), row + 1);
    }
    chart::LayerVisibility fresh;
    EXPECT_TRUE(fresh.lastPrice());
    EXPECT_FALSE(fresh.barCountdown());
}
} // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("SENTINEL_GUI_API_PORT", "0");
    QApplication app(argc, argv);
    if (app.platformName() != "offscreen") return 2;
    QQuickWindow::setSceneGraphBackend("software");
    QTemporaryDir settings;
    if (!settings.isValid()) return 2;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    for (auto scope : {QSettings::UserScope, QSettings::SystemScope})
        QSettings::setPath(QSettings::IniFormat, scope, settings.path());
    ClientConfig client;
    client.gui.apiPort = 0;
    GuiConfigStore::instance().setClientConfig(client);
    Q_INIT_RESOURCE(sentinel_ui_fonts);
    Q_INIT_RESOURCE(sentinel_svg_resources);
    ThemeManager::instance().initializeDefaults();
    ThemeManager::instance().applyTheme("dark", &app);
    FontManager::instance().initialize(&app);
    qmlRegisterModule("Sentinel", 1, 0);
    qmlRegisterType<UnifiedGridRenderer>("Sentinel", 1, 0, "UnifiedGridRenderer");
    qmlRegisterType<TimeAxisModel>("Sentinel", 1, 0, "TimeAxisModel");
    qmlRegisterType<PriceAxisModel>("Sentinel", 1, 0, "PriceAxisModel");
    registerSentinelChartsTypes();
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
