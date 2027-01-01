#include <gtest/gtest.h>
#include "mainwindow/QmlSceneController.h"
#include "widgets/ChartDock.hpp"
#include "widgets/HeaderStripModel.hpp"
#include "widgets/StockChartDock.hpp"
#include "themes/ThemeManager.hpp"
#include "themes/ThemePalette.hpp"
#include "themes/FontManager.hpp"
#include <QApplication>
#include <QDir>
#include <QList>
#include <QQmlContext>
#include <QQmlProperty>
#include <QQuickItem>
#include <QScopeGuard>
#include <QSettings>
#include <QTemporaryDir>
#include <memory>

// The same bootstrap as sentinel-gui; its main() is renamed for this test target.
void registerMetaTypesAndQml();

namespace {
QStringList* capturedWarnings = nullptr;

void captureWarning(QtMsgType type, const QMessageLogContext&, const QString& message) {
    if (type == QtWarningMsg && capturedWarnings) capturedWarnings->append(message);
}

void expectTooltipColours(QObject* root, int expectedTips, int expectedLabels, const QStringList& gutters = {}) {
    ASSERT_NE(root, nullptr);
    QList<QQuickItem*> pointers;
    int labels = 0;
    for (auto* object : root->findChildren<QObject*>()) {
        if (object->metaObject()->indexOfProperty("pointerItem") < 0) continue;
        pointers.append(object->property("pointerItem").value<QQuickItem*>());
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
    EXPECT_EQ(pointers.size(), expectedTips);
    EXPECT_EQ(labels, expectedLabels);
    for (const auto& name : gutters) {
        const auto items = root->findChildren<QQuickItem*>(name);
        ASSERT_EQ(items.size(), 1) << name.toStdString();
        EXPECT_EQ(pointers.count(items.first()), 1) << name.toStdString();
    }
}

// Each CTest invocation runs one case in a fresh process: registration and QML's
// module/type caches are process-wide. Use the app bootstrap without extra registrations.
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
    ASSERT_EQ(stock.qquickView()->status(), QQuickView::Ready)
        << warnings.join('\n').toStdString();
    expectTooltipColours(stock.qquickView()->rootObject(), 3, 2);

    if (chart) {
        auto* view = chart->qquickView();
        view->rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject*>(nullptr));
        view->rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject*>(nullptr));
        QmlSceneController scene(view);
        scene.setHeaderModel(chart->header());
        scene.loadQmlSource();
        ASSERT_TRUE(scene.isValid());
        // The seven chart tips and one themed label for each indicator gutter.
        const auto details = view->rootObject()->findChildren<QObject*>("chartDetailToolTip");
        ASSERT_EQ(details.size(), 1) << "the stock feed's and the CVD title's hover detail";
        EXPECT_GE(details.first()->metaObject()->indexOfProperty("pointerItem"), 0);
        EXPECT_FALSE(details.first()->property("visible").toBool()) << "nothing is pointed at yet";
        EXPECT_TRUE(details.first()->property("text").toString().isEmpty());
        expectTooltipColours(view->rootObject(), 11, 11, {"cvdValueGutter", "rsiValueGutter", "volumeValueGutter"});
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

    registerMetaTypesAndQml();
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
