#include "widgets/DockablePanel.hpp"
#include "widgets/WatchlistDock.hpp"
#include "widgets/HeaderStripModel.hpp"
#include "render/HeaderSvgIcon.hpp"
#include "widgets/OrderBookDock.hpp"
#include "widgets/SecFilingDock.hpp"
#include "widgets/HeatmapSettingsDialog.hpp"
#include "themes/DarkTheme.hpp"
#include <QSplitter>
#include <QMenu>
#include <QPainter>
#include <QStyleOption>
#include <QHoverEvent>
#include <QHeaderView>
#include <QTableWidget>
#include <QApplication>
#include <QMainWindow>
#include "widgets/StatusBar.hpp"
#include "widgets/BookAgeText.hpp"
#include "themes/ThemePalette.hpp"
#include "widgets/HeatmapTelemetryDock.hpp"
#include "datasources/RemoteGridDataSource.hpp"
#include <QDateTime>
#include <QLabel>
#include <QFrame>
#include <QStatusBar>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <gtest/gtest.h>
#include <memory>

void qml_register_types_Sentinel_Charts();

namespace {
class Panel final : public DockablePanel {
public:
    Panel(const QString& id, QWidget* parent) : DockablePanel(id, id, parent) {}
    void buildUi() override {}
};
TEST(ShellChrome, TablesShareRowGeometryAndHeaderTypography) {
    SecFilingDock sec;
    OrderBookDock dom;
    HeatmapGradientEditor gradient("gradient");
    gradient.setStops({{0.0, "#000000"}, {1.0, "#ffffff"}});
    QList<QTableView*> tables = sec.findChildren<QTableView*>();
    tables.append(dom.findChildren<QTableView*>());
    tables.append(gradient.table());
    ASSERT_EQ(tables.size(), 4);
    for (auto* table : tables) {
        table->ensurePolished();
        auto* header = table->horizontalHeader();
        EXPECT_EQ(table->verticalHeader()->defaultSectionSize(), 22);
        EXPECT_EQ(table->verticalHeader()->minimumSectionSize(), 22);
        EXPECT_EQ(table->verticalHeader()->maximumSectionSize(), 22);
        EXPECT_EQ(header->font().pixelSize(), 11);
        EXPECT_EQ(header->font().weight(), QFont::Normal);
        EXPECT_FALSE(header->highlightSections());
        EXPECT_TRUE(header->styleSheet().contains("#93a1af"));
    }
    EXPECT_EQ(gradient.table()->rowHeight(0), 22);
    auto* tx = sec.findChild<QTableView*>("secTransactions");
    EXPECT_EQ(tx->model()->headerData(3, Qt::Horizontal, Qt::TextAlignmentRole).toInt(), int(Qt::AlignRight | Qt::AlignVCenter));
    WatchlistDock watch;
    watch.show();
    QCoreApplication::processEvents();
    auto* tree = watch.findChild<QTreeView*>("watchRows");
    EXPECT_EQ(tree->visualRect(tree->model()->index(0, 0)).height(), 22);
    EXPECT_EQ(tree->header()->font().pixelSize(), 11);
    EXPECT_EQ(tree->header()->defaultAlignment(), Qt::AlignLeft | Qt::AlignVCenter);
}

TEST(ShellChrome, SplittersKeepAOnePixelLineInsideAFivePixelHandle) {
    const QString previous = qApp->styleSheet();
    qApp->setStyleSheet(DarkTheme().stylesheet());
    for (auto orientation : {Qt::Horizontal, Qt::Vertical}) {
        SCOPED_TRACE(int(orientation));
        QSplitter splitter(orientation);
        splitter.addWidget(new QWidget);
        splitter.addWidget(new QWidget);
        splitter.resize(300, 300);
        splitter.show();
        QCoreApplication::processEvents();
        QTest::mouseMove(splitter.widget(0), QPoint(10, 10));
        QCoreApplication::processEvents();
        auto* handle = splitter.handle(1);
        // Offscreen cursor state can survive destruction of the preceding handle.
        QHoverEvent leave(QEvent::HoverLeave, QPointF(-1, -1), QPointF(-1, -1), QPointF(2, 2));
        QApplication::sendEvent(handle, &leave);
        EXPECT_EQ(orientation == Qt::Horizontal ? handle->width() : handle->height(), 5);
        const auto pixels = handle->grab().toImage();
        int lines = 0;
        for (int p = 0; p < 5; ++p) {
            const QColor pixel = orientation == Qt::Horizontal ? pixels.pixelColor(p, 20) : pixels.pixelColor(20, p);
            if (pixel == theme::divider()) ++lines;
        }
        QStringList samples;
        for (int p = 0; p < 5; ++p)
            samples << (orientation == Qt::Horizontal ? pixels.pixelColor(p, 20) : pixels.pixelColor(20, p)).name();
        EXPECT_EQ(lines, 1) << samples.join(",").toStdString() << " size=" << handle->width() << "x" << handle->height();
        QHoverEvent enter(QEvent::HoverEnter, QPointF(2, 2), QPointF(2, 2), QPointF(-1, -1));
        QApplication::sendEvent(handle, &enter);
        const auto hovered = handle->grab().toImage();
        EXPECT_NE(hovered, pixels);
        QImage overlay(handle->size(), QImage::Format_ARGB32_Premultiplied);
        overlay.fill(Qt::transparent);
        QStyleOption option;
        option.rect = overlay.rect();
        option.state = QStyle::State_Enabled | QStyle::State_MouseOver;
        if (orientation == Qt::Horizontal) option.state |= QStyle::State_Horizontal;
        { QPainter painter(&overlay); splitter.style()->drawControl(QStyle::CE_Splitter, &option, &painter, &splitter); }
        EXPECT_EQ(overlay.pixelColor(overlay.rect().center()), QColor(0, 170, 255, 102));
        QTest::mousePress(handle, Qt::LeftButton, Qt::NoModifier, handle->rect().center());
        QApplication::sendEvent(handle, &leave); // Drag highlight remains even outside the hover area.
        EXPECT_EQ(handle->grab().toImage(), hovered);
        QTest::mouseRelease(handle, Qt::LeftButton, Qt::NoModifier, handle->rect().center());
    }
    QMainWindow host;
    host.ensurePolished();
    EXPECT_EQ(host.style()->pixelMetric(QStyle::PM_DockWidgetSeparatorExtent, nullptr, &host), 5);
    for (bool horizontal : {false, true}) {
        QImage pixels(horizontal ? QSize(30, 5) : QSize(5, 30), QImage::Format_ARGB32_Premultiplied);
        pixels.fill(Qt::transparent);
        QStyleOption option;
        option.rect = pixels.rect();
        option.state = QStyle::State_Enabled;
        if (horizontal) option.state |= QStyle::State_Horizontal;
        { QPainter painter(&pixels); host.style()->drawPrimitive(QStyle::PE_IndicatorDockWidgetResizeHandle, &option, &painter, &host); }
        int linePixels = 0;
        for (int p = 0; p < 5; ++p)
            linePixels += (horizontal ? pixels.pixelColor(15, p) : pixels.pixelColor(p, 15)) == theme::divider();
        EXPECT_EQ(linePixels, 1);
        pixels.fill(Qt::transparent);
        option.state |= QStyle::State_MouseOver;
        { QPainter painter(&pixels); host.style()->drawPrimitive(QStyle::PE_IndicatorDockWidgetResizeHandle, &option, &painter, &host); }
        EXPECT_EQ(pixels.pixelColor(pixels.rect().center()), QColor(0, 170, 255, 102));
    }
    qApp->setStyleSheet(previous);
}

TEST(ShellChrome, StatusFieldsRemainOneLeftClusterAtWideSizes) {
    StatusBar bar;
    bar.resize(1200, 28);
    bar.show();
    QCoreApplication::processEvents();
    auto* symbol = bar.findChild<QLabel*>("marketSymbol");
    auto* state = bar.findChild<QLabel*>("marketState");
    auto* age = bar.findChild<QLabel*>("marketBookAge");
    EXPECT_EQ(symbol->x(), 8);
    EXPECT_LT(state->x() - symbol->geometry().right(), 24);
    EXPECT_LT(age->x() - state->geometry().right(), 24);
    EXPECT_LT(age->geometry().right(), 500);
    const auto dividers = bar.findChildren<QFrame*>("statusSeparator");
    ASSERT_EQ(dividers.size(), 2);
    for (auto* divider : dividers) EXPECT_EQ(divider->width(), 1);
}

TEST(ShellChrome, LiveMarketStateUsesPositiveInkOnlyWhileLive) {
    MarketHealth health;
    StatusBar bar;
    bar.show();
    bar.setMarketHealth(&health);
    health.setActiveSymbol("BTC-USD");
    health.setTransport(MarketHealth::Transport::Connected);
    health.subscriptionRequested("BTC-USD");
    health.subscriptionAcknowledged("BTC-USD");
    health.bookReceived("BTC-USD", QDateTime::currentMSecsSinceEpoch());
    auto* state = bar.findChild<QLabel*>("marketState");
    ASSERT_NE(state, nullptr);
    EXPECT_EQ(state->text(), "Live");
    EXPECT_EQ(state->palette().color(QPalette::WindowText), theme::positive());

    health.bookStale("BTC-USD");
    EXPECT_EQ(state->text(), "Stale");
    EXPECT_NE(state->palette().color(QPalette::WindowText), theme::positive());
    EXPECT_EQ(state->palette().color(QPalette::WindowText), QColor("#ffcc80"));

    health.bookReceived("BTC-USD", QDateTime::currentMSecsSinceEpoch());
    ASSERT_EQ(state->text(), "Live");
    bar.setMarketHealth(nullptr);
    EXPECT_EQ(state->text(), "Unavailable");
    EXPECT_NE(state->palette().color(QPalette::WindowText), theme::positive());
    EXPECT_EQ(state->palette().color(QPalette::WindowText), QColor("#b0b0b0"));
}

TEST(ShellChrome, BookAgeHasOneSpellingAndDomOnlyRepeatsAbnormalState) {
    EXPECT_EQ(bookAgeText(std::nullopt), "Book age: Unknown");
    EXPECT_EQ(bookAgeText(100), "Book age: 0.1s");
    EXPECT_EQ(bookAgeText(60000), "Book age: 1m");
    StatusBar bar;
    bar.show();
    EXPECT_EQ(bar.findChild<QLabel*>("marketBookAge")->text(), "Book age: Unknown");
    RemoteGridDataSource source("127.0.0.1", "1");
    auto* health = source.marketHealth();
    health->setActiveSymbol("BTC-USD");
    health->setTransport(MarketHealth::Transport::Connected);
    health->subscriptionRequested("BTC-USD");
    health->subscriptionAcknowledged("BTC-USD");
    health->bookReceived("BTC-USD", QDateTime::currentMSecsSinceEpoch());
    bar.setMarketHealth(health);
    EXPECT_TRUE(bar.findChild<QLabel*>("marketBookAge")->text().startsWith("Book age: "));
    HeatmapTelemetryDock telemetry;
    telemetry.setMarketHealth(health);
    telemetry.show();
    telemetry.refresh();
    EXPECT_TRUE(telemetry.valueText("marketDetail").contains("Book age: "));
    EXPECT_FALSE(telemetry.valueText("marketDetail").contains("Book receive age"));
    OrderBookDock dom(nullptr, &source);
    dom.onSymbolChanged("BTC-USD");
    dom.show();
    auto refresh = [&] {
        QCoreApplication::processEvents();
        QMetaObject::invokeMethod(&dom, "refreshDisplay", Qt::DirectConnection);
    };
    refresh();
    auto* state = dom.findChild<QLabel*>("domFreshness");
    ASSERT_TRUE(state);
    EXPECT_TRUE(state->isHidden());
    health->bookStale("BTC-USD");
    refresh();
    EXPECT_FALSE(state->isHidden());
    EXPECT_TRUE(state->text().startsWith("Stale · Book age: "));
    EXPECT_FALSE(state->text().endsWith("Unknown"));
}

TEST(ShellChrome, MenuTogglesHaveAnEmptyIndicatorAndADistinctCheckedState) {
    QMenu menu;
    menu.setStyleSheet(DarkTheme().stylesheet());
    auto* toggle = menu.addAction("Trades");
    toggle->setCheckable(true);
    menu.addAction("Plain command");
    menu.show();
    menu.setActiveAction(nullptr);
    QCoreApplication::processEvents();
    const QRect row = menu.actionGeometry(toggle);
    auto off = menu.grab().toImage();
    int border = 0;
    for (int y = row.top(); y <= row.bottom(); ++y)
        for (int x = row.left(); x < row.left() + 24; ++x)
            border += off.pixelColor(x, y) == QColor("#93A1AF");
    EXPECT_GE(border, 24);
    toggle->setChecked(true);
    auto on = menu.grab().toImage();
    EXPECT_NE(on.copy(QRect(row.left(), row.top(), 24, row.height())),
              off.copy(QRect(row.left(), row.top(), 24, row.height())));
}

TEST(ShellChrome, ChartMenuCommandsDoNotAddLoneIcons) {
    HeaderStripModel header;
    for (const char* name : {"chartQuickSearchAction", "chartScreenshotAction", "chartLayoutsAction"}) {
        auto* action = header.findChild<QAction*>(name);
        ASSERT_TRUE(action);
        EXPECT_TRUE(action->icon().isNull());
    }
}

// The mono icons ship white with partial opacity (MP's dim squares); a tint recolours every
// painted pixel and keeps its alpha. The colour icons keep their own colours. Every layer
// icon of the header exists in both sets.
TEST(ShellChrome, HeaderIconTintKeepsAlphaAndEveryLayerIconExists) {
    initHeaderIconResources();
    for (const char *name : {"candles", "heatmap", "extend", "footprint", "mp", "sessions", "squares", "naked-levels"})
        for (const char *set : {"color", "mono"})
            EXPECT_FALSE(HeaderSvgIcon::rasterize(QString(":/header-icons/%1/%2.svg").arg(set, name), {20, 20}, {}).isNull())
                << set << "/" << name;
    const QColor amber("#F2A33A");
    const QImage white = HeaderSvgIcon::rasterize(":/header-icons/mono/mp.svg", {24, 24}, {});
    const QImage tinted = HeaderSvgIcon::rasterize(":/header-icons/mono/mp.svg", {24, 24}, amber);
    ASSERT_FALSE(tinted.isNull());
    // (2..3.5, 2..22) is the axis at 0.45 opacity; (5..7.5, 9..11.5) a full square.
    const QColor axis = tinted.pixelColor(2, 12), square = tinted.pixelColor(6, 10);
    EXPECT_NEAR(axis.alphaF(), 0.45, 0.02);
    EXPECT_EQ(qAlpha(white.pixel(2, 12)), qAlpha(tinted.pixel(2, 12))) << "alpha kept";
    EXPECT_EQ(square, amber);
    EXPECT_NEAR(axis.red(), amber.red(), 3) << "un-premultiplied colour is the tint";
    EXPECT_NEAR(axis.green(), amber.green(), 3);
    EXPECT_NEAR(axis.blue(), amber.blue(), 3);
    const QImage colour = HeaderSvgIcon::rasterize(":/header-icons/color/candles.svg", {24, 24}, {});
    EXPECT_EQ(colour.pixelColor(4, 12), QColor("#F6465D")) << "the SVG's own red";
}

TEST(ShellChrome, EnabledChartLayersHaveUnderlines) {
    QQmlEngine engine;
    QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/header/HeaderStrip.qml"));
    ASSERT_EQ(component.status(), QQmlComponent::Ready) << component.errorString().toStdString();
    std::unique_ptr<QObject> root(component.create());
    ASSERT_TRUE(root) << component.errorString().toStdString();
    auto *strip = qobject_cast<QQuickItem *>(root.get());
    ASSERT_TRUE(strip);
    strip->setWidth(1920);
    strip->setProperty("footprint", true);
    QCoreApplication::processEvents();

    const auto control = [&](const char *name) { return strip->findChild<QQuickItem *>(name); };
    for (const char *name : {"headerCandles", "headerHeatmap", "headerFootprint", "headerProfiles"})
        ASSERT_TRUE(control(name)) << name;
    const auto mark = [&](const char *name) { return control(name)->property("mark").toString(); };
    const auto markColor = [&](const char *name) {
        return control(name)->findChild<QQuickItem *>("mark")->property("color").value<QColor>();
    };
    const auto ink = [&](const char *name) { return control(name)->property("ink").value<QColor>(); };
    for (const char *name : {"headerCandles", "headerHeatmap", "headerFootprint"}) {
        EXPECT_EQ(mark(name), "layer") << name;
        EXPECT_EQ(markColor(name), QColor("#C58A1E")) << name;
        EXPECT_EQ(ink(name), QColor("#F2A33A")) << name;
        EXPECT_NE(markColor(name), QColor("#8B929C")) << name;
    }
    EXPECT_EQ(mark("headerProfiles"), "");
    EXPECT_FALSE(control("headerTpo")) << "the retired TPO toggle is gone";
    EXPECT_FALSE(control("headerVolumeProfile")) << "the retired VP toggle is gone";

    strip->setProperty("footprint", false);
    QCoreApplication::processEvents();
    EXPECT_EQ(mark("headerFootprint"), "");
    for (const char *name : {"headerCandles", "headerHeatmap"}) {
        EXPECT_EQ(mark(name), "layer") << name;
        EXPECT_EQ(markColor(name), QColor("#C58A1E")) << name;
        EXPECT_EQ(ink(name), QColor("#F2A33A")) << name;
    }

    QQmlComponent timeframeComponent(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/header/HButton.qml"));
    ASSERT_EQ(timeframeComponent.status(), QQmlComponent::Ready) << timeframeComponent.errorString().toStdString();
    std::unique_ptr<QObject> timeframe(timeframeComponent.create());
    ASSERT_TRUE(timeframe) << timeframeComponent.errorString().toStdString();
    timeframe->setProperty("segment", true);
    timeframe->setProperty("flat", true);
    timeframe->setProperty("checked", true);
    EXPECT_EQ(timeframe->property("mark").toString(), "choice");
    EXPECT_EQ(timeframe->findChild<QQuickItem *>("mark")->property("color").value<QColor>(), QColor("#0E9EB4"));
}

TEST(ShellChrome, MenuChecksAndIconsUseTheSameLeftColumn) {
    QMenu menu;
    menu.setStyleSheet(DarkTheme().stylesheet());
    auto* toggle = menu.addAction("Toggle");
    toggle->setCheckable(true);
    QPixmap icon(14, 14);
    icon.fill(Qt::red);
    auto* command = menu.addAction(QIcon(icon), "Command");
    command->setIconVisibleInMenu(true);
    menu.show();
    menu.setActiveAction(nullptr);
    QCoreApplication::processEvents();
    const auto pixels = menu.grab().toImage();
    const auto leftEdge = [&](QAction* action, QColor color) {
        const QRect row = menu.actionGeometry(action);
        int left = pixels.width();
        for (int y = row.top(); y <= row.bottom(); ++y)
            for (int x = row.left(); x < row.left() + 24; ++x)
                if (pixels.pixelColor(x, y) == color) left = std::min(left, x);
        return left;
    };
    const int checkLeft = leftEdge(toggle, QColor("#93A1AF"));
    const int iconLeft = leftEdge(command, Qt::red);
    EXPECT_LT(checkLeft, 24);
    EXPECT_EQ(checkLeft, iconLeft);
}

TEST(ShellChrome, MenuChevronsUseTheDimSixByEightAsset) {
    QMenu menu;
    menu.setStyleSheet(DarkTheme().stylesheet());
    menu.addMenu("Submenu");
    menu.show();
    menu.setActiveAction(nullptr);
    QCoreApplication::processEvents();
    const auto pixels = menu.grab().toImage();
    QRect mark;
    for (int y = 2; y < pixels.height() - 2; ++y)
        for (int x = pixels.width() - 22; x < pixels.width() - 2; ++x) {
            const QColor color = pixels.pixelColor(x, y);
            if (color.blue() > 120 && color.red() < 180 && color.blue() > color.red())
                mark = mark.united(QRect(x, y, 1, 1));
        }
    EXPECT_FALSE(mark.isEmpty());
    EXPECT_LE(mark.width(), 6);
    EXPECT_LE(mark.height(), 8);
}

TEST(ShellChrome, TitlesFollowTabSplitHideFloatAndRestore) {
    QMainWindow host;
    host.resize(900, 500);
    auto* a = new Panel("a", &host);
    auto* b = new QDockWidget("b", &host);
    b->setObjectName("b");
    b->setWidget(new QWidget);
    host.addDockWidget(Qt::LeftDockWidgetArea, a);
    host.addDockWidget(Qt::RightDockWidgetArea, b);
    host.show();
    QCoreApplication::processEvents();
    EXPECT_EQ(a->titleBarWidget(), nullptr);
    host.tabifyDockWidget(a, b);
    ASSERT_TRUE(QTest::qWaitFor([&] { return a->titleBarWidget() && b->titleBarWidget(); }));
    EXPECT_EQ(a->titleBarWidget()->height(), 0);
    b->raise();
    QCoreApplication::processEvents();
    ASSERT_TRUE(b->titleBarWidget());
    EXPECT_EQ(b->titleBarWidget()->height(), 0);
    const auto saved = host.saveState();
    b->hide();
    ASSERT_TRUE(QTest::qWaitFor([&] { return !a->titleBarWidget(); }));
    b->show();
    ASSERT_TRUE(QTest::qWaitFor([&] { return a->titleBarWidget(); }));
    b->setFloating(true);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !a->titleBarWidget() && !b->titleBarWidget(); }));
    b->setFloating(false);
    ASSERT_TRUE(host.restoreState(saved));
    ASSERT_TRUE(QTest::qWaitFor([&] { return a->titleBarWidget() && b->titleBarWidget(); }));
    host.removeDockWidget(b);
    host.addDockWidget(Qt::RightDockWidgetArea, b);
    host.splitDockWidget(a, b, Qt::Horizontal);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !a->titleBarWidget() && !b->titleBarWidget(); }));
}
}
int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    Q_INIT_RESOURCE(sentinel_svg_resources);
    qml_register_types_Sentinel_Charts();
    QTemporaryDir settings;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
