#include "widgets/DockablePanel.hpp"
#include "mainwindow/QmlSceneController.h"
#include "widgets/WatchlistDock.hpp"
#include "widgets/HeaderStripModel.hpp"
#include "render/HeaderSvgIcon.hpp"
#include "widgets/OrderBookDock.hpp"
#include "widgets/SecFilingDock.hpp"
#include "widgets/HeatmapSettingsDialog.hpp"
#include "themes/DarkTheme.hpp"
#include "themes/HeaderMenuStyle.hpp"
#include <QSplitter>
#include <QFile>
#include <QActionGroup>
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
#include <QSet>
#include <gtest/gtest.h>
#include <memory>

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
        const auto height = table->verticalHeader()->defaultSectionSize();
        if (table == gradient.table()) {
            EXPECT_GE(height, 34);
            for (int col = 0; col < 3; ++col) {
                const auto* editor = gradient.table()->cellWidget(0, col);
                ASSERT_NE(editor, nullptr);
                EXPECT_GE(height, editor->minimumSizeHint().height()) << col;
            }
        } else {
            EXPECT_EQ(height, 22);
        }
        EXPECT_EQ(table->verticalHeader()->minimumSectionSize(), height);
        EXPECT_EQ(table->verticalHeader()->maximumSectionSize(), height);
        EXPECT_EQ(header->font().pixelSize(), 11);
        EXPECT_EQ(header->font().weight(), QFont::Normal);
        EXPECT_FALSE(header->highlightSections());
        EXPECT_TRUE(header->styleSheet().contains("#93a1af"));
    }
    EXPECT_EQ(gradient.table()->rowHeight(0), gradient.table()->verticalHeader()->defaultSectionSize());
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

TEST(ShellChrome, BookAgeHasOneSpellingAndDomKeepsAgeInTheTooltip) {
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
    health->bookReceived("BTC-USD", QDateTime::currentMSecsSinceEpoch() - 120000);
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
    dom.resize(650, 600);
    dom.show();
    auto* state = dom.findChild<QLabel*>("domFreshness");
    ASSERT_TRUE(state);
    const auto check = [&](const QString& text, const QString& reason = {}) {
        SCOPED_TRACE(text.toStdString());
        ASSERT_TRUE(QMetaObject::invokeMethod(&dom, "refreshDisplay", Qt::DirectConnection));
        QCoreApplication::processEvents();
        EXPECT_TRUE(state->isVisible());
        EXPECT_EQ(state->text(), text);
        EXPECT_LE(state->fontMetrics().horizontalAdvance(text), state->contentsRect().width());
        EXPECT_TRUE(state->toolTip().startsWith(text + " · Book age: "));
        EXPECT_EQ(state->toolTip().count("Book age:"), 1);
        EXPECT_FALSE(state->toolTip().contains("Unknown"));
        EXPECT_EQ(state->toolTip().section('\n', 1), reason);
    };
    check("Live"); // quiet for two minutes
    MarketHealth::ChartFacts chart;
    chart.symbol = "BTC-USD";
    chart.loading = true;
    health->setChartState(chart);
    check("Waiting for heatmap/history", "Loading chart history");
    chart.loading = false;
    chart.partial = true;
    chart.reason = "Missing history range";
    health->setChartState(chart);
    check("History partial", chart.reason);
    check("History partial", chart.reason); // no accumulated reason
    health->setChartState({});
    health->bookStale("BTC-USD");
    check("Stale", "Book snapshot recovery timed out");
    health->setTransport(MarketHealth::Transport::Disconnected);
    check("Disconnected");
    health->setTransport(MarketHealth::Transport::Reconnecting);
    check("Reconnecting");
    health->setTransport(MarketHealth::Transport::Connected);
    health->subscriptionRequested("BTC-USD");
    check("Waiting for subscription");
    health->subscriptionAcknowledged("BTC-USD");
    check("Waiting for book");
    health->bookUnavailable("BTC-USD", "invalid_tick");
    check("Unavailable", "Invalid book tick");
    health->bookReceived("BTC-USD", QDateTime::currentMSecsSinceEpoch());
    check("Live");
}

