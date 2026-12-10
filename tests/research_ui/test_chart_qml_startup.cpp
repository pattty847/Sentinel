#include <gtest/gtest.h>
#include "mainwindow/QmlSceneController.h"
#include "widgets/ChartDock.hpp"
#include "widgets/HeaderStripModel.hpp"
#include "widgets/StockChartDock.hpp"
#include "UnifiedGridRenderer.h"
#include "models/TimeAxisModel.hpp"
#include "models/PriceAxisModel.hpp"
#include "render/CandlestickBatched.hpp"
#include "render/CandlestickOverlayItem.hpp"
#include "render/AlgoOverlayRenderer.hpp"
#include "render/PaperTradeOverlayModel.hpp"
#include "render/PaperTradeOverlayRenderer.hpp"
#include "themes/ThemeManager.hpp"
#include "themes/ThemePalette.hpp"
#include "themes/FontManager.hpp"
#include <QApplication>
#include <QDir>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlProperty>
#include <QQuickItem>
#include <QScopeGuard>
#include <QSettings>
#include <QTemporaryDir>
#include <memory>

namespace {
QStringList* capturedWarnings = nullptr;

void captureWarning(QtMsgType type, const QMessageLogContext&, const QString& message) {
    if (type == QtWarningMsg && capturedWarnings) capturedWarnings->append(message);
}

void expectTooltipColours(QObject* root, int expectedTips, int expectedLabels) {
    ASSERT_NE(root, nullptr);
    int tips = 0;
    int labels = 0;
    for (auto* object : root->findChildren<QObject*>()) {
        if (object->metaObject()->indexOfProperty("pointerItem") < 0) continue;
        ++tips;
        auto* background = object->property("background").value<QObject*>();
        ASSERT_NE(background, nullptr);
        EXPECT_EQ(background->property("color").value<QColor>(), theme::bg2());
        EXPECT_EQ(QQmlProperty::read(background, "border.color").value<QColor>(), theme::line());
        auto* content = object->property("contentItem").value<QObject*>();
        ASSERT_NE(content, nullptr);
        // The stock signal card supplies its own Column instead of the shared Label.
        if (content->metaObject()->indexOfProperty("color") >= 0) {
            ++labels;
            EXPECT_EQ(content->property("color").value<QColor>(), theme::text2());
        }
    }
    EXPECT_EQ(tips, expectedTips);
    EXPECT_EQ(labels, expectedLabels);
}

// Each CTest invocation runs one case in a fresh process: registration and QML's
// module/type caches are process-wide. Do not register the complete module in main().
class ChartQmlStartup : public testing::TestWithParam<bool> {};

TEST_P(ChartQmlStartup, TooltipsHaveThemeColoursBeforeTheFirstFrame) {
    QStringList warnings;
    capturedWarnings = &warnings;
    const auto previous = qInstallMessageHandler(captureWarning);
    const auto restoreHandler = qScopeGuard([&] {
        qInstallMessageHandler(previous);
        capturedWarnings = nullptr;
    });

    std::unique_ptr<ChartDock> chart;
    // DockFactory creates the empty depth view first, then the stock view loads
    // its QML. MainWindowGPU loads the depth scene only after creating the docks.
    // Also cover a stock dock used alone (the research UI's first engine).
    if (GetParam()) chart = std::make_unique<ChartDock>();
    StockChartDock stock;
    ASSERT_EQ(stock.qquickView()->status(), QQuickView::Ready);
    expectTooltipColours(stock.qquickView()->rootObject(), 3, 2);

    if (chart) {
        auto* view = chart->qquickView();
        view->rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject*>(nullptr));
        view->rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject*>(nullptr));
        QmlSceneController scene(view);
        scene.setHeaderModel(chart->header());
        scene.loadQmlSource();
        ASSERT_TRUE(scene.isValid());
        expectTooltipColours(view->rootObject(), 6, 6);
    }

    // Another dock must reuse the registration, not replace the singleton's type ID.
    const int themeType = qmlTypeId("Sentinel.Charts", 1, 0, "ChartTheme");
    EXPECT_GE(themeType, 0);
    {
        StockChartDock anotherStock;
        EXPECT_EQ(qmlTypeId("Sentinel.Charts", 1, 0, "ChartTheme"), themeType);
    }

    // No show(), render loop or event-loop delay: check initial binding evaluation.
    QStringList themeErrors;
    for (const auto& warning : warnings) {
        if (warning.contains("ChartTheme") && warning.contains("ReferenceError"))
            themeErrors.append(warning);
    }
    EXPECT_TRUE(themeErrors.isEmpty()) << themeErrors.join('\n').toStdString();
}

INSTANTIATE_TEST_SUITE_P(StartupOrder, ChartQmlStartup, testing::Values(true, false),
                        [](const testing::TestParamInfo<bool>& info) {
                            return info.param ? "AppDocks" : "StockDockOnly";
                        });
} // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qunsetenv("SENTINEL_QML_PATH");
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    QApplication app(argc, argv);
    QTemporaryDir settings;
    if (!settings.isValid()) return 1;
    const auto oldCwd = QDir::currentPath();
    if (!QDir::setCurrent(settings.path())) return 1;
    const auto restoreCwd = qScopeGuard([&] { QDir::setCurrent(oldCwd); });
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settings.path());
    Q_INIT_RESOURCE(sentinel_svg_resources);
    Q_INIT_RESOURCE(sentinel_ui_fonts);
    ThemeManager::instance().initializeDefaults();
    ThemeManager::instance().applyTheme("dark", &app);
    FontManager::instance().initialize(&app);

    // Match apps/sentinel_gui/main.cpp's partial registrations. Calling the
    // generated Sentinel.Charts registrar here would mask the startup bug.
    qmlRegisterModule("Sentinel", 1, 0);
    qmlRegisterType<UnifiedGridRenderer>("Sentinel", 1, 0, "UnifiedGridRenderer");
    qmlRegisterType<TimeAxisModel>("Sentinel", 1, 0, "TimeAxisModel");
    qmlRegisterType<PriceAxisModel>("Sentinel", 1, 0, "PriceAxisModel");
    qmlRegisterType<AlgoOverlayRenderer>("Sentinel", 1, 0, "AlgoOverlayRenderer");
    qmlRegisterType<PaperTradeOverlayModel>("Sentinel", 1, 0, "PaperTradeOverlayModel");
    qmlRegisterType<PaperTradeOverlayRenderer>("Sentinel", 1, 0, "PaperTradeOverlayRenderer");
    qmlRegisterModule("Sentinel.Charts", 1, 0);
    qmlRegisterType<CandlestickBatched>("Sentinel.Charts", 1, 0, "CandlestickBatched");
    qmlRegisterType<CandlestickOverlayItem>("Sentinel.Charts", 1, 0, "CandlestickOverlayItem");
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