TEST(ShellChrome, NarrowDomDistinguishesRemoteWaitsAndEquities) {
    RemoteGridDataSource source("127.0.0.1", "1");
    auto* health = source.marketHealth();
    health->setTransport(MarketHealth::Transport::Connected);
    health->subscriptionRequested("BTC-USD");
    OrderBookDock dom(nullptr, &source);
    dom.onSymbolChanged("BTC-USD");
    QFont font("Menlo");
    font.setPixelSize(13);
    dom.setFont(font);
    dom.resize(180, 600);
    dom.show();
    auto* state = dom.findChild<QLabel*>("domFreshness");
    ASSERT_TRUE(state);
    const auto check = [&](const QString& full, const QString& brief, bool received) {
        SCOPED_TRACE(full.toStdString());
        ASSERT_TRUE(QMetaObject::invokeMethod(&dom, "refreshDisplay", Qt::DirectConnection));
        QCoreApplication::processEvents();
        EXPECT_TRUE(state->isVisible());
        EXPECT_TRUE(state->text() == full || state->text() == brief) << state->text().toStdString();
        EXPECT_LE(state->fontMetrics().horizontalAdvance(state->text()), state->contentsRect().width());
        EXPECT_TRUE(state->toolTip().startsWith(full + " · Book age: "));
        EXPECT_EQ(state->toolTip().count(full), 1);
        EXPECT_EQ(state->toolTip().contains("Book age: Unknown"), !received);
    };
    check("Waiting for subscription", "Wait: sub", false);
    health->subscriptionAcknowledged("BTC-USD");
    check("Waiting for book", "Wait: book", false);
    health->bookReceived("BTC-USD", QDateTime::currentMSecsSinceEpoch());
    check("Live", "Live", true);
    MarketHealth::ChartFacts chart;
    chart.symbol = "BTC-USD";
    chart.holding = true;
    health->setChartState(chart);
    check("Waiting for heatmap/history", "Wait: history", true);
    EXPECT_TRUE(state->toolTip().endsWith("\nHolding previous chart picture"));
    dom.onSymbolChanged("EQ:AAPL");
    check("Candles only · no order book", "Candles only", false);
    EXPECT_FALSE(state->toolTip().contains("Holding"));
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
            border += off.pixelColor(x, y) == QColor("#8A94A0"); // headertokens::text3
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

// Every header icon is the owner's colour SVG (the mono set is gone): rasterised in its own
// colours, and dimmed (alpha scaled, colours kept) for a disabled control.
TEST(ShellChrome, EveryHeaderIconIsTheColourSvgAndADisabledOneIsDimmed) {
    initHeaderIconResources();
    for (const char *name : {"candles", "candles-hollow", "candles-line", "heatmap", "extend", "footprint", "mp", "sessions",
                             "squares", "naked-levels"}) {
        EXPECT_EQ(headerIconPath(name), QString(":/header-icons/color/%1.svg").arg(name));
        EXPECT_FALSE(HeaderSvgIcon::rasterize(headerIconPath(name), {20, 20}).isNull()) << name;
        EXPECT_FALSE(QFile::exists(QString(":/header-icons/mono/%1.svg").arg(name))) << "no mono set: " << name;
    }
    const QImage colour = HeaderSvgIcon::rasterize(headerIconPath("candles"), {24, 24});
    EXPECT_EQ(colour.pixelColor(4, 12), QColor("#F6465D")) << "the SVG's own red";
    const QImage dim = HeaderSvgIcon::rasterize(headerIconPath("candles"), {24, 24}, headertokens::iconOffOpacity);
    const QColor dimRed = dim.pixelColor(4, 12);
    EXPECT_NEAR(dimRed.alphaF(), headertokens::iconOffOpacity, 0.01) << "dimmed";
    EXPECT_NEAR(dimRed.red(), 0xF6, 3) << "the colour kept (un-premultiplied)";
    EXPECT_NEAR(dimRed.green(), 0x46, 3);
    EXPECT_NEAR(dimRed.blue(), 0x5D, 3);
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
        EXPECT_EQ(ink(name), QColor("#E6EDF3")) << name;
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
        EXPECT_EQ(ink(name), QColor("#E6EDF3")) << name;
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
    const int checkLeft = leftEdge(toggle, QColor("#8A94A0"));
    const int iconLeft = leftEdge(command, Qt::red);
    EXPECT_LT(checkLeft, 24);
    EXPECT_EQ(checkLeft, iconLeft);
}

// A checkable entry with an icon (the Candles menu's styles, Extend): Qt draws the icon in place of
// the check box, so a checked one shows the header's "on", a 2 px onLayerMark underline under the
// icon (textOff while disabled); an unchecked one none, and no frame or fill either way. The icon
// itself is drawn whole at its size.
TEST(ShellChrome, CheckedIconEntriesUnderlineTheirIcon) {
    for (const auto &[checked, enabled] : {std::pair{false, true}, std::pair{true, true}, std::pair{true, false}}) {
        SCOPED_TRACE(::testing::Message() << "checked=" << checked << " enabled=" << enabled);
        QMenu menu;
        menu.setStyleSheet(DarkTheme().stylesheet());
        QPixmap icon(16, 16);
        icon.fill(Qt::red);
        auto *entry = menu.addAction(QIcon(icon), "Hollow");
        entry->setCheckable(true);
        entry->setChecked(checked);
        entry->setEnabled(enabled);
        entry->setIconVisibleInMenu(true);
        QIcon dimmed; // as headerMenuIcon: the disabled icon is the same red, dimmed
        dimmed.addPixmap(icon, QIcon::Normal);
        dimmed.addPixmap(icon, QIcon::Disabled);
        entry->setIcon(dimmed);
        menu.show();
        menu.setActiveAction(nullptr);
        QCoreApplication::processEvents();
        const QImage pixels = menu.grab().toImage();
        const QRect row = menu.actionGeometry(entry);
        QRect red;
        int frame = 0;
        for (int y = row.top(); y <= row.bottom(); ++y)
            for (int x = row.left(); x < row.left() + 40; ++x) {
                const QColor c = pixels.pixelColor(x, y);
                if (c == Qt::red) red = red.united(QRect(x, y, 1, 1));
                frame += c == headertokens::text3();
            }
        ASSERT_EQ(red.size(), QSize(16, 16)) << "the whole icon, unscaled";
        EXPECT_EQ(frame, 0) << "no frame";
        // The underline: the rows under the icon, as wide as the icon.
        const QColor mark = enabled ? headertokens::onLayerMark() : headertokens::textOff();
        int marked = 0, rows = 0;
        for (int y = red.bottom() + 1; y <= red.bottom() + 6; ++y) {
            int inRow = 0;
            for (int x = red.left(); x <= red.right(); ++x) inRow += pixels.pixelColor(x, y) == mark;
            marked += inRow;
            rows += inRow == 16;
        }
        EXPECT_EQ(rows, checked ? 2 : 0) << "a 2 px underline the icon's width only when checked";
        if (!checked) EXPECT_EQ(marked, 0);
        int amber = 0; // nowhere else
        for (int y = row.top(); y <= row.bottom(); ++y)
            for (int x = row.left(); x <= row.right(); ++x) amber += pixels.pixelColor(x, y) == headertokens::onLayerMark();
        EXPECT_EQ(amber, checked && enabled ? 32 : 0);
    }
}

// The C++ menu tokens are HeaderTokens.qml's (one sheet, TOKENS.md): a token changed on one
// side only fails here.
TEST(ShellChrome, HeaderMenuTokensAreTheQmlHeaderTokens) {
    QQmlEngine engine;
    QQmlComponent component(&engine);
    // The singleton as the strip reads it (qml/header/qmldir).
    component.setData("import QtQml\nimport \"qrc:/qt/qml/Sentinel/Charts/qml/header\"\nQtObject { property QtObject tokens: HeaderTokens }",
                      QUrl("qrc:/qt/qml/Sentinel/Charts/qml/header/TokensProbe.qml"));
    ASSERT_EQ(component.status(), QQmlComponent::Ready) << component.errorString().toStdString();
    std::unique_ptr<QObject> probe(component.create());
    ASSERT_TRUE(probe) << component.errorString().toStdString();
    QObject *tokens = probe->property("tokens").value<QObject *>();
    ASSERT_TRUE(tokens);
    const auto qml = [&](const char *name) { return tokens->property(name).value<QColor>(); };
    using namespace headertokens;
    EXPECT_EQ(bg2(), qml("bg2"));
    EXPECT_EQ(menuHover(), qml("menuHover"));
    EXPECT_EQ(press(), qml("press"));
    EXPECT_EQ(popupLine(), qml("popupLine"));
    EXPECT_EQ(line(), qml("line"));
    EXPECT_EQ(text(), qml("text"));
    EXPECT_EQ(text2(), qml("text2"));
    EXPECT_EQ(text3(), qml("text3"));
    EXPECT_EQ(textOff(), qml("textOff"));
    EXPECT_EQ(onLayerMark(), qml("onLayerMark"));
    EXPECT_EQ(markOff(), qml("markOff"));
    EXPECT_EQ(accent(), qml("accent"));
    EXPECT_EQ(warn(), qml("warn"));
    EXPECT_EQ(popupRadius, tokens->property("popupRadius").toInt());
    EXPECT_EQ(radius, tokens->property("radius").toInt());
    EXPECT_EQ(menuIconPx, tokens->property("iconPx").toInt());
    EXPECT_DOUBLE_EQ(iconOffOpacity, tokens->property("iconOffOpacity").toDouble());
}

// Every QMenu draws the header's off-black pop-up through the shell theme's one stylesheet:
// bg2 fill, the current row in menuHover, entries in text, disabled ones in text3, separators
// in line. Only the look: the menu is a plain QMenu (keys and focus are Qt's).
TEST(ShellChrome, MenusDrawTheHeaderPopupLook) {
    EXPECT_TRUE(DarkTheme().stylesheet().contains(headerMenuStyleSheet())) << "part of the shell theme";
    QMenu menu;
    menu.setStyleSheet(DarkTheme().stylesheet());
    auto *first = menu.addAction("MMMMMMMM");
    menu.addSeparator();
    auto *current = menu.addAction("Current");
    auto *off = menu.addAction("WWWWWWWW");
    off->setEnabled(false);
    menu.show();
    menu.setActiveAction(current);
    QCoreApplication::processEvents();
    const QImage pixels = menu.grab().toImage();
    const auto count = [&](QAction *action, const QColor &color) {
        const QRect row = menu.actionGeometry(action);
        int n = 0;
        for (int y = row.top(); y <= row.bottom(); ++y)
            for (int x = row.left(); x <= row.right(); ++x) n += pixels.pixelColor(x, y) == color;
        return n;
    };
    const QRect firstRow = menu.actionGeometry(first);
    EXPECT_EQ(pixels.pixelColor(firstRow.right() - 2, firstRow.center().y()), headertokens::bg2()) << "the pop-up fill";
    const QRect currentRow = menu.actionGeometry(current);
    EXPECT_EQ(pixels.pixelColor(currentRow.right() - 6, currentRow.center().y()), headertokens::menuHover()) << "the current row";
    EXPECT_GT(count(first, headertokens::text()), 10) << "entry text";
    EXPECT_GT(count(off, headertokens::text3()), 10) << "a disabled entry";
    int separator = 0;
    for (int y = firstRow.bottom() + 1; y < currentRow.top(); ++y)
        separator += pixels.pixelColor(firstRow.center().x(), y) == headertokens::line();
    EXPECT_EQ(separator, 1) << "a 1 px line separator";
}

// A layer menu's icons: the colour SVG in its own colours, dimmed to iconOffOpacity while
// disabled, drawn at device pixels for 1x and 2x. An icon whose SVG is not there is null, so
// Tick and Palette have one exactly when the owner's SVG has been added.
TEST(ShellChrome, MenuIconsAreTheColourSvg) {
    const QIcon icon = headerMenuIcon("candles-hollow");
    ASSERT_FALSE(icon.isNull());
    for (const qreal dpr : {1.0, 2.0}) {
        SCOPED_TRACE(dpr);
        const QSize px(int(16 * dpr), int(16 * dpr));
        const QPixmap normal = icon.pixmap(QSize(16, 16), dpr, QIcon::Normal);
        EXPECT_EQ(normal.size(), px) << "a device-pixel raster";
        const QImage want = HeaderSvgIcon::rasterize(headerIconPath("candles-hollow"), px);
        EXPECT_EQ(normal.toImage().convertToFormat(want.format()), want) << "the colour SVG itself";
        const QImage dim = HeaderSvgIcon::rasterize(headerIconPath("candles-hollow"), px, headertokens::iconOffOpacity);
        EXPECT_EQ(icon.pixmap(QSize(16, 16), dpr, QIcon::Disabled).toImage().convertToFormat(dim.format()), dim)
            << "disabled: the same colours, dimmed";
    }
    EXPECT_TRUE(headerMenuIcon("no-such-icon").isNull()) << "no SVG, no icon";
    for (const char *drop : {"tick", "palette"}) // the owner's to draw: an icon once the SVG is there
        EXPECT_EQ(headerMenuIcon(drop).isNull(), !QFile::exists(headerIconPath(drop))) << drop;
}

// One choice of several is a round dot, an independent switch a square check: the corner of the
// box is drawn only by the square one.
TEST(ShellChrome, RadioChoicesAreRoundAndSwitchesSquare) {
    QMenu menu;
    menu.setStyleSheet(DarkTheme().stylesheet());
    QAction *toggle = menu.addAction("Switch");
    QAction *chosen = menu.addAction("Chosen");
    QAction *other = menu.addAction("Other");
    QActionGroup group(&menu);
    for (auto *action : {toggle, chosen, other}) action->setCheckable(true);
    group.addAction(chosen);
    group.addAction(other);
    toggle->setChecked(true);
    chosen->setChecked(true);
    menu.show();
    menu.setActiveAction(nullptr);
    QCoreApplication::processEvents();
    const QImage pixels = menu.grab().toImage();
    QRect box; // the switch's outline, checked: text
    const QRect first = menu.actionGeometry(toggle);
    for (int y = first.top(); y <= first.bottom(); ++y)
        for (int x = first.left(); x < first.left() + 26; ++x)
            if (pixels.pixelColor(x, y) == headertokens::text()) box = box.united(QRect(x, y, 1, 1));
    ASSERT_EQ(box.size(), QSize(14, 14));
    const auto at = [&](QAction *action, QPoint offset) {
        return pixels.pixelColor(box.topLeft() + QPoint(0, menu.actionGeometry(action).top() - first.top()) + offset);
    };
    const QPoint nearCorner(2, 0), centre(7, 7);
    EXPECT_GT(at(toggle, nearCorner).lightness(), 150) << "a square's edge reaches its corner";
    for (auto *action : {chosen, other}) EXPECT_LT(at(action, nearCorner).lightness(), 60) << "a circle's does not";
    EXPECT_EQ(at(chosen, centre), headertokens::text()) << "the dot";
    EXPECT_EQ(at(other, centre), headertokens::bg2()) << "empty";
}

// A header menu's rows show their current value: right-aligned beside the arrows, in text2,
// drawn once. The current row has the accent ring once a key moves it, until the pointer moves;
// a held button fills it in press.
TEST(ShellChrome, HeaderMenuShowsValuesFocusAndPress) {
    HeaderMenu menu;
    menu.setStyleSheet(DarkTheme().stylesheet());
    auto *longest = menu.addMenu("Minimum trade value");
    auto *width = menu.addMenu("Ladder width");
    auto *command = menu.addAction("Command");
    longest->addAction("All");
    width->addAction("64");
    setHeaderMenuValue(longest->menuAction(), "MMMMMMMM");
    setHeaderMenuValue(width->menuAction(), "MM");
    EXPECT_EQ(headerMenuLabel(width->menuAction()), "Ladder width");
    EXPECT_EQ(headerMenuValue(width->menuAction()), "MM");
    menu.popup(QPoint(20, 20));
    ASSERT_TRUE(QTest::qWaitForWindowExposed(&menu));
    menu.setActiveAction(nullptr);
    const auto grab = [&] { return menu.grab().toImage(); };
    const auto extent = [&](const QImage &pixels, QAction *action, const QColor &color) {
        const QRect row = menu.actionGeometry(action);
        QRect found;
        for (int y = row.top(); y <= row.bottom(); ++y)
            for (int x = row.left(); x <= row.right() - headertokens::menuTextRight; ++x)
                if (pixels.pixelColor(x, y) == color) found = found.united(QRect(x, y, 1, 1));
        return found;
    };
    const QImage still = grab();
    const QRect wide = extent(still, longest->menuAction(), headertokens::text2());
    const QRect narrow = extent(still, width->menuAction(), headertokens::text2());
    ASSERT_FALSE(wide.isEmpty() || narrow.isEmpty());
    EXPECT_EQ(wide.right(), narrow.right()) << "one right edge";
    EXPECT_GT(narrow.left(), wide.left());
    const QRect name = extent(still, longest->menuAction(), headertokens::text());
    EXPECT_GE(wide.left() - name.right(), 14) << "the longest name and value stay apart";
    EXPECT_LT(extent(still, width->menuAction(), headertokens::text()).right(), wide.left())
        << "the style does not draw the value too, at the left of its column in the name's ink";

    const auto ring = [&](const QImage &pixels, QAction *action) {
        const QRect row = menu.actionGeometry(action);
        int n = 0;
        for (int x = row.left() + 8; x < row.right() - 8; ++x) n += pixels.pixelColor(x, row.top()) == headertokens::accent();
        return n > row.width() / 2;
    };
    menu.setActiveAction(longest->menuAction());
    EXPECT_FALSE(ring(grab(), longest->menuAction())) << "no key yet";
    QTest::keyClick(&menu, Qt::Key_Down);
    ASSERT_EQ(menu.activeAction(), width->menuAction());
    EXPECT_TRUE(ring(grab(), width->menuAction()));
    QTest::mouseMove(&menu, menu.actionGeometry(command).center());
    ASSERT_EQ(menu.activeAction(), command);
    EXPECT_FALSE(ring(grab(), command));
    const auto fill = [&] {
        const QRect row = menu.actionGeometry(command);
        return grab().pixelColor(row.right() - 6, row.center().y());
    };
    EXPECT_EQ(fill(), headertokens::menuHover());
    QTest::mousePress(&menu, Qt::LeftButton, {}, menu.actionGeometry(command).center());
    EXPECT_EQ(fill(), headertokens::press());
    QTest::mouseRelease(&menu, Qt::LeftButton, {}, menu.actionGeometry(command).center());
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
    registerSentinelChartsTypes();
    QTemporaryDir settings;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
