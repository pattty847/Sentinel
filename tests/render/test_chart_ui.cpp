// Labels and the liquidity range on the GPU main chart, plus the chart
// UI follow-ups (owner request 2026-10-02): the toolbar adapts to the chart's
// layers, the chart settings menu and dialog Chart tab round-trip their settings.
//
// GPU cases run a UnifiedGridRenderer over the synthetic HMC2 recording (as
// test_ugr_gpu) on the selected QRhi backend and skip with the reason when it
// cannot create one: a skipped case is no result. Toolbar/menu cases need no GPU.
// Every QSettings is a temporary INI file (never the owner's).
#include <QScopeGuard>
#include "../support/TestPaths.hpp"
#include "UnifiedGridRenderer.h"
#include "config/TooltipHelp.hpp"
#include "marketdata/model/TradeData.h"
#include "datasources/RemoteGridDataSource.hpp"
#include "chart/feeds/BookLadderFeed.hpp"
#include "SentinelLogging.hpp"
#include "models/PriceAxisModel.hpp"
#include "models/TimeAxisModel.hpp"
#include "lab/LabData.hpp"
#include "lab/OffscreenQuick.hpp"
#include "lab/RhiBackend.hpp"
#include "mainwindow/HeatmapChartControls.hpp"
#include "mainwindow/ChartAgentPort.hpp"
#include "mainwindow/AgentApiCodec.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "render/heatmap/HeatmapSettingsModel.hpp"
#include "render/PaperTradeOverlayModel.hpp"
#include "render/CandlestickBatched.hpp"
#include "widgets/HeatmapSettingsDialog.hpp"
#include "widgets/TopToolbar.hpp"
#include "widgets/ChartDock.hpp"
#include "themes/ThemeManager.hpp"
#include "themes/WidgetToolTips.hpp"
#include "themes/FontManager.hpp"
#include "themes/ThemePalette.hpp"
#include "SyntheticHmc2Fixture.hpp"
#include <QAction>
#include <QApplication>
#include <QMainWindow>
#include <QCheckBox>
#include <QComboBox>
#include <QStandardItemModel>
#include <QDoubleSpinBox>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QLabel>
#include <QLineEdit>
#include <QQmlProperty>
#include <QVBoxLayout>
#include <QToolButton>
#include <QPainter>
#include <QElapsedTimer>
#include <QMenu>
#include <QHelpEvent>
#include <QTextDocument>
#include <QToolTip>
#include <QQuickWindow>
#include <QQuickView>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QKeyEvent>
#include <QSettings>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QTimer>
#include <QSpinBox>
#include <QGroupBox>
#include <QShortcut>
#include <QSignalSpy>
#include <QPushButton>
#include <QStyleOptionSlider>
#include <QWidgetAction>
#include <QPointer>
#include <QRegularExpression>
#include <gtest/gtest.h>
#include <iostream>
#include <algorithm>
#include <functional>
#include <cmath>
#include <optional>

void qml_register_types_Sentinel_Charts();

namespace {
using namespace synthetic_hmc2;
using heatmap::HeatmapSettingsModel;
using heatmap::HeatmapSettingsStore;
using Mode = TopToolbar::ModeState;
using Shown = TopToolbar::ControlVisibility;

struct TempStore {
    QTemporaryDir dir;
    QString path = dir.filePath("settings.ini");
    QSettings settings{path, QSettings::IniFormat};
    HeatmapSettingsStore store{settings};
    ClientHeatmapConfig config;
    heatmap::HeatmapChartSettings reload() {
        settings.sync();
        QSettings again(path, QSettings::IniFormat);
        return HeatmapSettingsStore(again).load("main", config);
    }
    std::optional<HeatmapSettingsStore::SensitivityRange> reloadSensitivity(const std::string &symbol) {
        settings.sync();
        QSettings again(path, QSettings::IniFormat);
        return HeatmapSettingsStore(again).loadSensitivity(symbol);
    }
};

QAction *menuAction(QMenu *menu, const QString &name, int nth = 0) {
    int seen = 0;
    std::function<QAction *(QMenu *)> find = [&](QMenu *parent) -> QAction * {
        for (QAction *action : parent->actions()) {
            if (action->objectName() == name && seen++ == nth) return action;
            if (action->menu()) if (auto *match = find(action->menu())) return match;
        }
        return nullptr;
    };
    if (auto *action = find(menu)) return action;
    ADD_FAILURE() << "no menu action " << name.toStdString() << " #" << nth;
    return nullptr;
}

// Exercise the real button, including Qt's InstantPopup event loop. The timer
// inspects the open popup and always closes it before mouseClick returns.
void useOverflow(TopToolbar &toolbar, const std::function<void(QMenu *)> &inspect) {
    ASSERT_TRUE(toolbar.controlsButton()->isVisible()) << "width=" << toolbar.width() << " minimum=" << toolbar.minimumWidth() << " hint=" << toolbar.sizeHint().width();
    toolbar.window()->raise();
    toolbar.window()->activateWindow();
    ASSERT_TRUE(QTest::qWaitForWindowActive(toolbar.window(), 2000));
    bool entered = false;
    QTimer inspectTimer;
    inspectTimer.setSingleShot(true);
    QObject::connect(&inspectTimer, &QTimer::timeout, &toolbar, [&] {
        entered = true;
        auto *menu = toolbar.controlsButton()->menu();
        EXPECT_TRUE(menu->isVisible());
        if (menu->isVisible()) inspect(menu);
        for (auto *child : menu->findChildren<QMenu *>()) child->hide();
        menu->hide();
    });
    inspectTimer.start(30);
    QTest::mouseClick(toolbar.controlsButton(), Qt::LeftButton);
    if (!entered) QTest::qWait(50);
    EXPECT_TRUE(entered);
}

void useGear(TopToolbar &toolbar, const std::function<void(QMenu *)> &inspect) {
    bool entered = false;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &toolbar, [&] {
        entered = true;
        auto *menu = toolbar.chartMenu();
        EXPECT_TRUE(menu->isVisible());
        if (menu->isVisible()) inspect(menu);
        for (auto *child : menu->findChildren<QMenu *>()) child->hide();
        menu->hide();
    });
    timer.start(30);
    QTest::mouseClick(toolbar.chartMenuButton(), Qt::LeftButton);
    if (!entered) QTest::qWait(50);
    EXPECT_TRUE(entered);
}

// Use the separate complete menu for keyboard-only settings coverage.
void useCompleteMenu(TopToolbar &toolbar, const std::function<void(QMenu *)> &inspect) {
    toolbar.showControlsMenu();
    QCoreApplication::processEvents();
    ASSERT_TRUE(toolbar.controlsMenu()->isVisible());
    inspect(toolbar.controlsMenu());
    toolbar.controlsMenu()->hide();
}

QStringList menuEntries(QMenu *menu) {
    QStringList entries;
    for (auto *action : menu->actions())
        if (action->isVisible()) entries << (action->isSeparator() ? QStringLiteral("|") : action->text());
    return entries;
}

int widthForOneHiddenControl(TopToolbar &toolbar) {
    toolbar.resize(1920, 44);
    toolbar.show();
    QTest::qWait(20);
    const int full = toolbar.sizeHint().width();
    for (int width = full; width > full - 150; --width) {
        toolbar.resize(width, 44);
        QCoreApplication::processEvents();
        if (toolbar.controlsButton()->isVisible() && menuEntries(toolbar.controlsButton()->menu()).size() == 1)
            return width;
    }
    return -1;
}

void clickSubmenuEntry(QMenu *root, QMenu *submenu, QAction *entry) {
    ASSERT_TRUE(submenu);
    ASSERT_TRUE(entry);
    ASSERT_TRUE(submenu->menuAction()->isEnabled());
    root->setActiveAction(submenu->menuAction());
    QTest::keyClick(root, Qt::Key_Right);
    QCoreApplication::processEvents();
    ASSERT_TRUE(submenu->isVisible());
    submenu->setActiveAction(entry);
    QTest::keyClick(submenu, Qt::Key_Return);
}

// Deliver keys to the focused widget, rather than directly to an unfocused
// QMenu: this catches the embedded QWindow popup focus failure.
void exerciseMenuKeyboard(QMenu *root) {
    ASSERT_TRUE(root->isEnabled()) << "popup availability must not depend on the overflow button";
    ASSERT_TRUE(QTest::qWaitFor([&] { return root->hasFocus(); }, 1000));
    auto press = [](Qt::Key key) {
        auto *target = QApplication::focusWidget();
        ASSERT_TRUE(target);
        QTest::keyClick(target, key);
        QTest::qWait(10);
    };
    auto *first = root->activeAction();
    ASSERT_TRUE(first);
    press(Qt::Key_Down);
    EXPECT_NE(root->activeAction(), first);
    press(Qt::Key_Up);
    EXPECT_EQ(root->activeAction(), first);
    press(Qt::Key_S);
    EXPECT_NE(root->activeAction(), first);
    press(Qt::Key_W);
    EXPECT_EQ(root->activeAction(), first);
    auto *submenu = root->findChild<QMenu *>("controlsTimeframes");
    ASSERT_TRUE(submenu);
    root->setActiveAction(submenu->menuAction());
    press(Qt::Key_Right);
    ASSERT_TRUE(QTest::qWaitFor([&] { return submenu->isVisible() && submenu->hasFocus(); }, 1000));
    auto *subFirst = submenu->activeAction();
    ASSERT_TRUE(subFirst);
    press(Qt::Key_S);
    EXPECT_NE(submenu->activeAction(), subFirst);
    press(Qt::Key_W);
    EXPECT_EQ(submenu->activeAction(), subFirst);
    press(Qt::Key_A);
    EXPECT_FALSE(submenu->isVisible());
    ASSERT_TRUE(QTest::qWaitFor([&] { return root->hasFocus(); }, 1000));
    press(Qt::Key_D);
    ASSERT_TRUE(QTest::qWaitFor([&] { return submenu->isVisible() && submenu->hasFocus(); }, 1000));
    press(Qt::Key_Escape);
    EXPECT_FALSE(submenu->isVisible());
    ASSERT_TRUE(QTest::qWaitFor([&] { return root->hasFocus(); }, 1000));
    press(Qt::Key_Right);
    ASSERT_TRUE(QTest::qWaitFor([&] { return submenu->isVisible() && submenu->hasFocus(); }, 1000));
    auto *chosen = submenu->activeAction();
    ASSERT_TRUE(chosen);
    QSignalSpy triggered(chosen, &QAction::triggered);
    press(Qt::Key_Return);
    EXPECT_EQ(triggered.size(), 1);
    EXPECT_FALSE(root->isVisible());
}

// ------------------------------------------------------------ toolbar modes
// The rules live in one place (TopToolbar::controlVisibility).
TEST(ChartToolbar, CheckedLayerHasVisibleStateAndCombosHaveArrows) {
    TopToolbar toolbar;
    toolbar.resize(1600, 40);
    toolbar.show();
    QCoreApplication::processEvents();
    auto* heatmap = toolbar.findChild<QToolButton*>("chartHeatmapButton");
    ASSERT_NE(heatmap, nullptr);
    heatmap->setChecked(false);
    const QImage off = heatmap->grab().toImage();
    heatmap->setChecked(true);
    const QImage on = heatmap->grab().toImage();
    EXPECT_NE(off.pixelColor(2, heatmap->height() / 2),
              on.pixelColor(2, heatmap->height() / 2));
    EXPECT_TRUE(qApp->styleSheet().contains("QToolBar QToolButton:checked:hover"));
    EXPECT_TRUE(qApp->styleSheet().contains("QComboBox::down-arrow"));
    EXPECT_TRUE(qApp->styleSheet().contains(":/svg/chevron_down.svg"));
}

TEST(ChartToolbar, ControlVisibilityRulesPerMode) {
    struct Case {
        const char *what;
        Mode mode;
        Shown shown;
    };
    // All chart modes share one renderer.
    const std::vector<Case> cases{
        {"heatmap + candles", {true, false, false, false, true},
         {true, false, false, true, true, false, false, false}},
        {"tpo", {false, false, true, false, true}, {true, false, false, false, true, true, true, false}},
        {"volume profile", {false, false, false, true, false},
         {true, false, false, false, true, true, false, false}},
        {"footprint only", {false, true, false, false, false},
         {true, false, false, false, true, false, false, false}},
        {"heatmap + footprint, no candles", {true, true, false, false, false},
         {true, false, false, true, true, false, false, false}},
    };
    TopToolbar toolbar;
    toolbar.setTickSelectorState({true, {}, false, 10, 0, {10, 20}, 100, {}});
    for (const auto &c : cases) {
        SCOPED_TRACE(c.what);
        EXPECT_EQ(TopToolbar::controlVisibility(c.mode), c.shown);
        toolbar.setModeState(c.mode);
        // Fixed slots (TB-3): tick and candle style stay, disabled with a reason while their layer is off.
        // The tick matters to the heatmap and to the footprint, which bins on it.
        const bool tickOn = c.mode.heatmap || c.mode.footprint;
        EXPECT_EQ(toolbar.tickModeCombo()->isEnabled(), tickOn);
        EXPECT_EQ(toolbar.tickPresetCombo()->isEnabled(), tickOn);
        EXPECT_EQ(toolbar.chartTypeCombo()->isEnabled(), c.mode.candles);
        if (!tickOn) EXPECT_TRUE(toolbar.tickModeCombo()->toolTip().contains("Enable the heatmap or footprint layer"));
        if (!c.mode.candles) EXPECT_TRUE(toolbar.chartTypeCombo()->toolTip().contains("Enable candles"));
        EXPECT_EQ(toolbar.shownControls(), c.shown) << "the toolbar applies the rules";
        EXPECT_EQ(toolbar.tpoSessionCombo()->isVisibleTo(&toolbar), c.shown.tpoSession);
        EXPECT_EQ(toolbar.rangeSlider()->isVisibleTo(&toolbar), c.shown.rangeSlider);
        EXPECT_EQ(toolbar.tickModeCombo()->isVisibleTo(&toolbar), c.shown.tickSelector);
        EXPECT_EQ(toolbar.labelsButton()->isVisibleTo(&toolbar), c.shown.labelsToggle);
        EXPECT_EQ(toolbar.liquidityModeCombo()->isVisibleTo(&toolbar), c.shown.liquidity);
        EXPECT_EQ(toolbar.candlesChecked(), c.mode.candles);
    }
}

TEST(ChartToolbar, NarrowChartRetainsPrimaryEntryPoints) {
    TopToolbar toolbar;
    toolbar.resize(420, 42);
    toolbar.show();
    QCoreApplication::processEvents();
    ASSERT_TRUE(toolbar.controlsButton()->isVisible());
    ASSERT_TRUE(toolbar.chartMenuButton()->isVisible());
    EXPECT_LT(toolbar.controlsButton()->geometry().right(), toolbar.width());
    EXPECT_LT(toolbar.chartMenuButton()->geometry().right(), toolbar.width());
}

// TB-5: every mode is an icon, and one glyph means one thing across the toolbar
// and its gear menu (the magnifier is only "Show symbol chart").
TEST(ChartToolbar, ModesAreIconsAndEachGlyphHasOneMeaning) {
    TopToolbar toolbar;
    toolbar.resize(1920, 44);
    toolbar.show();
    QTest::qWait(20);
    for (const char *name : {"chartHeatmapButton", "chartFootprintButton", "chartTpoButton", "chartVolumeProfileButton"}) {
        auto *button = toolbar.findChild<QToolButton *>(name);
        ASSERT_TRUE(button) << name;
        EXPECT_FALSE(button->icon().isNull()) << name;
        EXPECT_EQ(button->toolButtonStyle(), Qt::ToolButtonIconOnly) << name;
        EXPECT_TRUE(button->text().isEmpty()) << name;
    }
    EXPECT_EQ(toolbar.findChild<QToolButton *>("chartVolumeProfileButton")->toolTip(), "Volume profile");
    struct Glyph {
        QObject *command; // a toolbar button and its menu entry share one command
        QString name;
        QImage image;
    };
    QList<Glyph> glyphs;
    for (auto *button : toolbar.findChildren<QToolButton *>()) {
        if (!button->isVisible() || button->icon().isNull()) continue;
        QObject *command = button->defaultAction() ? static_cast<QObject *>(button->defaultAction()) : button;
        glyphs.append({command, button->toolTip(), button->icon().pixmap(QSize(18, 18)).toImage()});
    }
    emit toolbar.chartMenu()->aboutToShow();
    emit toolbar.controlsMenu()->aboutToShow();
    for (auto *menu : {toolbar.chartMenu(), toolbar.controlsMenu()})
        for (auto *action : menu->actions())
            if (action->isVisible() && !action->icon().isNull())
                glyphs.append({action, action->text(), action->icon().pixmap(QSize(18, 18)).toImage()});
    ASSERT_GE(glyphs.size(), 7);
    for (int i = 0; i < glyphs.size(); ++i)
        for (int j = i + 1; j < glyphs.size(); ++j) {
            if (glyphs[i].command == glyphs[j].command) continue;
            EXPECT_NE(glyphs[i].image, glyphs[j].image)
                << glyphs[i].name.toStdString() << " and " << glyphs[j].name.toStdString() << " share a glyph";
        }
}

// B-8: a feature that does not exist has no toolbar, overflow or menu entry.
TEST(ChartToolbar, IndicatorsStayHiddenUntilTheFeatureExists) {
    TopToolbar toolbar;
    toolbar.setModeState({true, true, true, true, true});
    toolbar.show();
    auto named = [](const QList<QAction *> &actions) {
        return std::any_of(actions.begin(), actions.end(), [](QAction *action) {
            return action->text() == "Indicators" || action->objectName().startsWith("chartIndicators");
        });
    };
    EXPECT_FALSE(named(toolbar.findChildren<QAction *>()));
    for (auto *button : toolbar.findChildren<QToolButton *>()) {
        EXPECT_FALSE(button->objectName().startsWith("chartIndicators"));
        EXPECT_FALSE(button->toolTip().contains("Indicators"));
    }
    emit toolbar.controlsMenu()->aboutToShow();
    EXPECT_FALSE(named(toolbar.controlsMenu()->actions()));
    toolbar.resize(220, 44);
    QTest::qWait(20);
    useOverflow(toolbar, [&](QMenu *menu) { EXPECT_FALSE(named(menu->actions())); });
}

// TB-7: the gear paints exactly its icon; no menu indicator is drawn into it.
TEST(ChartToolbar, GearPaintsACleanGearWithoutAMenuIndicator) {
    TopToolbar toolbar;
    toolbar.resize(1600, 44);
    toolbar.show();
    QTest::qWait(20);
    auto *gear = toolbar.chartMenuButton();
    ASSERT_TRUE(gear->isVisible());
    ASSERT_TRUE(gear->menu());
    const QImage withMenu = gear->grab().toImage();
    QMenu *menu = gear->menu();
    gear->setMenu(nullptr); // the same button and icon without a menu: nothing but the gear
    const QImage plain = gear->grab().toImage();
    gear->setMenu(menu);
    ASSERT_FALSE(plain.isNull());
    EXPECT_EQ(withMenu, plain);
}

// TB-4 / B-2: the liquidity range reads "<0.0001 – 9.41 BTC", never in scientific
// notation, in the label, its tooltip, the slider tooltip and the menu entry.
TEST(ChartToolbar, LiquidityRangeTextHasNoExponentAndAFloor) {
    const std::vector<std::pair<double, QString>> amounts{
        {6.7e-08, "<0.0001"}, {0.0001, "0.0001"}, {0.000235, "0.000235"}, {0.0642, "0.0642"},
        {0.2, "0.2"}, {9.41, "9.41"}, {20, "20"}, {999.4, "999"}, {12345.6, "12,346"}};
    for (const auto &[value, text] : amounts) EXPECT_EQ(LiquidityRangeSlider::amountText(value), text) << value;
    TopToolbar toolbar;
    toolbar.setLiquidityRange(1e-9, 12, 6.7e-08, 9.41);
    EXPECT_EQ(toolbar.rangeLabel()->text(), QStringLiteral("<0.0001 \u2013 9.41 BTC"));
    emit toolbar.controlsMenu()->aboutToShow();
    const QStringList surfaces{toolbar.rangeLabel()->toolTip(), toolbar.rangeSlider()->toolTip(),
                               menuAction(toolbar.controlsMenu(), "controlsLiquidityRange")->text()};
    for (const QString &text : surfaces) {
        SCOPED_TRACE(text.toStdString());
        EXPECT_FALSE(text.contains(QRegularExpression("\\de[-+]\\d")));
        EXPECT_TRUE(text.contains("<0.0001"));
    }
}

// TB-4: the slider's track and handles use the shared theme tokens.
TEST(ChartToolbar, LiquiditySliderPaintsThemeColours) {
    LiquidityRangeSlider slider;
    slider.resize(170, 22);
    slider.setDomain(0.01, 100);
    slider.setValues(0.1, 10);
    QImage image(slider.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    slider.render(&image);
    const int cy = slider.height() / 2;
    const int low = int(std::lround(slider.xOf(0.1))), high = int(std::lround(slider.xOf(10)));
    EXPECT_EQ(image.pixelColor((int(slider.xOf(0.01)) + low - 6) / 2, cy), theme::textOff()) << "below the low handle";
    EXPECT_EQ(image.pixelColor((high + 6 + slider.width() - 7) / 2, cy), theme::accent()) << "above the high handle";
    EXPECT_EQ(image.pixelColor(low, cy), theme::text3()) << "an idle handle";
    EXPECT_EQ(image.pixelColor(high, cy), theme::text3()) << "an idle handle";
    TopToolbar toolbar;
    toolbar.rangeLabel()->ensurePolished();
    EXPECT_EQ(toolbar.rangeLabel()->palette().color(toolbar.rangeLabel()->foregroundRole()), theme::text3());
}

// TB-6: a combo whose value does not explain itself carries a dim micro-size
// caption, bound to it (buddy, closer than toolbar spacing, hidden with it).
TEST(ChartToolbar, CaptionsAreDimMicroLabelsBoundToTheirEditors) {
    TopToolbar toolbar;
    toolbar.setModeState({true, false, true, false, true});
    toolbar.resize(3200, 44);
    toolbar.show();
    QTest::qWait(20);
    const std::vector<std::pair<const char *, QWidget *>> captions{
        {"chartTickLabel", toolbar.tickModeCombo()}, {"chartTpoSessionLabel", toolbar.tpoSessionCombo()},
        {"chartTpoLayoutLabel", toolbar.tpoLayoutCombo()}, {"chartLiquidityLabel", toolbar.rangeSlider()}};
    for (const auto &[name, editor] : captions) {
        SCOPED_TRACE(name);
        auto *label = toolbar.findChild<QLabel *>(name);
        ASSERT_TRUE(label);
        EXPECT_TRUE(label->isVisible());
        EXPECT_EQ(label->buddy(), editor);
        EXPECT_EQ(label->font().pixelSize(), 10);
        EXPECT_EQ(label->palette().color(label->foregroundRole()), theme::text3());
        const int gap = editor->mapTo(&toolbar, QPoint(0, 0)).x() - label->mapTo(&toolbar, QPoint(label->width(), 0)).x();
        EXPECT_GE(gap, 0);
        EXPECT_LE(gap, 4);
    }
    QList<QWidget *> buddies;
    for (auto *label : toolbar.findChildren<QLabel *>()) if (label->buddy()) buddies << label->buddy();
    EXPECT_FALSE(buddies.contains(toolbar.findChild<QComboBox *>("chartTimeframeCombo"))) << "1m explains itself";
    EXPECT_FALSE(buddies.contains(toolbar.chartTypeCombo())) << "Candle explains itself";
    toolbar.setModeState({true, false, false, false, true});
    QTest::qWait(20);
    EXPECT_FALSE(toolbar.findChild<QLabel *>("chartTpoSessionLabel")->isVisible());
    EXPECT_FALSE(toolbar.findChild<QLabel *>("chartTpoLayoutLabel")->isVisible());
}

// The symbol field may clip a long symbol; its tooltip names it in full.
TEST(ChartToolbar, SymbolFieldTooltipNamesTheFullSymbol) {
    TopToolbar toolbar;
    EXPECT_EQ(toolbar.symbolSearch()->toolTip(), "BTC-USD");
    toolbar.symbolSearch()->setText("FARTCOIN-USD");
    EXPECT_EQ(toolbar.symbolSearch()->toolTip(), "FARTCOIN-USD");
    toolbar.symbolSearch()->clear();
    EXPECT_EQ(toolbar.symbolSearch()->toolTip(), toolbar.symbolSearch()->placeholderText());
}

// Tick values read in fixed notation, never with an exponent.
TEST(ChartToolbar, TickTextHasNoExponent) {
    EXPECT_EQ(TopToolbar::tickText(1, 1e8), "$0.00000001");
    EXPECT_EQ(TopToolbar::tickText(1, 1e5), "$0.00001");
    EXPECT_EQ(TopToolbar::tickText(1, 100), "$0.01");
    EXPECT_EQ(TopToolbar::tickText(15, 100), "$0.15");
    EXPECT_EQ(TopToolbar::tickText(500, 100), "$5");
    EXPECT_EQ(TopToolbar::tickText(10000, 100), "$100");
    EXPECT_EQ(TopToolbar::tickText(250000, 100), "$2,500");
    // Thousands separators apply to fractional values too, whatever the system locale.
    const QLocale previous;
    QLocale::setDefault(QLocale(QLocale::German, QLocale::Germany));
    EXPECT_EQ(TopToolbar::fixedText(123456.789), "123,456.789");
    EXPECT_EQ(TopToolbar::fixedText(1234.5), "1,234.5");
    EXPECT_EQ(TopToolbar::fixedText(1e6), "1,000,000");
    EXPECT_EQ(TopToolbar::tickText(12345678, 100), "$123,456.78");
    QLocale::setDefault(previous);
    for (const int64_t units : {1, 3, 7, 25})
        for (const double scale : {1e8, 1e10, 1e12})
            EXPECT_FALSE(TopToolbar::tickText(units, scale).contains('e')) << units << "/" << scale;
}

TEST(ChartToolbar, WideChartNamesTickAndSeparatesAppearance) {
    TopToolbar toolbar;
    toolbar.resize(1920, 42);
    toolbar.show();
    QCoreApplication::processEvents();
    auto *tick = toolbar.findChild<QLabel *>("chartTickLabel");
    ASSERT_TRUE(tick);
    EXPECT_TRUE(tick->isVisible());
    EXPECT_EQ(tick->text(), "Tick");
    EXPECT_FALSE(toolbar.findChild<QComboBox *>("colorPresetCombo")->isVisible());
    EXPECT_FALSE(toolbar.liquidityModeCombo()->isVisible());
    EXPECT_FALSE(toolbar.labelsButton()->isVisible());
    auto *fullscreen = toolbar.findChild<QAction *>("chartFullscreenAction");
    ASSERT_TRUE(fullscreen);
    EXPECT_TRUE(toolbar.controlsMenu()->actions().contains(fullscreen));
    toolbar.setFullscreen(true);
    EXPECT_TRUE(fullscreen->isChecked());
    EXPECT_TRUE(fullscreen->toolTip().contains("Exit"));
    toolbar.setFullscreen(false);
    EXPECT_FALSE(fullscreen->isChecked());
}

TEST(ChartToolbar, ControlsMenuReachesLayersTimeframeTickAndSearch) {
    TopToolbar toolbar;
    QSignalSpy heatmap(&toolbar, &TopToolbar::heatmapToggled);
    QSignalSpy timeframe(&toolbar, &TopToolbar::timeframeSelected);
    QSignalSpy tick(&toolbar, &TopToolbar::tickModeRequested);
    QSignalSpy search(&toolbar, &TopToolbar::quickSearchRequested);
    auto *menu = toolbar.controlsMenu();
    ASSERT_TRUE(menu);
    menuAction(menu, "controlsHeatmap")->trigger();
    ASSERT_EQ(heatmap.size(), 1);
    EXPECT_FALSE(heatmap.at(0).at(0).toBool());
    emit menu->aboutToShow();
    EXPECT_FALSE(menuAction(menu, "controlsHeatmap")->isChecked());
    auto *timeframes = menu->findChild<QMenu *>("controlsTimeframes");
    ASSERT_TRUE(timeframes);
    timeframes->actions().at(3)->trigger();
    ASSERT_EQ(timeframe.size(), 1);
    EXPECT_EQ(timeframe.at(0).at(0).toLongLong(), 300000);
    TopToolbar::TickSelectorState state;
    state.enabled = true;
    state.offeredUnits = {10, 20};
    state.drawnUnits = 10;
    toolbar.setTickSelectorState(state);
    emit menu->aboutToShow();
    menuAction(menu, "controlsTickManual")->trigger();
    ASSERT_EQ(tick.size(), 1);
    EXPECT_TRUE(tick.at(0).at(0).toBool());
    menuAction(menu, "chartQuickSearchAction")->trigger();
    EXPECT_EQ(search.size(), 1);
}

TEST(ChartToolbar, HundredMsTimeframeIsOfferedOnlyWhenServedAndRoundTrips) {
    TopToolbar toolbar;
    auto *combo = toolbar.findChild<QComboBox *>("chartTimeframeCombo");
    ASSERT_TRUE(combo);
    auto *model = qobject_cast<QStandardItemModel *>(combo->model());
    ASSERT_TRUE(model);
    QSignalSpy timeframe(&toolbar, &TopToolbar::timeframeSelected);
    ASSERT_EQ(combo->itemText(0), "100ms");
    ASSERT_EQ(combo->itemData(0, Qt::UserRole).toLongLong(), 100);
    EXPECT_TRUE(combo->itemData(0, Qt::ToolTipRole).toString().isEmpty());

    // A server that does not serve 100 ms disables it like any other unserved timeframe.
    toolbar.setAvailableTimeframes({1000, 60000, 300000});
    EXPECT_FALSE(model->item(0)->isEnabled());
    EXPECT_FALSE(combo->itemData(0, Qt::ToolTipRole).toString().isEmpty());
    EXPECT_FALSE(model->item(combo->findData(3600000))->isEnabled());
    EXPECT_EQ(combo->currentText(), "1s");

    toolbar.setAvailableTimeframes({100, 1000, 60000, 300000});
    EXPECT_TRUE(model->item(0)->isEnabled());
    EXPECT_TRUE(combo->itemData(0, Qt::ToolTipRole).toString().isEmpty());
    ASSERT_TRUE(timeframe.isEmpty());

    combo->setCurrentIndex(0);
    ASSERT_EQ(timeframe.size(), 1);
    EXPECT_EQ(timeframe.at(0).at(0).toLongLong(), 100);

    toolbar.setTimeframeMs(100);
    EXPECT_EQ(combo->currentText(), "100ms");
    toolbar.setTimeframeMs(1000);
    toolbar.setTimeframeMs(100);
    combo->setCurrentIndex(combo->findData(1000));
    ASSERT_EQ(timeframe.size(), 2);
    EXPECT_EQ(timeframe.at(1).at(0).toLongLong(), 1000);
    combo->setCurrentIndex(0);
    ASSERT_EQ(timeframe.size(), 3);
    EXPECT_EQ(timeframe.at(2).at(0).toLongLong(), 100);

    // Reconnecting to a server without 100 ms moves a 100 ms selection to the first served one.
    toolbar.setAvailableTimeframes({1000, 60000});
    EXPECT_FALSE(model->item(0)->isEnabled());
    EXPECT_EQ(combo->currentText(), "1s");
}

// The list a server with the production default (60000) and 100/1000 configured now
// advertises (ServerChartConfig.ServedTimeframesAreEveryConfiguredTimeframeTheServerAnswers).
TEST(ChartToolbar, OneSecondIsSelectableWhenTheServerAdvertisesIt) {
    TopToolbar toolbar;
    auto *combo = toolbar.findChild<QComboBox *>("chartTimeframeCombo");
    ASSERT_TRUE(combo);
    auto *model = qobject_cast<QStandardItemModel *>(combo->model());
    ASSERT_TRUE(model);
    toolbar.setAvailableTimeframes({100, 1000, 60000, 300000, 900000, 3600000, 14400000, 86400000});
    for (int i = 0; i < combo->count(); ++i) {
        EXPECT_TRUE(model->item(i)->isEnabled()) << combo->itemText(i).toStdString();
        EXPECT_TRUE(combo->itemData(i, Qt::ToolTipRole).toString().isEmpty()) << combo->itemText(i).toStdString();
    }
    EXPECT_EQ(combo->currentText(), "1s");
}

TEST(ChartToolbar, NarrowTickMenuRetainsUnavailableValueAndResolutionWarning) {
    TopToolbar toolbar;
    QSignalSpy requests(&toolbar, &TopToolbar::tickPresetRequested);
    TopToolbar::TickSelectorState state;
    state.enabled = true;
    state.manual = true;
    state.manualUnits = 15;
    state.drawnUnits = 15;
    state.offeredUnits = {10, 20};
    state.indicator = "Locked tick $0.15: columns are veiled";
    auto *tickMenu = toolbar.controlsMenu()->findChild<QMenu *>("controlsTick");
    ASSERT_TRUE(tickMenu);
    for (bool manual : {true, false}) {
        SCOPED_TRACE(manual ? "Manual" : "Auto");
        state.manual = manual;
        toolbar.setTickSelectorState(state);
        emit toolbar.controlsMenu()->aboutToShow();
        auto *unavailable = menuAction(tickMenu, "controlsTickPreset", 1);
        ASSERT_TRUE(unavailable);
        EXPECT_EQ(unavailable->text(), "$0.15 (unavailable)");
        EXPECT_TRUE(toolbar.tickPresetCombo()->toolTip().contains("$0.15 (unavailable)"));
        EXPECT_TRUE(unavailable->isChecked());
        EXPECT_FALSE(unavailable->isEnabled());
        EXPECT_EQ(unavailable->toolTip(), toolbar.tickPresetCombo()->itemData(1, Qt::ToolTipRole).toString());
        unavailable->trigger();
        EXPECT_TRUE(requests.isEmpty());
        auto *warning = menuAction(tickMenu, "controlsTickIndicator");
        ASSERT_TRUE(warning);
        EXPECT_EQ(warning->text(), state.indicator);
        EXPECT_FALSE(warning->isEnabled());
        EXPECT_EQ(tickMenu->menuAction()->toolTip(), state.indicator);
    }
    auto *offered = menuAction(tickMenu, "controlsTickPreset", 0);
    ASSERT_TRUE(offered);
    EXPECT_TRUE(offered->isEnabled());
    offered->trigger();
    ASSERT_EQ(requests.size(), 1);
    EXPECT_EQ(requests.at(0).at(0).toLongLong(), 10);

    // Once loaded data can build the current tick, remove the warning and make
    // that same value selectable, without duplicating its menu entry.
    state.offeredUnits = {10, 15, 20};
    state.indicator.clear();
    toolbar.setTickSelectorState(state);
    emit toolbar.controlsMenu()->aboutToShow();
    EXPECT_EQ(tickMenu->findChildren<QAction *>("controlsTickPreset").size(), 3);
    auto *current = menuAction(tickMenu, "controlsTickPreset", 1);
    ASSERT_TRUE(current);
    EXPECT_EQ(current->text(), "$0.15");
    EXPECT_TRUE(current->isChecked());
    EXPECT_TRUE(current->isEnabled());
    EXPECT_TRUE(tickMenu->findChildren<QAction *>("controlsTickIndicator").isEmpty());
    EXPECT_FALSE(tickMenu->menuAction()->toolTip().contains("veiled")); // Qt falls back to the action text.
}

TEST(ChartToolbar, QuietTickPresetTooltipNamesTheTickOnlyWhenElidedAndKeepsTheVeil) {
    // W-0188: quiet, the preset tooltip repeats the tick only while the combo elides it,
    // and always keeps the veil warning; the Auto/Manual explanation is learning-mode help.
    auto &help = TooltipHelp::instance();
    help.setExplanatory(false);
    const auto restore = qScopeGuard([&] { help.setExplanatory(false); });
    TopToolbar toolbar;
    TopToolbar::TickSelectorState state;
    state.enabled = true;
    state.drawnUnits = 10;
    state.offeredUnits = {10, 20};
    toolbar.setTickSelectorState(state);
    toolbar.resize(1920, 48);
    toolbar.show(); // resize events reach only a visible combo
    QCoreApplication::processEvents();
    auto *combo = toolbar.tickPresetCombo();
    ASSERT_TRUE(combo->isVisible());
    combo->setFixedWidth(240); // wide: "$0.1" is drawn whole
    EXPECT_TRUE(combo->toolTip().isEmpty()) << combo->toolTip().toStdString();
    help.setExplanatory(true);
    EXPECT_EQ(combo->toolTip(), "$0.1\nDrawn tick $0.1 (Auto). Pick a preset to lock it (Manual).");
    help.setExplanatory(false);
    state.indicator = "Drawn tick $0.1: columns are veiled";
    toolbar.setTickSelectorState(state);
    EXPECT_EQ(combo->toolTip(), "Drawn tick $0.1: columns are veiled");
    combo->setFixedWidth(24); // narrow: the drawn text is elided, so the tooltip names it
    EXPECT_EQ(combo->toolTip(), "$0.1\nDrawn tick $0.1: columns are veiled");
    state.indicator.clear();
    toolbar.setTickSelectorState(state);
    EXPECT_EQ(combo->toolTip(), "$0.1");
    combo->setFixedWidth(240); // widening again drops the repeat
    EXPECT_TRUE(combo->toolTip().isEmpty()) << combo->toolTip().toStdString();
    toolbar.setModeState({false, false, false, false, false}); // no heatmap or footprint
    EXPECT_EQ(combo->toolTip(), "Enable the heatmap or footprint layer to change its tick");
    help.setExplanatory(true);
    EXPECT_EQ(combo->toolTip(), "Enable the heatmap or footprint layer to change its tick");
}

TEST(ChartToolbar, RealOverflowRestoresInlineControlsAcrossWidthModeAndFontChanges) {
    TopToolbar toolbar;
    toolbar.setTickSelectorState({true, {}, false, 10, 0, {10, 20}, 100, {}});
    toolbar.show();
    const QFont original = toolbar.font();
    for (int fontSize : {11, 18, 11}) {
        QFont font = original;
        font.setPointSize(fontSize);
        toolbar.setFont(font);
        for (const Mode mode : {Mode{}, Mode{false, false, true, false, true},
                               Mode{false, false, false, true, false}}) {
            toolbar.setModeState(mode);
            for (int width : {420, 480, 960, 1920, 480, 1920}) {
                SCOPED_TRACE(::testing::Message() << "font=" << fontSize << " width=" << width << " tpo=" << mode.tpo);
                toolbar.resize(width, 48);
                QTest::qWait(20);
                ASSERT_EQ(toolbar.width(), width);
                EXPECT_TRUE(toolbar.symbolSearch()->isVisible());
                EXPECT_TRUE(toolbar.chartMenuButton()->isVisible());
                auto *native = toolbar.findChild<QToolButton *>("qt_toolbar_ext_button");
                ASSERT_TRUE(native);
                EXPECT_FALSE(native->isVisible()) << "only the explicit overflow may appear";
                for (auto *button : toolbar.findChildren<QToolButton *>()) EXPECT_NE(button->text(), "Controls");
                auto *tickLabel = toolbar.findChild<QLabel *>("chartTickLabel");
                EXPECT_EQ(tickLabel->isVisible(), toolbar.tickModeCombo()->isVisible());
                EXPECT_EQ(tickLabel->isVisible(), toolbar.tickPresetCombo()->isVisible());
                EXPECT_EQ(toolbar.rangeSlider()->isVisible(), toolbar.rangeLabel()->isVisible());
                EXPECT_EQ(toolbar.shownControls(), TopToolbar::controlVisibility(mode)) << "availability includes overflow";
                if (toolbar.controlsButton()->isVisible()) {
                    EXPECT_GE(toolbar.chartMenuButton()->geometry().right(), width - 12);
                    EXPECT_LT(toolbar.controlsButton()->geometry().right(), toolbar.chartMenuButton()->geometry().left());
                    useOverflow(toolbar, [&](QMenu *menu) {
                        EXPECT_NE(menu, toolbar.controlsMenu());
                        EXPECT_FALSE(menu->actions().contains(toolbar.findChild<QAction *>("chartScreenshotAction")));
                        for (auto *action : menu->actions()) EXPECT_NE(action->text(), "Quick Search");
                    });
                } else {
                    EXPECT_GE(width, 960);
                    EXPECT_TRUE(toolbar.tickModeCombo()->isVisible());
                    EXPECT_EQ(toolbar.tickModeCombo()->isEnabled(), mode.heatmap || mode.footprint);
                    EXPECT_EQ(toolbar.tpoSessionCombo()->isVisible(), mode.tpo || mode.volumeProfile);
                }
                const QRect buttonRect = toolbar.controlsButton()->geometry();
                const bool overflow = toolbar.controlsButton()->isVisible();
                QTest::qWait(20);
                EXPECT_EQ(toolbar.controlsButton()->geometry(), buttonRect);
                EXPECT_EQ(toolbar.controlsButton()->isVisible(), overflow);
            }
        }
    }
    for (int width = 420; width < 1920; width += 7) toolbar.resize(width, 48);
    toolbar.resize(1920, 48);
    QTest::qWait(30);
    EXPECT_FALSE(toolbar.controlsButton()->isVisible());
}

// TB-3: fixed slots in a fixed order. Switching modes moves nothing outside the
// mode-specific slot, and the actions stay pinned right.
TEST(ChartToolbar, ModeSwitchesNeverMoveTheSharedSlots) {
    TopToolbar toolbar;
    toolbar.setTickSelectorState({true, {}, false, 10, 0, {10, 20}, 100, {}});
    toolbar.resize(3200, 44);
    toolbar.show();
    QToolButton *fullscreen = nullptr;
    for (auto *button : toolbar.findChildren<QToolButton *>())
        if (button->defaultAction() == toolbar.findChild<QAction *>("chartFullscreenAction")) fullscreen = button;
    ASSERT_TRUE(fullscreen);
    auto *timeframe = toolbar.findChild<QComboBox *>("chartTimeframeCombo");
    const QList<QWidget *> shared{timeframe, toolbar.tickModeCombo(), toolbar.tickPresetCombo(),
                                  toolbar.chartTypeCombo(), fullscreen, toolbar.chartMenuButton()};
    auto x = [&](QWidget *w) { return w->mapTo(&toolbar, QPoint(0, 0)).x(); };
    std::optional<QList<int>> first;
    for (const Mode mode : {Mode{}, Mode{false, false, true, false, true}, Mode{false, true, false, false, true},
                           Mode{false, false, false, true, false}, Mode{true, false, true, true, true},
                           Mode{false, true, false, false, false}}) {
        SCOPED_TRACE(::testing::Message() << "heatmap=" << mode.heatmap << " tpo=" << mode.tpo << " candles=" << mode.candles);
        toolbar.setModeState(mode);
        QTest::qWait(20);
        ASSERT_FALSE(toolbar.controlsButton()->isVisible());
        QList<int> at;
        for (auto *w : shared) {
            EXPECT_TRUE(w->isVisible());
            at << x(w);
        }
        if (!first) first = at;
        EXPECT_EQ(at, *first);
        // symbol, modes, timeframe, tick, style, mode-specific, actions
        EXPECT_LT(x(toolbar.subscribeButton()), x(toolbar.findChild<QToolButton *>("chartHeatmapButton")));
        EXPECT_LT(x(toolbar.findChild<QToolButton *>("chartVolumeProfileButton")), x(timeframe));
        EXPECT_LT(x(timeframe), x(toolbar.tickModeCombo()));
        EXPECT_LT(x(toolbar.tickPresetCombo()), x(toolbar.chartTypeCombo()));
        for (QWidget *specific : QList<QWidget *>{toolbar.rangeSlider(), toolbar.tpoSessionCombo(), toolbar.tpoLayoutCombo()})
            if (specific->isVisible()) {
                EXPECT_GT(x(specific), x(toolbar.chartTypeCombo()));
                EXPECT_LT(x(specific), x(fullscreen));
            }
    }
}

// TB-3: at the default width the heatmap keeps its liquidity range inline, and a
// hidden slot never sits behind the overflow beside a blank that would hold it.
TEST(ChartToolbar, DefaultWidthKeepsTheLiquidityRangeAndLeavesNoBlankBesideOverflow) {
    TopToolbar toolbar;
    toolbar.setTickSelectorState({true, {}, false, 500, 0, {100, 500, 1000}, 100, {}});
    toolbar.setLiquidityRange(1e-9, 12, 6.7e-08, 9.41);
    toolbar.show();
    toolbar.resize(3200, 44);
    QTest::qWait(20);
    const int unconstrained = toolbar.sizeHint().width();
    toolbar.resize(1146, 44); // the brief's capture width (D1)
    QTest::qWait(20);
    EXPECT_TRUE(toolbar.rangeSlider()->isVisible()) << "full width needed=" << unconstrained;
    EXPECT_TRUE(toolbar.rangeLabel()->isVisible());
    QToolButton *fullscreen = nullptr;
    for (auto *button : toolbar.findChildren<QToolButton *>())
        if (button->defaultAction() == toolbar.findChild<QAction *>("chartFullscreenAction")) fullscreen = button;
    ASSERT_TRUE(fullscreen);
    auto *stretch = toolbar.findChild<QWidget *>("chartToolbarStretch");
    ASSERT_TRUE(stretch);
    // Narrowing until the large liquidity slot overflows refills the space with the smaller actions.
    const int full = toolbar.sizeHint().width();
    bool sawRangeHidden = false;
    for (int width = full; width > 500 && !sawRangeHidden; width -= 3) {
        toolbar.resize(width, 44);
        QCoreApplication::processEvents();
        if (toolbar.controlsButton()->isVisible() && !fullscreen->isVisible())
            EXPECT_LT(stretch->width(), fullscreen->sizeHint().width() + 2 * toolbar.style()->pixelMetric(QStyle::PM_ToolBarItemSpacing))
                << "width=" << width;
        if (!toolbar.rangeSlider()->isVisible()) {
            sawRangeHidden = true;
            EXPECT_TRUE(fullscreen->isVisible()) << "width=" << width << ": the blank holds the action";
        }
    }
    EXPECT_TRUE(sawRangeHidden);
}

// TB-3: current-mode controls outrank a slot the mode leaves disabled.
TEST(ChartToolbar, OverflowHidesDisabledSlotsBeforeCurrentModeControls) {
    TopToolbar toolbar;
    toolbar.setTickSelectorState({true, {}, false, 10, 0, {10, 20}, 100, {}});
    toolbar.setModeState({false, false, true, false, true}); // TPO with candles: the tick slot is disabled
    toolbar.resize(3200, 44);
    toolbar.show();
    QTest::qWait(20);
    ASSERT_TRUE(toolbar.tickModeCombo()->isVisible());
    ASSERT_FALSE(toolbar.tickModeCombo()->isEnabled());
    const int full = toolbar.sizeHint().width();
    bool sawTickHidden = false;
    for (int width = full; width > 400; width -= 3) {
        toolbar.resize(width, 44);
        QCoreApplication::processEvents();
        if (!toolbar.tickModeCombo()->isVisible()) sawTickHidden = true;
        if (!toolbar.tpoLayoutCombo()->isVisible() || !toolbar.tpoSessionCombo()->isVisible()) {
            EXPECT_FALSE(toolbar.tickModeCombo()->isVisible()) << "width=" << width;
            break;
        }
    }
    EXPECT_TRUE(sawTickHidden);
}

TEST(ChartToolbar, OverflowAppearsOnlyBelowExactSizeHintBoundary) {
    TopToolbar toolbar;
    toolbar.show();
    for (const Mode mode : {Mode{}, Mode{true, true, true, true, true},
                           Mode{false, true, false, false, false}}) {
        toolbar.setModeState(mode);
        toolbar.resize(3200, 44);
        QTest::qWait(20);
        ASSERT_FALSE(toolbar.controlsButton()->isVisible());
        const int fullWidth = toolbar.sizeHint().width();
        SCOPED_TRACE(::testing::Message() << "full width=" << fullWidth);
        toolbar.resize(fullWidth, 44);
        QTest::qWait(20);
        ASSERT_EQ(toolbar.width(), fullWidth);
        EXPECT_FALSE(toolbar.controlsButton()->isVisible());
        EXPECT_TRUE(toolbar.controlsButton()->menu()->isEmpty());
        toolbar.resize(fullWidth - 1, 44);
        QTest::qWait(20);
        ASSERT_EQ(toolbar.width(), fullWidth - 1);
        EXPECT_TRUE(toolbar.controlsButton()->isVisible());
        EXPECT_FALSE(toolbar.controlsButton()->menu()->isEmpty());
        toolbar.resize(fullWidth, 44);
        QTest::qWait(20);
        EXPECT_FALSE(toolbar.controlsButton()->isVisible());
    }
}

TEST(ChartToolbar, OpenOverflowEditorSurvivesFitChangesAndRebuildsAfterHide) {
    TopToolbar toolbar;
    toolbar.show();
    QTest::qWait(20);
    toolbar.resize(280, 44);
    QTest::qWait(20);
    QPointer<QWidget> editor;
    useOverflow(toolbar, [&](QMenu *menu) {
        auto *entry = qobject_cast<QWidgetAction *>(menuAction(menu, "overflowLiquidityRange"));
        ASSERT_TRUE(entry);
        editor = entry->defaultWidget();
        ASSERT_TRUE(editor);
        const auto before = menuEntries(menu);
        toolbar.setModeState({false, true, false, false, true}); // footprint: no heatmap controls
        toolbar.setTickSelectorState({false, "No chart is attached", false, 0, 0, {}, 100, {}});
        QFont larger = toolbar.font();
        larger.setPointSize(larger.pointSize() + 1);
        toolbar.setFont(larger);
        QTest::qWait(20); // deliver the queued fit while the popup is open
        EXPECT_TRUE(menu->isVisible());
        ASSERT_TRUE(editor) << "fit must not delete the open QWidgetAction editor";
        EXPECT_EQ(editor.data(), entry->defaultWidget());
        EXPECT_EQ(menuEntries(menu), before) << "membership changes wait until the popup closes";
    });
    QTest::qWait(20); // aboutToHide rebuild happens after Qt marks it hidden
    EXPECT_FALSE(editor) << "the closed popup must rebuild the old editor";
    const auto after = menuEntries(toolbar.controlsButton()->menu());
    EXPECT_FALSE(after.contains("Liquidity range"));
    useOverflow(toolbar, [&](QMenu *menu) {
        EXPECT_FALSE(menu->findChild<LiquidityRangeSlider *>("overflowRangeSlider"));
    });
}

TEST(ChartToolbar, OneHiddenControlIsTheOnlyOverflowEntry) {
    TopToolbar toolbar;
    ASSERT_GT(widthForOneHiddenControl(toolbar), 0);
    // The overflow button takes the room the pinned action would free, so the
    // first slot to overflow is the liquidity range; the action refills its blank.
    useOverflow(toolbar, [&](QMenu *menu) {
        EXPECT_EQ(menuEntries(menu), QStringList{"Liquidity range"});
        EXPECT_EQ(menu->actions().size(), 1);
    });
    EXPECT_FALSE(toolbar.rangeSlider()->isVisible());
    for (auto *button : toolbar.findChildren<QToolButton *>())
        if (button->defaultAction() == toolbar.findChild<QAction *>("chartFullscreenAction")) EXPECT_TRUE(button->isVisible());
}

TEST(ChartToolbar, AllHiddenControlsKeepToolbarOrderAndSeparatorGroups) {
    TopToolbar toolbar;
    toolbar.setModeState({true, true, true, true, true});
    toolbar.setTickSelectorState({true, {}, false, 10, 0, {10, 20}, 100, {}});
    toolbar.show();
    QTest::qWait(20);
    toolbar.resize(220, 44);
    QTest::qWait(20);
    const QStringList expected{"Candles", "Heatmap", "Footprint", "TPO", "Volume profile", "|",
        "Timeframe", "|", "Heatmap tick mode", "Heatmap tick size", "|", "Candle style", "|",
        "Liquidity range", "TPO / volume profile session", "TPO layout", "|", "Fullscreen"};
    QSignalSpy heatmap(&toolbar, &TopToolbar::heatmapToggled);
    useOverflow(toolbar, [&](QMenu *menu) {
        EXPECT_EQ(menuEntries(menu), expected);
        auto *toggle = menuAction(menu, "controlsHeatmap");
        ASSERT_TRUE(toggle);
        EXPECT_TRUE(toggle->isCheckable());
        EXPECT_TRUE(toggle->isChecked());
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(toggle).center());
    });
    ASSERT_EQ(heatmap.size(), 1);
    EXPECT_FALSE(heatmap[0][0].toBool());
    toolbar.setLayerToggleStates(true, true, true, true);
    useOverflow(toolbar, [&](QMenu *menu) { EXPECT_TRUE(menuAction(menu, "controlsHeatmap")->isChecked()); });
    EXPECT_TRUE(toolbar.symbolSearch()->isVisible());
    EXPECT_TRUE(toolbar.subscribeButton()->isVisible());
    EXPECT_TRUE(toolbar.chartMenuButton()->isVisible());
    for (auto *combo : {toolbar.tickModeCombo(), toolbar.tickPresetCombo(), toolbar.chartTypeCombo(),
                       toolbar.tpoSessionCombo(), toolbar.tpoLayoutCombo()}) EXPECT_FALSE(combo->isVisible());
    EXPECT_FALSE(toolbar.rangeSlider()->isVisible());
}

TEST(ChartToolbar, WideningRestoresInlineControlAndRemovesOverflowEntryPerChart) {
    TopToolbar narrow, wide;
    wide.resize(1920, 44);
    wide.show();
    ASSERT_GT(widthForOneHiddenControl(narrow), 0);
    EXPECT_FALSE(wide.controlsButton()->isVisible());
    auto *slider = narrow.rangeSlider();
    EXPECT_FALSE(slider->isVisible());
    EXPECT_EQ(menuEntries(narrow.controlsButton()->menu()), QStringList{"Liquidity range"});
    narrow.resize(1920, 44);
    QTest::qWait(20);
    EXPECT_TRUE(slider->isVisible());
    EXPECT_FALSE(narrow.controlsButton()->isVisible());
    EXPECT_TRUE(narrow.controlsButton()->menu()->isEmpty());
    EXPECT_FALSE(wide.controlsButton()->isVisible());
}

TEST(ChartToolbar, OverflowTickCombosKeepUnavailableValueAndDisabledReason) {
    TopToolbar toolbar;
    toolbar.show();
    QTest::qWait(20);
    toolbar.resize(280, 44);
    toolbar.setTickSelectorState({true, {}, true, 15, 15, {10, 20}, 100, "Locked tick is veiled"});
    QTest::qWait(20);
    QSignalSpy ticks(&toolbar, &TopToolbar::tickPresetRequested);
    useOverflow(toolbar, [&](QMenu *menu) {
        auto *presets = menu->findChild<QMenu *>("overflowTickPreset");
        ASSERT_TRUE(presets);
        EXPECT_TRUE(presets->actions()[1]->isChecked());
        EXPECT_FALSE(presets->actions()[1]->isEnabled());
        EXPECT_TRUE(presets->actions()[1]->toolTip().contains("veiled"));
        clickSubmenuEntry(menu, presets, presets->actions()[2]);
    });
    ASSERT_EQ(ticks.size(), 1);
    EXPECT_EQ(ticks[0][0].toLongLong(), 20);
    EXPECT_EQ(toolbar.tickPresetCombo()->currentData().toLongLong(), 20);
    toolbar.setModeState({true, false, false, false, true});
    toolbar.setTickSelectorState({false, "No chart is attached", false, 0, 0, {}, 100, {}});
    QTest::qWait(20);
    useOverflow(toolbar, [&](QMenu *menu) {
        auto *mode = menu->findChild<QMenu *>("overflowTickMode");
        ASSERT_TRUE(mode);
        EXPECT_FALSE(mode->menuAction()->isEnabled());
        EXPECT_EQ(mode->menuAction()->toolTip(), toolbar.tickModeCombo()->toolTip());
        EXPECT_TRUE(mode->menuAction()->toolTip().contains("No chart"));
    });
    toolbar.setModeState({false, false, false, false, true});
    QTest::qWait(20);
    useCompleteMenu(toolbar, [&](QMenu *menu) {
        auto *ticksMenu = menu->findChild<QMenu *>("controlsTick");
        EXPECT_FALSE(ticksMenu->menuAction()->isEnabled());
        EXPECT_TRUE(ticksMenu->menuAction()->toolTip().contains("Enable the heatmap"));
    });
}

TEST(ChartToolbar, GearStaysRightmostAfterOverflowAndOwnsWorkspaceCommands) {
    TopToolbar toolbar;
    toolbar.resize(1920, 44);
    toolbar.show();
    QTest::qWait(20);
    ASSERT_GE(toolbar.actions().size(), 4);
    EXPECT_EQ(toolbar.widgetForAction(toolbar.actions()[0]), toolbar.symbolSearch());
    EXPECT_EQ(toolbar.widgetForAction(toolbar.actions()[1]), toolbar.subscribeButton());
    EXPECT_EQ(toolbar.widgetForAction(toolbar.actions().back()), toolbar.chartMenuButton());
    for (int width : {120, 220, 420, 960, 1920}) {
        toolbar.resize(width, 44);
        QTest::qWait(20);
        ASSERT_TRUE(toolbar.chartMenuButton()->isVisible())
            << "requested=" << width << " actual=" << toolbar.width()
            << " minimum=" << toolbar.minimumWidth() << " hint=" << toolbar.sizeHint().width();
        if (width == 120) EXPECT_GT(toolbar.width(), width) << "Pinned controls enforce the chart's minimum width";
        EXPECT_GE(toolbar.chartMenuButton()->geometry().right(), toolbar.width() - 12);
        EXPECT_TRUE(toolbar.symbolSearch()->isVisible());
        EXPECT_TRUE(toolbar.subscribeButton()->isVisible());
        if (auto *extension = toolbar.findChild<QToolButton *>("qt_toolbar_ext_button"))
            EXPECT_FALSE(extension->isVisible());
        if (toolbar.controlsButton()->isVisible()) {
            EXPECT_EQ(toolbar.widgetForAction(toolbar.actions()[toolbar.actions().size() - 2]), toolbar.controlsButton());
            EXPECT_LT(toolbar.controlsButton()->geometry().right(), toolbar.chartMenuButton()->geometry().left());
        }
    }
    emit toolbar.chartMenu()->aboutToShow();
    QSignalSpy layouts(&toolbar, &TopToolbar::layoutsRequested);
    QSignalSpy search(&toolbar, &TopToolbar::quickSearchRequested);
    QSignalSpy shots(&toolbar, &TopToolbar::screenshotRequested);
    for (auto *name : {"chartLayoutsAction", "chartQuickSearchAction", "chartScreenshotAction"}) {
        auto *entry = menuAction(toolbar.chartMenu(), name);
        ASSERT_TRUE(entry);
        EXPECT_TRUE(entry->isVisible());
        EXPECT_FALSE(entry->text().isEmpty());
        EXPECT_FALSE(toolbar.actions().contains(entry));
        for (auto *action : toolbar.actions()) {
            auto *button = qobject_cast<QToolButton *>(toolbar.widgetForAction(action));
            if (button) EXPECT_NE(button->defaultAction(), entry);
        }
        entry->trigger();
    }
    EXPECT_EQ(layouts.size(), 1);
    EXPECT_EQ(search.size(), 1);
    EXPECT_EQ(shots.size(), 1);
}

TEST(ChartToolbar, ChartShortcutOpensCompleteMenuFromWidgetsAndEmbeddedQuickWindow) {
    QMainWindow window;
    auto *outside = new QLineEdit(&window);
    window.setCentralWidget(outside);
    auto *dock = new ChartDock(&window);
    window.addDockWidget(Qt::RightDockWidgetArea, dock);
    window.resize(2100, 500);
    window.show();
    window.raise();
    window.activateWindow();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&window, 2000));
    QTest::qWait(40);
    auto *toolbar = dock->toolbar();
    auto *shortcut = dock->findChild<QShortcut *>("chartControlsShortcut");
    ASSERT_TRUE(shortcut);
    EXPECT_EQ(shortcut->context(), Qt::WidgetWithChildrenShortcut);
    for (int width : {480, 1920}) {
        toolbar->setFixedWidth(width);
        QTest::qWait(20);
        for (auto *target : {static_cast<QWidget *>(toolbar->symbolSearch()), static_cast<QWidget *>(toolbar->chartMenuButton())}) {
            window.raise();
            window.activateWindow();
            ASSERT_TRUE(QTest::qWaitForWindowActive(&window, 2000));
            SCOPED_TRACE(target->objectName().toStdString());
            target->setFocus();
            ASSERT_TRUE(QTest::qWaitFor([&] { return target->hasFocus(); }, 2000));
            QTest::keyClick(target, Qt::Key_F10, Qt::ShiftModifier);
            QTest::qWait(10);
            EXPECT_TRUE(toolbar->controlsMenu()->isVisible());
            EXPECT_NE(toolbar->controlsMenu(), toolbar->controlsButton()->menu());
            EXPECT_EQ(menuEntries(toolbar->controlsMenu()).first(), "Candles");
            EXPECT_TRUE(menuAction(toolbar->controlsMenu(), "chartQuickSearchAction"));
            EXPECT_TRUE(menuAction(toolbar->controlsMenu(), "chartScreenshotAction"));
            EXPECT_TRUE(toolbar->controlsMenu()->activeAction());
            toolbar->controlsMenu()->hide();
            QTest::qWait(20);
        }
        dock->qmlContainer()->setFocus();
        dock->qquickView()->requestActivate();
        ASSERT_TRUE(QTest::qWaitFor([&] { return QGuiApplication::focusWindow() == dock->qquickView(); }, 2000));
        QTest::keyClick(dock->qquickView(), Qt::Key_F10, Qt::ShiftModifier);
        QTest::qWait(10);
        EXPECT_TRUE(toolbar->controlsMenu()->isVisible()) << "embedded QQuickView focus";
        exerciseMenuKeyboard(toolbar->controlsMenu());
        toolbar->controlsMenu()->hide();
        QTest::qWait(20);
    }
    window.raise();
    window.activateWindow();
    window.windowHandle()->requestActivate();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&window, 2000));
    outside->setFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return outside->hasFocus(); }, 2000));
    QTest::keyClick(outside, Qt::Key_F10, Qt::ShiftModifier);
    QTest::qWait(10);
    EXPECT_FALSE(toolbar->controlsMenu()->isVisible());
}

TEST(ChartToolbar, OverflowKeyboardFocusArrowsWasdAndEditorTyping) {
    TopToolbar toolbar;
    toolbar.show();
    QTest::qWait(20);
    toolbar.resize(220, 44);
    QTest::qWait(20);
    useOverflow(toolbar, [&](QMenu *menu) { exerciseMenuKeyboard(menu); });
    useOverflow(toolbar, [&](QMenu *menu) {
        ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, 1000));
        auto *entry = new QWidgetAction(menu);
        auto *editor = new QLineEdit(menu);
        entry->setDefaultWidget(editor);
        menu->addAction(entry);
        menu->setActiveAction(entry);
        editor->setFocus();
        ASSERT_TRUE(QTest::qWaitFor([&] { return editor->hasFocus(); }, 1000));
        // Deliver through the popup window, which routes to its focused editor.
        // Sending directly to the QLineEdit would bypass that production path.
        for (int key : {Qt::Key_W, Qt::Key_A, Qt::Key_S, Qt::Key_D})
            QTest::keyClick(menu->windowHandle(), static_cast<Qt::Key>(key));
        EXPECT_EQ(editor->text(), "wasd");
        EXPECT_TRUE(menu->isVisible());
        EXPECT_TRUE(editor->hasFocus());
        auto *slider = menu->findChild<LiquidityRangeSlider *>("overflowRangeSlider");
        ASSERT_TRUE(slider);
        slider->setFocus();
        ASSERT_TRUE(QTest::qWaitFor([&] { return slider->hasFocus(); }, 1000));
        auto *active = menu->activeAction();
        QTest::keyClick(slider, Qt::Key_D);
        EXPECT_TRUE(slider->hasFocus());
        EXPECT_EQ(menu->activeAction(), active) << "WASD must not redirect an editor's ignored keys";
        menu->setFocus();
        ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, 1000));
        menu->setActiveAction(menu->actions().first());
        active = menu->activeAction();
        // Reproduce mismatched popup/application focus even offscreen: an
        // ignored key originating at an editor must not use the menu's focus.
        QTest::keyClick(slider, Qt::Key_S);
        EXPECT_EQ(menu->activeAction(), active) << "Use the editor receiver, not platform focus";
        QTest::keyClick(menu, Qt::Key_S, Qt::ControlModifier);
        EXPECT_EQ(menu->activeAction(), active);
        ASSERT_TRUE(QApplication::focusWidget());
        QTest::keyClick(QApplication::focusWidget(), Qt::Key_Escape);
        EXPECT_FALSE(menu->isVisible());
    });
}

TEST(ChartToolbar, OverflowDownTraversesSliderRowsWithoutEditingAndEscapeCloses) {
    TopToolbar toolbar;
    toolbar.show();
    QTest::qWait(20);
    toolbar.resize(220, 44);
    toolbar.setModeState({true, false, false, false, true});
    QTest::qWait(20);
    useOverflow(toolbar, [&](QMenu *menu) {
        ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, 1000));
        auto *range = menu->findChild<LiquidityRangeSlider *>("overflowRangeSlider");
        ASSERT_TRUE(range);
        const double low = range->low();
        const double high = range->high();
        QList<QAction *> entries;
        for (auto *action : menu->actions())
            if (action->isVisible() && action->isEnabled() && !action->isSeparator()) entries << action;
        ASSERT_GT(entries.size(), 2);
        menu->setActiveAction(entries.first());
        for (int i = 1; i < entries.size(); ++i) {
            QTest::keyClick(menu->windowHandle(), Qt::Key_Down);
            EXPECT_EQ(menu->activeAction(), entries[i]) << "row " << i;
        }
        EXPECT_EQ(menu->activeAction(), entries.last());
        EXPECT_DOUBLE_EQ(range->low(), low);
        EXPECT_DOUBLE_EQ(range->high(), high);
        QTest::keyClick(menu->windowHandle(), Qt::Key_Escape);
        EXPECT_FALSE(menu->isVisible());
    });
}

// Opt-in own-widget captures only. This fixture has synthetic tick availability
// and no transport/chart feed; production controls/settings supply the behavior.
TEST(ChartToolbarFixture, NativeSyntheticScreenshots) {
    const QString output = qEnvironmentVariable("SENTINEL_TOOLBAR_SHOTS");
    if (output.isEmpty()) GTEST_SKIP() << "Opt-in synthetic fixture requires output path and root's native GUI slot";
    if (QGuiApplication::platformName() == "offscreen" || QGuiApplication::platformName() == "minimal")
        GTEST_SKIP() << "Native QWidget platform required for authorized fixture screenshots";
    ASSERT_TRUE(QDir::isAbsolutePath(output));
    ASSERT_TRUE(QDir().mkpath(output));
    TempStore store;
    HeatmapSettingsModel model(store.store, "synthetic-toolbar-fixture", store.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model);
    QWidget surface;
    surface.setWindowTitle("Sentinel — synthetic toolbar fixture (no live feed)");
    auto* layout = new QVBoxLayout(&surface);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* label = new QLabel("SYNTHETIC TOOLBAR FIXTURE · no live feed", &surface);
    layout->addWidget(label);
    auto* toolbar = new TopToolbar(&surface);
    layout->addWidget(toolbar);
    controls.setToolbar(toolbar);
    controls.setRenderer(&renderer);
    toolbar->symbolSearch()->setText("ETH-USD");
    toolbar->setBaseAssetSymbol("ETH-USD");
    toolbar->setAvailableTimeframes({60'000, 300'000, 900'000});
    toolbar->setTimeframeMs(300'000);
    ASSERT_TRUE(model.apply({{"sensitivityMin", 0.125}, {"sensitivityMax", 12.5}, {"labelCurrency", "usd"}}, false).isEmpty());
    const auto save = [&](const QString& name, QMenu* menu = nullptr) {
        QTest::qWait(100);
        const auto own = surface.grab();
        if (!menu) return own.save(QDir(output).filePath(name + "-synthetic-fixture.png"));
        const auto popup = menu->grab();
        QPixmap composed(std::max(own.width(), popup.width()), own.height() + popup.height());
        composed.setDevicePixelRatio(own.devicePixelRatio());
        composed.fill(surface.palette().window().color());
        QPainter painter(&composed);
        painter.drawPixmap(0, 0, own);
        painter.drawPixmap(0, int(own.height() / own.devicePixelRatio()), popup);
        painter.end();
        return composed.save(QDir(output).filePath(name + "-synthetic-fixture.png"));
    };
    for (const QString mode : {QString("heatmap"), QString("tpo"), QString("volume")}) {
        if (mode == "heatmap") renderer.layers()->setHeatmapEnabled(true);
        else if (mode == "tpo") renderer.layers()->setTpoEnabled(true);
        else renderer.layers()->setVolumeProfileEnabled(true);
        renderer.tpo()->setTpoSessionType(4);
        renderer.tpo()->setTpoLayout("split");
        QCoreApplication::processEvents();
        controls.syncNow();
        // MainWindow supplies this synchronization in production whenever the
        // renderer's mutually exclusive layer state changes.
        toolbar->setLayerToggleStates(renderer.layers()->heatmapEnabled(),
                                      renderer.layers()->footprintEnabled(),
                                      renderer.layers()->tpoEnabled(),
                                      renderer.layers()->volumeProfileEnabled());
        auto* controlsMenu = toolbar->controlsMenu();
        emit controlsMenu->aboutToShow();
        auto* heatmapAction = menuAction(controlsMenu, "controlsHeatmap");
        auto* footprintAction = menuAction(controlsMenu, "controlsFootprint");
        auto* tpoAction = menuAction(controlsMenu, "controlsTpo");
        auto* volumeAction = menuAction(controlsMenu, "controlsVolumeProfile");
        ASSERT_TRUE(heatmapAction);
        ASSERT_TRUE(footprintAction);
        ASSERT_TRUE(tpoAction);
        ASSERT_TRUE(volumeAction);
        EXPECT_EQ(heatmapAction->isChecked(), mode == "heatmap");
        EXPECT_FALSE(footprintAction->isChecked());
        EXPECT_EQ(tpoAction->isChecked(), mode == "tpo");
        EXPECT_EQ(volumeAction->isChecked(), mode == "volume");
        for (int width : {420, 480, 960, 1920}) {
            surface.setFixedWidth(width);
            surface.adjustSize();
            surface.show();
            surface.activateWindow();
            QTest::qWait(100);
            // Explicit synthetic availability: current locked $0.15 is retained
            // but unavailable, while loaded data offers $0.10/$0.20/$0.50.
            TopToolbar::TickSelectorState tick;
            tick.enabled = true;
            tick.manual = true;
            tick.manualUnits = tick.drawnUnits = 15;
            tick.offeredUnits = {10, 20, 50};
            tick.indicator = "Synthetic resolution: locked $0.15 unavailable in loaded columns";
            toolbar->setTickSelectorState(tick);
            toolbar->setLiquidityRange(0.01, 100, model.settings().sensitivityMin, model.settings().sensitivityMax);
            toolbar->symbolSearch()->setFocus(Qt::TabFocusReason);
            const QString name = QString("toolbar-%1-%2").arg(mode).arg(width);
            ASSERT_TRUE(save(name));
            if (toolbar->controlsButton()->isVisible()) useOverflow(*toolbar, [&](QMenu *menu) {
                menu->setFocus(Qt::TabFocusReason);
                QTest::keyClick(menu, Qt::Key_Down);
                ASSERT_TRUE(menu->activeAction());
                ASSERT_TRUE(save(name + "-controls-keyboard", menu));
                if (mode == "heatmap") {
                    auto* ticks = menu->findChild<QMenu*>("overflowTickPreset");
                    if (!ticks) return;
                    menu->setActiveAction(ticks->menuAction());
                    QTest::keyClick(menu, Qt::Key_Right);
                    ticks->setFocus(Qt::TabFocusReason);
                    QTest::keyClick(ticks, Qt::Key_Down);
                    ASSERT_TRUE(ticks->activeAction());
                    ASSERT_TRUE(save(name + "-tick-keyboard", ticks));
                    ticks->hide();
                }
                menu->hide();
            });
        }
    }
}

class QmlRuntimeWarnings {
public:
    explicit QmlRuntimeWarnings(QStringList& warnings) : previous_(qInstallMessageHandler(capture)) { warnings_ = &warnings; }
    ~QmlRuntimeWarnings() { qInstallMessageHandler(previous_); warnings_ = nullptr; }
private:
    static inline QStringList* warnings_ = nullptr;
    QtMessageHandler previous_;
    static void capture(QtMsgType type, const QMessageLogContext& context, const QString& message) {
        const QByteArray category(context.category);
        if (type == QtWarningMsg && (category == "qt.core.qobject.connect" ||
            category.startsWith("qt.qml") || message.contains("ReferenceError") ||
            message.contains("TypeError") || message.contains("Binding loop")))
            warnings_->append(message);
    }
};

TEST(ChartQmlPin, ProductionSceneHasNoWarnings) {
    QQmlEngine engine;
    QStringList warnings;
    QObject::connect(&engine, &QQmlEngine::warnings, &engine, [&](const QList<QQmlError>& errors) {
        for (const auto& error : errors) warnings.append(error.toString());
    });
    engine.addImportPath("qrc:/qt/qml");
    engine.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    engine.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    QmlRuntimeWarnings runtimeWarnings(warnings);
    QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
    std::unique_ptr<QObject> shell(component.create());
    ASSERT_TRUE(shell) << component.errorString().toStdString();
    shell->setProperty("width", 960);
    shell->setProperty("height", 640);
    QCoreApplication::processEvents();
    shell.reset();
    QCoreApplication::processEvents();
    EXPECT_TRUE(warnings.isEmpty()) << warnings.join('\n').toStdString();
}

TEST(ChartShell, AxisGuttersHaveSinglePixelSolidDividers) {
    QQmlEngine engine;
    engine.addImportPath("qrc:/qt/qml");
    engine.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    engine.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
    std::unique_ptr<QObject> shell(component.create());
    ASSERT_TRUE(shell);
    shell->setProperty("width", 960);
    shell->setProperty("height", 640);
    QCoreApplication::processEvents();
    for (const auto name : {"priceAxisDivider", "timeAxisDivider"}) {
        auto* line = shell->findChild<QQuickItem*>(name);
        ASSERT_TRUE(line) << name;
        EXPECT_EQ(line->property("color").value<QColor>(), QColor("#2B3138"));
        EXPECT_EQ(QString(name) == "priceAxisDivider" ? line->width() : line->height(), 1);
    }
    for (const auto name : {"priceAxisChrome", "timeAxisChrome"}) {
        auto* gutter = shell->findChild<QQuickItem*>(name);
        ASSERT_TRUE(gutter);
        EXPECT_EQ(gutter->property("color").value<QColor>(), QColor::fromRgbF(.05, .05, .1, .85));
    }
    auto* corner = shell->findChild<QQuickItem*>("axisCorner");
    ASSERT_TRUE(corner);
    EXPECT_EQ(QQmlProperty::read(corner, "border.width").toInt(), 1);
    EXPECT_EQ(QQmlProperty::read(corner, "border.color").value<QColor>(), QColor::fromRgbF(1, 1, 1, .3));
}

TEST(ChartShell, PaperPositionTagFormatsSizeAndHidesOffscreenControls) {
    QQuickView view;
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    view.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    view.resize(960, 640);
    view.setSource(QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_EQ(view.status(), QQuickView::Ready) << view.errors().value(0).toString().toStdString();
    view.show();
    auto* shell = view.rootObject();
    ASSERT_TRUE(shell);
    auto* chart = shell->findChild<UnifiedGridRenderer *>("unifiedGridRenderer");
    auto* paper = shell->findChild<PaperTradeOverlayModel *>("paperTradeOverlayModel");
    ASSERT_TRUE(chart && paper);
    paper->onPositionUpdated({"BTC-USD", 0.1 + 0.2, 100.0, 0.0, 0.0});
    QTest::qWait(30);
    ASSERT_FALSE(paper->activePosition().isEmpty());
    const auto findVisual = [](QQuickItem* parent, const QString& name) {
        std::function<QQuickItem*(QQuickItem*)> visit = [&](QQuickItem* item) -> QQuickItem* {
            if (item->objectName() == name) return item;
            for (auto* child : item->childItems())
                if (auto* found = visit(child)) return found;
            return nullptr;
        };
        return visit(parent);
    };
    auto* position = findVisual(shell, "positionOverlayItem");
    auto* pill = findVisual(shell, "positionPill");
    auto* actions = findVisual(shell, "positionActionRow");
    auto* sideText = findVisual(shell, "positionSideText");
    ASSERT_NE(position, nullptr);
    ASSERT_NE(pill, nullptr);
    ASSERT_NE(actions, nullptr);
    ASSERT_NE(sideText, nullptr);
    EXPECT_EQ(sideText->property("text").toString(), QStringLiteral("LONG 0.3"));

    paper->onPositionUpdated({"BTC-USD", -5e-11, 100.0, 0.0, 0.0});
    QCoreApplication::processEvents();
    EXPECT_EQ(sideText->property("text").toString(), QStringLiteral("SHORT 0.00000000005"));
    paper->onPositionUpdated({"BTC-USD", 1e21, 100.0, 0.0, 0.0});
    QCoreApplication::processEvents();
    EXPECT_EQ(sideText->property("text").toString(), QStringLiteral("LONG 1000000000000000000000"));
    position->setProperty("lineY", 50.0);
    position->setProperty("markY", 60.0);
    QCoreApplication::processEvents();
    EXPECT_TRUE(pill->isVisible());
    EXPECT_TRUE(actions->isVisible());

    position->setProperty("lineY", -20.0);
    QCoreApplication::processEvents();
    EXPECT_TRUE(position->isVisible()) << "the mark remains in view";
    EXPECT_FALSE(pill->isVisible());
    EXPECT_FALSE(actions->isVisible());

    heatmap::HeatmapChartSettings band;
    band.paperPositionStyle = "band";
    chart->candles()->setPaperPositionStyle(band);
    QCoreApplication::processEvents();
    EXPECT_TRUE(pill->isVisible()) << "band keeps the existing clamped pill";
    EXPECT_TRUE(actions->isVisible()) << "band keeps the existing launcher row";
}

// Load the actual production shell without opening a window or starting a feed.
// This catches QML/accessibility errors and tests the independent P/A controls.
TEST(ChartShell, AxisControlsHaveKeyboardActionsAndIndependentFollowStates) {
    QQmlEngine engine;
    engine.addImportPath("qrc:/qt/qml");
    engine.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    engine.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
    std::unique_ptr<QObject> shell(component.create());
    ASSERT_TRUE(shell) << component.errorString().toStdString();
    shell->setProperty("width", 960);
    shell->setProperty("height", 640);
    auto *renderer = shell->findChild<UnifiedGridRenderer *>("unifiedGridRenderer");
    auto *price = shell->findChild<QQuickItem *>("autoPriceScaleButton");
    auto *live = shell->findChild<QQuickItem *>("followLiveButton");
    auto *liveTip = shell->findChild<QObject *>("followLiveToolTip");
    ASSERT_TRUE(renderer && price && live);
    ASSERT_NE(liveTip, nullptr);
    EXPECT_EQ(shell->property("followLiveShortcutKey").toInt(), Qt::Key_L);
    EXPECT_EQ(shell->property("followLiveAliasKey").toInt(), Qt::Key_A);
    EXPECT_EQ(shell->property("followLiveShortcutLabel").toString(), QStringLiteral("L"));
    EXPECT_EQ(shell->property("followLiveAliasLabel").toString(), QStringLiteral("A"));
    EXPECT_EQ(liveTip->property("text").toString(),
              QStringLiteral("L · Follow live time: keep newest data in view"));
    renderer->view()->setAutoPriceScale(false);
    renderer->view()->enableAutoScroll(false);
    const auto press = [](QObject *target, int key) {
        QKeyEvent event(QEvent::KeyPress, key, Qt::NoModifier);
        QCoreApplication::sendEvent(target, &event);
    };
    press(price, Qt::Key_Space);
    EXPECT_TRUE(renderer->view()->autoPriceScale());
    EXPECT_FALSE(renderer->view()->autoScrollEnabled());
    press(live, Qt::Key_Return);
    EXPECT_TRUE(renderer->view()->autoScrollEnabled());
    EXPECT_TRUE(renderer->view()->autoPriceScale());
    press(shell.get(), Qt::Key_P);
    EXPECT_FALSE(renderer->view()->autoPriceScale());
    EXPECT_TRUE(renderer->view()->autoScrollEnabled());
    press(shell.get(), Qt::Key_L);
    EXPECT_FALSE(renderer->view()->autoScrollEnabled());
    press(shell.get(), Qt::Key_A);
    EXPECT_TRUE(renderer->view()->autoScrollEnabled());
    for (const char *name : {"priceAxisControl", "timeAxisControl"}) {
        auto *axis = shell->findChild<QQuickItem *>(name);
        ASSERT_TRUE(axis);
        EXPECT_TRUE(axis->activeFocusOnTab());
    }
}

TEST(ChartTooltips, WidgetTextWrapsBeforeTheWidthLimit) {
    const QString text = QStringLiteral("A long explanation that would otherwise cover the price axis and the data beneath it, including a second sentence about zooming and resetting the chart.");
    const QString wrapped = WidgetToolTips::wrappedText(text);
    EXPECT_TRUE(wrapped.contains("<br/>"));
    EXPECT_TRUE(wrapped.startsWith("<span"));
    EXPECT_FALSE(wrapped.contains("<script"));
    QTextDocument document;
    QFont font = QToolTip::font();
    font.setPixelSize(11);
    document.setDefaultFont(font);
    document.setDocumentMargin(0);
    document.setHtml(wrapped);
    EXPECT_LE(document.idealWidth() + 14, 360);
}

TEST(ChartTooltips, PlainMenuActionDoesNotAcquireTooltip) {
    auto* filter = WidgetToolTips::install(qApp);
    QToolTip::hideText();
    QCoreApplication::processEvents();
    QMenu menu;
    QAction* action = menu.addAction("&Open chart");
    menu.show();
    QCoreApplication::processEvents();
    const QPoint point = menu.actionGeometry(action).center();
    QHelpEvent help(QEvent::ToolTip, point, menu.mapToGlobal(point));
    QCoreApplication::sendEvent(&menu, &help);
    QCoreApplication::processEvents();
    EXPECT_FALSE(QToolTip::isVisible());
    menu.hide();
    qApp->removeEventFilter(filter);
    delete filter;
}

TEST(ChartTooltips, EllipsisMenuActionDoesNotRepeatItsLabel) {
    auto* filter = WidgetToolTips::install(qApp);
    QMenu menu;
    menu.setToolTipsVisible(true);
    QAction* ascii = menu.addAction("Edit liquidity range...");
    QAction* unicode = menu.addAction(QStringLiteral("Edit liquidity range…"));
    menu.show();
    QCoreApplication::processEvents();
    for (QAction* action : {ascii, unicode}) {
        QToolTip::hideText();
        QCoreApplication::processEvents();
        const QPoint point = menu.actionGeometry(action).center();
        QHelpEvent help(QEvent::ToolTip, point, menu.mapToGlobal(point));
        QCoreApplication::sendEvent(&menu, &help);
        QCoreApplication::processEvents();
        EXPECT_FALSE(QToolTip::isVisible()) << action->text().toStdString();
    }
    menu.hide();
    qApp->removeEventFilter(filter);
    delete filter;
}

TEST(ChartTooltips, SharedQmlTooltipStaysBesidePointerAtRightEdge) {
    QQmlEngine engine;
    QStringList warnings;
    QObject::connect(&engine, &QQmlEngine::warnings, &engine, [&](const QList<QQmlError>& errors) {
        for (const auto& error : errors) warnings.append(error.toString());
    });
    QmlRuntimeWarnings runtimeWarnings(warnings);
    engine.addImportPath("qrc:/qt/qml");
    QQmlComponent component(&engine);
    component.setData(R"(
        import QtQuick 2.15
        import Sentinel.Charts 1.0
        Item {
            id: root
            width: 640
            height: 500
            Item { id: pointer; objectName: "pointer"; x: 625; y: 100; property real mouseX: 2; property real mouseY: 20 }
            ChartToolTip {
                objectName: "tip"
                parent: root
                pointerItem: pointer
                text: "Price axis · drag or scroll to zoom, then double-click to fit the visible range"
            }
        }
    )", QUrl("test:chart-tooltip"));
    QTRY_VERIFY_WITH_TIMEOUT(!component.isLoading(), 3000);
    ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
    std::unique_ptr<QObject> root(component.create());
    ASSERT_TRUE(root) << component.errorString().toStdString();
    auto* tip = root->findChild<QObject*>("tip");
    auto* pointer = root->findChild<QQuickItem*>("pointer");
    ASSERT_NE(tip, nullptr);
    ASSERT_NE(pointer, nullptr);
    tip->setProperty("text", QStringLiteral("Price axis · drag or scroll to zoom, then double-click to fit the visible range. ").repeated(8));
    QCoreApplication::processEvents();
    EXPECT_GT(tip->property("width").toReal(), 300.0);
    EXPECT_LE(tip->property("width").toReal(), 360.0);
    EXPECT_GT(tip->property("anchorX").toReal(), 200.0);
    EXPECT_LT(tip->property("anchorX").toReal(), 625.0);
    EXPECT_GE(tip->property("anchorY").toReal(), 120.0);
    EXPECT_LT(tip->property("anchorY").toReal(), 200.0);
    pointer->setX(1);
    pointer->setY(1);
    pointer->setProperty("mouseX", 0);
    pointer->setProperty("mouseY", 0);
    QCoreApplication::processEvents();
    EXPECT_NEAR(tip->property("anchorX").toReal(), 13.0, 1.0);
    EXPECT_NEAR(tip->property("anchorY").toReal(), 17.0, 1.0);
    pointer->setY(490);
    QCoreApplication::processEvents();
    EXPECT_LT(tip->property("anchorY").toReal(), 490.0);
    EXPECT_FALSE(warnings.join('\n').contains("Binding loop")) << warnings.join('\n').toStdString();
}

// W-0049: the shared tooltip takes its colours from the theme singleton, and they are the
// colours it always had.
TEST(ChartTooltips, SharedQmlTooltipColoursComeFromTheTheme) {
    QQmlEngine engine;
    engine.addImportPath("qrc:/qt/qml");
    QQmlComponent component(&engine);
    component.setData(R"(
        import QtQuick 2.15
        import Sentinel.Charts 1.0
        Item {
            id: root
            width: 200
            height: 100
            property color fromTheme: ChartTheme.tooltipBackground
            ChartToolTip { objectName: "tip"; parent: root; text: "x" }
        }
    )", QUrl("test:chart-tooltip-theme"));
    QTRY_VERIFY_WITH_TIMEOUT(!component.isLoading(), 3000);
    ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
    std::unique_ptr<QObject> root(component.create());
    ASSERT_TRUE(root) << component.errorString().toStdString();
    auto* tip = root->findChild<QObject*>("tip");
    ASSERT_NE(tip, nullptr);
    auto* label = tip->property("contentItem").value<QObject*>();
    auto* background = tip->property("background").value<QObject*>();
    ASSERT_TRUE(label && background);
    EXPECT_EQ(label->property("color").value<QColor>(), theme::text2());
    EXPECT_EQ(background->property("color").value<QColor>(), theme::bg2());
    EXPECT_EQ(background->property("border").value<QObject*>()->property("color").value<QColor>(), theme::line());
    // No visible change: the same literals the QML carried before.
    EXPECT_EQ(theme::text2(), QColor("#B6C2CF"));
    EXPECT_EQ(theme::bg2(), QColor("#20252B"));
    EXPECT_EQ(theme::line(), QColor("#2B3138"));
}

// Lock to mid's corner toggle (M) reflects and drives view.lockToMid, replaces the
// auto price scale, and goes unchecked when a price-axis route releases the lock.
TEST(ChartShell, LockToMidToggleReflectsDrivesAndReleases) {
    QQmlEngine engine;
    engine.addImportPath("qrc:/qt/qml");
    engine.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    engine.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
    std::unique_ptr<QObject> shell(component.create());
    ASSERT_TRUE(shell) << component.errorString().toStdString();
    shell->setProperty("width", 960);
    shell->setProperty("height", 640);
    QCoreApplication::processEvents();
    auto *renderer = shell->findChild<UnifiedGridRenderer *>("unifiedGridRenderer");
    auto *lock = shell->findChild<QQuickItem *>("lockToMidButton");
    auto *price = shell->findChild<QQuickItem *>("autoPriceScaleButton");
    ASSERT_TRUE(renderer && lock && price);
    EXPECT_TRUE(lock->activeFocusOnTab());
    const QColor off = lock->property("color").value<QColor>();
    EXPECT_FALSE(renderer->view()->lockToMid()) << "off by default";
    renderer->view()->setViewport(1'000'000, 1'000'000 + 600'000, 100, 200);
    renderer->view()->setAutoPriceScale(true);
    const auto press = [](QObject *target, int key) {
        QKeyEvent event(QEvent::KeyPress, key, Qt::NoModifier);
        QCoreApplication::sendEvent(target, &event);
    };
    press(lock, Qt::Key_Space); // drives
    EXPECT_TRUE(renderer->view()->lockToMid());
    EXPECT_FALSE(renderer->view()->autoPriceScale()) << "the lock replaces the auto price scale";
    const QColor on = lock->property("color").value<QColor>();
    EXPECT_NE(on, off) << "the checked state shows";
    EXPECT_EQ(price->property("color").value<QColor>(), off);
    renderer->view()->zoomPriceWheel(120, 0, 0, 100); // reflects a release
    EXPECT_FALSE(renderer->view()->lockToMid());
    EXPECT_EQ(lock->property("color").value<QColor>(), off);
    press(shell.get(), Qt::Key_M);
    EXPECT_TRUE(renderer->view()->lockToMid());
    EXPECT_EQ(lock->property("color").value<QColor>(), on);
    press(price, Qt::Key_Space); // P on releases M
    EXPECT_TRUE(renderer->view()->autoPriceScale());
    EXPECT_FALSE(renderer->view()->lockToMid());
    EXPECT_EQ(lock->property("color").value<QColor>(), off);
}

// The book ladder's strip sits between the chart and the price axis: the renderer
// gives up the strip's width, the axis keeps its place and its controls.
TEST(ChartShell, LadderStripReservesItsWidthBeforeThePriceAxis) {
    QQmlEngine engine;
    engine.addImportPath("qrc:/qt/qml");
    engine.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    engine.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
    std::unique_ptr<QObject> shell(component.create());
    ASSERT_TRUE(shell) << component.errorString().toStdString();
    shell->setProperty("width", 960);
    shell->setProperty("height", 640);
    QCoreApplication::processEvents();
    auto *renderer = shell->findChild<UnifiedGridRenderer *>("unifiedGridRenderer");
    auto *strip = shell->findChild<QQuickItem *>("ladderStrip");
    auto *axis = shell->findChild<QQuickItem *>("priceAxisControl");
    ASSERT_TRUE(renderer && strip && axis);
    const double width = renderer->width(), axisX = axis->x(), axisWidth = axis->width();
    EXPECT_EQ(strip->width(), 0.0) << "off by default: no change";
    EXPECT_DOUBLE_EQ(renderer->x() + width, axisX);
    renderer->layers()->setLadderEnabled(true);
    QCoreApplication::processEvents();
    const double gutter = chart::LayerVisibility::kLadderWidthPx;
    EXPECT_DOUBLE_EQ(renderer->width(), width - gutter);
    EXPECT_DOUBLE_EQ(axis->x(), axisX) << "the price axis keeps its place";
    EXPECT_DOUBLE_EQ(axis->width(), axisWidth);
    EXPECT_DOUBLE_EQ(strip->x(), renderer->x() + renderer->width());
    EXPECT_DOUBLE_EQ(strip->x() + strip->width(), axisX);
    EXPECT_TRUE(strip->isVisible());
    // The price-axis control still owns the axis area and still zooms price.
    renderer->view()->setViewport(1'000'000, 1'000'000 + 600'000, 100, 200);
    renderer->view()->setAutoPriceScale(true);
    const QPointF axisCentre = axis->mapToItem(qobject_cast<QQuickItem *>(shell.get()), QPointF(axisWidth / 2, 100));
    EXPECT_GT(axisCentre.x(), strip->x() + strip->width());
    QKeyEvent up(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
    QCoreApplication::sendEvent(axis, &up);
    EXPECT_FALSE(renderer->view()->autoPriceScale()) << "an axis zoom takes the price scale";
    // Resize keeps the bindings.
    shell->setProperty("width", 1200);
    QCoreApplication::processEvents();
    EXPECT_DOUBLE_EQ(renderer->width(), 1200 - axis->width() - gutter);
    EXPECT_DOUBLE_EQ(strip->x() + strip->width(), axis->x());
    EXPECT_DOUBLE_EQ(axis->x() + axis->width(), 1200);
    // The width setting moves the strip and the plot edge.
    renderer->layers()->setLadderWidthPx(200);
    QCoreApplication::processEvents();
    EXPECT_DOUBLE_EQ(strip->width(), 200);
    EXPECT_DOUBLE_EQ(renderer->width(), 1200 - axis->width() - 200);
    EXPECT_DOUBLE_EQ(strip->x() + strip->width(), axis->x());
    renderer->layers()->setLadderEnabled(false);
    QCoreApplication::processEvents();
    EXPECT_DOUBLE_EQ(renderer->width(), 1200 - axis->width()) << "off restores the width";
    EXPECT_EQ(strip->width(), 0.0);
    EXPECT_FALSE(strip->isVisible());
}

// Rendered shell: bars only inside the strip, on the chart's rows, price labels
// still in the axis, at DPR 1 and after a change to DPR 2; a symbol switch drops them.
namespace {
// The plain bars: bid cyan and ask amber at 50% over the dark plot (black to bg0).
bool barColour(QRgb c) {
    const auto near = [](int a, int b) { return std::abs(a - b) <= 14; };
    return (qRed(c) <= 24 && near(qGreen(c), 134) && near(qBlue(c), 135)) ||
           (near(qRed(c), 132) && near(qGreen(c), 106) && qBlue(c) <= 24);
}
bool labelColour(QRgb c) { return qRed(c) > 180 && qGreen(c) > 180 && qBlue(c) > 180; }
} // namespace

// The stock chart's candles sit directly left of its price axis (StockChartView.qml):
// panned right, the newest candle straddles the item's right edge and must not paint
// past it. Black window, no other items: every lit pixel right of the item is a leak.
TEST(StockCandlesGpu, APannedCandleDoesNotPaintPastTheRightEdge) {
    if (const QString why = lab::gpuUnavailableReason(); !why.isEmpty())
        GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
    lab::OffscreenQuick scene;
    QString error;
    ASSERT_TRUE(scene.create(QSize(200, 100), &error)) << error.toStdString();
    scene.window()->setColor(Qt::black);
    auto* candles = new CandlestickBatched(scene.window()->contentItem());
    candles->setSize(QSizeF(120, 100));
    for (int i = 0; i < 12; ++i)
        candles->addCandle(1000 * i, 100 + i, 104 + i, 98 + i, i % 2 ? 99 + i : 103 + i, 10 + i);
    // 16 px per candle (12 body + 4 gap): +10 puts the newest body at x 114..126.
    candles->setViewOffset(10);
    const QImage image = scene.renderFrame(&error);
    ASSERT_FALSE(image.isNull()) << error.toStdString();
    const double scale = double(image.width()) / 200.0;
    const auto lit = [](QRgb c) { return qRed(c) > 40 || qGreen(c) > 40 || qBlue(c) > 40; };
    int inside = 0, outside = 0;
    for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < image.width(); ++x)
            if (lit(image.pixel(x, y))) (x < int(std::lround(120 * scale)) ? inside : outside) += 1;
    EXPECT_GT(inside, 0) << "the candles draw inside the item";
    EXPECT_EQ(outside, 0) << "no candle pixel past the item's right edge";
    delete candles;
    scene.renderFrame(&error);
}

// The production shell on Metal with the ladder on: $1 rows of a dark heatmap (every
// fixture cell under the colour floor, no labels), so any bar colour outside the strip
// is a leak.
class LadderShellGpu : public testing::Test {
protected:
    std::unique_ptr<lab::OffscreenQuick> scene;
    QString error;
    QQmlEngine engine;
    std::unique_ptr<QQuickItem> shell;
    UnifiedGridRenderer *ugr = nullptr;
    QImage image;
    void SetUp() override {
        if (const QString why = lab::gpuUnavailableReason(); !why.isEmpty())
            GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
        scene = std::make_unique<lab::OffscreenQuick>();
        ASSERT_TRUE(scene->create(QSize(960, 640), &error)) << error.toStdString();
        scene->window()->setColor(Qt::black);
        engine.addImportPath("qrc:/qt/qml");
        engine.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
        engine.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
        QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
        ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
        shell.reset(qobject_cast<QQuickItem *>(component.create()));
        ASSERT_TRUE(shell);
        shell->setParentItem(scene->window()->contentItem());
        shell->setSize(QSizeF(960, 640));
        ugr = shell->findChild<UnifiedGridRenderer *>("unifiedGridRenderer");
        ASSERT_TRUE(ugr);
        ugr->setHeatmapService(&lab::LabData::instance().service());
        ugr->setActiveSymbol("BTC-USD");
        ugr->view()->setTimeframe(int(minute));
        heatmap::HeatmapChartSettings settings;
        settings.tickMode = heatmap::TickMode::Manual;
        settings.manualTick = 100; // $1 rows (the ladder bins on the heatmap's drawn rows)
        settings.sensitivityMin = 1000;
        settings.sensitivityMax = 2000;
        settings.showLabels = false;
        ugr->setHeatmapChartSettings(settings, true);
        ugr->layers()->setLadderEnabled(true);
        const int64_t viewLo = epoch + 2 * kHourMs;
        ugr->view()->setViewport(viewLo, viewLo + 10 * minute, 100'000, 100'016);
    }
    void TearDown() override {
        shell.reset();
        if (scene) scene->renderFrame(&error);
    }
    void render(int frames) {
        for (int i = 0; i < frames; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            ugr->update();
            image = scene->renderFrame(&error);
        }
    }
    int barPixels() const {
        int bars = 0;
        for (int y = 0; y < image.height(); ++y)
            for (int x = 0; x < image.width(); ++x) bars += barColour(image.pixel(x, y));
        return bars;
    }
    bool waitForBars(int ms = 5000) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < ms) {
            render(1);
            if (image.isNull()) return false;
            for (int y = 0; y < image.height(); y += 2)
                if (barColour(image.pixel(int(ugr->width()) + 36, y))) return true;
        }
        return false;
    }
};

TEST_F(LadderShellGpu, BarsDrawInTheStripOnTheChartRows) {
    LiveOrderBook book("BTC-USD");
    book.initialize(99'900, 100'100, 0.01);
    const std::vector<BookLevelUpdate> levels{{true, 100'003.50, 2}, {true, 100'003.99, 1}, {false, 100'008.00, 3}};
    book.applyUpdates(levels, std::chrono::system_clock::now(), nullptr);
    const auto check = [&](double dpr) {
        SCOPED_TRACE(dpr);
        const auto cam = ugr->currentFrameContext().raster;
        ASSERT_TRUE(cam.valid);
        ASSERT_DOUBLE_EQ(cam.tick, 1.0);
        ASSERT_EQ(cam.dpr, dpr);
        const int stripLo = int(std::lround(ugr->width() * dpr)), stripHi = int(std::lround((ugr->width() + chart::LayerVisibility::kLadderWidthPx) * dpr));
        const int height = int(std::lround(ugr->height() * dpr));
        int bars = 0, outside = 0, labelsInStrip = 0, labelsInAxis = 0;
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < image.width(); ++x) {
                const QRgb c = image.pixel(x, y);
                const bool inStrip = x >= stripLo && x < stripHi;
                if (barColour(c)) (inStrip ? bars : outside) += 1;
                if (labelColour(c) && inStrip) ++labelsInStrip;
                if (labelColour(c) && x >= stripHi) ++labelsInAxis;
            }
        EXPECT_GT(bars, 0) << "bars in the strip";
        EXPECT_EQ(outside, 0) << "no bar outside the strip's clip";
        EXPECT_EQ(labelsInStrip, 0) << "the price labels do not cover the strip";
        EXPECT_GT(labelsInAxis, 0) << "the price labels are drawn in the axis";
        // The bid bar of bin $100,003 spans exactly that heatmap row.
        const int column = (stripLo + stripHi) / 2 - int(4 * dpr);
        int top = -1, bottom = -1;
        for (int y = 0; y < height; ++y)
            if (barColour(image.pixel(column, y)) && qGreen(image.pixel(column, y)) > 100) {
                if (top < 0) top = y;
                bottom = y + 1;
            }
        EXPECT_EQ(top, int(std::lround(cam.yDev(100'004))));
        EXPECT_EQ(bottom, int(std::lround(cam.yDev(100'003))));
    };
    ugr->setLiveBook(book);
    ASSERT_TRUE(waitForBars()) << "the ladder never drew " << error.toStdString();
    render(2);
    check(1.0);
    ASSERT_TRUE(scene->setDevicePixelRatio(2.0, &error)) << error.toStdString();
    emit scene->window()->screenChanged(scene->window()->screen());
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 3000 && ugr->currentFrameContext().raster.dpr != 2.0) render(1);
    render(6);
    check(2.0);
    ugr->setActiveSymbol("ETH-USD"); // no ETH book ever arrives
    render(2);
    EXPECT_EQ(barPixels(), 0) << "no BTC rows survive the symbol switch";
}

// TPO as the primary field turns the heatmap and the footprint off. With the ladder on,
// the frame still chooses the drawn tick (the ladder bins on it): a pinch out on 15m keeps
// the strip and the rest camera follows the stored view. With the tick kept from the
// close zoom ($1 rows) the pinch drew more rows than a ladder snapshot holds and the
// strip vanished, and the rest camera could not show more than 610 one-pixel rows.
TEST_F(LadderShellGpu, TpoOnlyAtFifteenMinutesZoomedOutKeepsTheStrip) {
    heatmap::HeatmapChartSettings settings;
    settings.showLabels = false;
    settings.sensitivityMin = 1000;
    settings.sensitivityMax = 2000;
    ugr->setHeatmapChartSettings(settings, true); // Auto
    LiveOrderBook book("BTC-USD");
    book.initialize(90'000, 110'000, 0.01);
    std::vector<BookLevelUpdate> levels;
    for (int i = 0; i < 200; ++i) {
        levels.push_back({true, 100'003.0 - 25.0 * i, 1.0 + i % 3});
        levels.push_back({false, 100'008.0 + 25.0 * i, 1.0 + i % 4});
    }
    book.applyUpdates(levels, std::chrono::system_clock::now(), nullptr);
    ugr->setLiveBook(book);
    ASSERT_TRUE(waitForBars()) << "the ladder never drew " << error.toStdString();
    ugr->layers()->setPrimaryField(2);
    ASSERT_FALSE(ugr->layers()->heatmapEnabled());
    ASSERT_FALSE(ugr->layers()->footprintEnabled());
    // Bounded waits on what is observable (timeframe data, the committed tick, the ladder
    // bars), rendering a frame per turn: a loaded host only takes longer.
    const auto until = [&](const std::function<bool()> &ready, int ms = 15'000) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < ms) {
            render(1);
            if (image.isNull()) return false;
            if (ready()) return true;
            QTest::qWait(5);
        }
        return false;
    };
    const auto describe = [&] {
        const auto cam = ugr->currentFrameContext().raster;
        const auto *v = ugr->getViewState();
        return "tick=" + std::to_string(cam.tick) + " committed=" + std::to_string(ugr->gpuHeatmapLayer()->tickPrice()) +
               " drawn=" + std::to_string(cam.drawnMaxPrice - cam.drawnMinPrice) +
               " stored=" + std::to_string(v->getMaxPrice() - v->getMinPrice()) + " bars=" + std::to_string(barPixels());
    };
    ugr->view()->setTimeframe(int(15 * minute));
    ASSERT_TRUE(until([&] { return ugr->gpuHeatmapLayer()->hasCurrentResolution(); }))
        << "the 15m resolution never arrived: " << describe();
    // The strip draws on a snapshot of the drawn tick (the layer's committed one).
    const auto stripOnDrawnTick = [&] {
        return ugr->currentFrameContext().raster.tick == ugr->gpuHeatmapLayer()->tickPrice() && barPixels() > 0;
    };
    ASSERT_TRUE(until(stripOnDrawnTick)) << "the strip on 15m: " << describe();
    for (int g = 0; g < 17; ++g) { // 16 -> about $6,900
        ugr->view()->zoomContinuous(0.7, ugr->width() / 2, ugr->height() / 2);
        render(1);
    }
    const double stored = ugr->getViewState()->getMaxPrice() - ugr->getViewState()->getMinPrice();
    ASSERT_GT(stored, 5000) << describe();
    // The strip at the zoomed-out view: the drawn camera shows the stored span (not a
    // camera fallen back to the kept tick's rows) and the strip draws on it.
    const auto stripAtView = [&](bool rest) {
        const auto cam = ugr->currentFrameContext().raster;
        const double now = ugr->getViewState()->getMaxPrice() - ugr->getViewState()->getMinPrice();
        return (!rest || !cam.free) && std::abs(cam.drawnMaxPrice - cam.drawnMinPrice - now) <= 0.02 * now &&
               stripOnDrawnTick();
    };
    EXPECT_TRUE(until([&] { return stripAtView(false); })) << "the strip during the pinch: " << describe(); // held
    ugr->view()->endZoomGesture();
    EXPECT_TRUE(until([&] { return stripAtView(true); })) << "the strip at rest after the pinch: " << describe();
}

// TPO or volume profile as the primary field with the ladder off: no layer on the chart
// bins on the drawn tick, yet the frame still chooses it for the view. A pinch out on 15m
// rests on the stored span (with the tick kept from the close zoom the rest camera
// clamped to 610 one-pixel $1 rows), and turning the ladder on afterwards changes
// neither the drawn tick nor the vertical span (it used to choose the tick at that moment
// and jump the chart).
class LadderShellGpuPrimary : public LadderShellGpu, public testing::WithParamInterface<int> {};

TEST_P(LadderShellGpuPrimary, WithEveryGridLayerOffAZoomOutRestsOnTheStoredSpan) {
    const int field = GetParam();
    heatmap::HeatmapChartSettings settings;
    settings.showLabels = false;
    ugr->setHeatmapChartSettings(settings, true); // Auto
    ugr->layers()->setLadderEnabled(false);
    const auto until = [&](const std::function<bool()> &ready, int ms = 15'000) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < ms) {
            render(1);
            if (image.isNull()) return false;
            if (ready()) return true;
            QTest::qWait(5);
        }
        return false;
    };
    const auto stored = [&] { return ugr->getViewState()->getMaxPrice() - ugr->getViewState()->getMinPrice(); };
    const auto describe = [&] {
        const auto cam = ugr->currentFrameContext().raster;
        return "tick=" + std::to_string(cam.tick) + " committed=" + std::to_string(ugr->gpuHeatmapLayer()->tickPrice()) +
               " free=" + std::to_string(cam.free) + " drawn=" + std::to_string(cam.drawnMaxPrice - cam.drawnMinPrice) +
               " stored=" + std::to_string(stored()) + " widthDev=" + std::to_string(cam.widthDev);
    };
    // At rest on the stored span, at the committed tick.
    const auto restOnView = [&] {
        const auto cam = ugr->currentFrameContext().raster;
        return cam.valid && !cam.free && cam.tick == ugr->gpuHeatmapLayer()->tickPrice() &&
               std::abs(cam.drawnMaxPrice - cam.drawnMinPrice - stored()) <= 0.02 * stored();
    };
    ASSERT_TRUE(until(restOnView)) << "the first view: " << describe();
    const int64_t viewLo = epoch + 2 * kHourMs;
    ugr->view()->setTimeframe(int(minute));
    ugr->view()->setViewport(viewLo, viewLo + 10 * minute, 100'000, 100'016);
    ugr->layers()->setPrimaryField(0);
    ugr->layers()->setLadderEnabled(false);
    ASSERT_TRUE(until([&] { return restOnView() && ugr->gpuHeatmapLayer()->hasCurrentResolution(); }))
        << "the close view on the heatmap: " << describe();
    ugr->layers()->setPrimaryField(field);
    ASSERT_FALSE(ugr->layers()->heatmapEnabled());
    ASSERT_FALSE(ugr->layers()->footprintEnabled());
    ASSERT_EQ(ugr->layers()->ladderWidthPx(), 0);
    ugr->view()->setTimeframe(int(15 * minute));
    ASSERT_TRUE(until([&] { return ugr->gpuHeatmapLayer()->hasCurrentResolution() && restOnView(); }))
        << "the 15m view: " << describe();
    for (int g = 0; g < 17; ++g) { // 16 -> about $6,900
        ugr->view()->zoomContinuous(0.7, ugr->width() / 2, ugr->height() / 2);
        render(1);
    }
    ASSERT_GT(stored(), 5000) << describe();
    ugr->view()->endZoomGesture();
    EXPECT_TRUE(until(restOnView)) << "the rest camera shows the stored span: " << describe();
    const auto before = ugr->currentFrameContext().raster;
    ugr->layers()->setLadderEnabled(true);
    EXPECT_TRUE(until([&] { return ugr->currentFrameContext().raster.widthDev < before.widthDev && restOnView(); }))
        << "the strip takes its width: " << describe();
    const auto after = ugr->currentFrameContext().raster;
    EXPECT_DOUBLE_EQ(after.tick, before.tick) << "the ladder toggle keeps the drawn tick";
    EXPECT_NEAR(after.drawnMaxPrice - after.drawnMinPrice, before.drawnMaxPrice - before.drawnMinPrice,
                0.01 * (before.drawnMaxPrice - before.drawnMinPrice))
        << "the ladder toggle keeps the vertical span";
}
INSTANTIATE_TEST_SUITE_P(TpoAndVolumeProfile, LadderShellGpuPrimary, testing::Values(2, 3),
                         [](const testing::TestParamInfo<int>& info) { return info.param == 2 ? "Tpo" : "VolumeProfile"; });

// Short price labels (whole dollars at a wide price span) measure a price axis narrower
// than the corner's P/L/M buttons: the column widens to hold them, inside the corner.
TEST_F(LadderShellGpu, TheCornerButtonsFitInsideTheAxisColumnAtANarrowAxis) {
    heatmap::HeatmapChartSettings settings;
    settings.showLabels = false;
    ugr->setHeatmapChartSettings(settings, true); // auto tick: a wide span is allowed
    const int64_t viewLo = epoch + 2 * kHourMs;
    ugr->view()->setViewport(viewLo, viewLo + 10 * minute, 60'000, 140'000);
    auto *buttons = shell->findChild<QQuickItem *>("axisCornerButtons");
    auto *axis = shell->findChild<QQuickItem *>("priceAxisControl");
    ASSERT_TRUE(buttons && axis);
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 5000 && ugr->priceAxisWidthPx() >= buttons->implicitWidth() + 6) render(1);
    ASSERT_LT(ugr->priceAxisWidthPx(), buttons->implicitWidth() + 6) << "the labels never measured narrow";
    render(1);
    const QRectF row = buttons->mapRectToItem(shell.get(), QRectF(0, 0, buttons->width(), buttons->height()));
    const QRectF column = axis->mapRectToItem(shell.get(), QRectF(0, 0, axis->width(), axis->height()));
    EXPECT_DOUBLE_EQ(column.width(), buttons->implicitWidth() + 6);
    EXPECT_DOUBLE_EQ(column.right(), shell->width());
    EXPECT_DOUBLE_EQ(row.left(), column.left() + 3) << "inside the corner, under the axis";
    EXPECT_DOUBLE_EQ(row.right(), column.right() - 3);
    EXPECT_DOUBLE_EQ(ugr->x() + ugr->width() + ugr->layers()->ladderWidthPx(), column.left())
        << "the plot gives up the extra width";
}

// The replica as production feeds it (RemoteGridDataSource, MainWindowGPU's forwarding):
// a disconnect clears the replica and the ladder withdraws at the next frame, with an
// unchanged viewport and no further delta.
TEST_F(LadderShellGpu, ADisconnectWithdrawsTheBars) {
    RemoteGridDataSource source("127.0.0.1", "1");
    auto *client = source.streamClient();
    const auto deliver = [&] { QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall); };
    QObject::connect(&source, &IGridDataSource::liveOrderBookUpdated, ugr,
                     [&](const QString &symbol, const std::vector<BookDelta> &) {
                         ugr->setLiveBook(source.getDirectLiveOrderBook(symbol.toStdString()));
                     });
    client->connected(); deliver();
    source.subscribe("BTC-USD");
    client->subscriptionAcknowledged("BTC-USD"); deliver();
    const auto generation = client->bookDeliveryGeneration("BTC-USD");
    client->snapshotReceived("BTC-USD", {{100'003.5, 2}}, {{100'008.0, 3}}, 0.1, generation, "ready", 1); deliver();
    ASSERT_TRUE(waitForBars()) << "the ladder never drew " << error.toStdString();
    QTest::qWait(3 * chart::BookLadderFeed::kIntervalMs); // the feed's timer drains
    render(2);
    ASSERT_GT(barPixels(), 0);
    const auto version = ugr->getViewState()->getViewportVersion();
    client->disconnected(); deliver();
    render(1);
    EXPECT_EQ(ugr->getViewState()->getViewportVersion(), version) << "no camera change triggered it";
    EXPECT_EQ(barPixels(), 0) << "no stale bars after the replica was cleared";
}

// The label request retry: repeated no-result failures double the
// delay up to 30 s; a result resets it.
TEST(ChartLabelRetry, BackoffDoublesToTheCapAndResetsAfterAResult) {
    heatmap::gpu::LabelRetryPolicy retry;
    std::vector<int> delays{retry.delayMs()};
    for (int i = 0; i < 7; ++i) {
        retry.failed();
        delays.push_back(retry.delayMs());
    }
    EXPECT_EQ(delays, (std::vector<int>{2000, 4000, 8000, 16000, 30000, 30000, 30000, 30000}));
    retry.succeeded();
    EXPECT_EQ(retry.delayMs(), 2000);
    retry.failed();
    EXPECT_EQ(retry.delayMs(), 4000);
}

// --------------------------------------------------- range slider and menu
class ChartControls : public testing::Test {
protected:
    TempStore t;
    std::unique_ptr<HeatmapSettingsModel> model = std::make_unique<HeatmapSettingsModel>(t.store, "main", t.config);
    std::unique_ptr<HeatmapChartControls> controls = std::make_unique<HeatmapChartControls>(model.get());
    std::unique_ptr<TopToolbar> toolbar = std::make_unique<TopToolbar>();
    void SetUp() override {
        model->selectSymbol("BTC-USD");
        controls->setToolbar(toolbar.get());
        toolbar->resize(2400, 40);
        toolbar->show();
        QCoreApplication::processEvents();
    }
};

// A drag on the range slider applies process-only while it moves and persists on
// release; the model drives the handles otherwise.
TEST_F(ChartControls, RangeSliderDragAppliesLiveAndPersistsOnRelease) {
    auto *slider = toolbar->rangeSlider();
    ASSERT_TRUE(slider->isVisible());
    const double before = model->settings().sensitivityMin;
    const QPoint low(int(slider->xOf(slider->low())), slider->height() / 2);
    QTest::mousePress(slider, Qt::LeftButton, {}, low);
    QMouseEvent move(QEvent::MouseMove, QPointF(low + QPoint(30, 0)), slider->mapToGlobal(QPointF(low + QPoint(30, 0))),
                     Qt::NoButton, Qt::LeftButton, {});
    QApplication::sendEvent(slider, &move);
    EXPECT_GT(model->settings().sensitivityMin, before) << "applied while dragging";
    EXPECT_FALSE(t.reloadSensitivity("BTC-USD")) << "not persisted while dragging";
    QTest::mouseRelease(slider, Qt::LeftButton, {}, low + QPoint(30, 0));
    const double after = model->settings().sensitivityMin;
    EXPECT_GT(after, before);
    ASSERT_TRUE(t.reloadSensitivity("BTC-USD"));
    EXPECT_EQ(t.reloadSensitivity("BTC-USD")->min, after) << "persisted on release";
    EXPECT_FALSE(t.settings.contains("heatmap/main/sensitivityMin"));
    EXPECT_FALSE(t.settings.contains("heatmap/main/sensitivityMax"));
    EXPECT_LT(model->settings().sensitivityMin, model->settings().sensitivityMax);
    // The model (API, dialog) moves the handles.
    ASSERT_TRUE(model->apply({{"sensitivityMin", 0.2}, {"sensitivityMax", 20.0}}).isEmpty());
    EXPECT_DOUBLE_EQ(slider->low(), 0.2);
    EXPECT_DOUBLE_EQ(slider->high(), 20.0);
    EXPECT_TRUE(toolbar->rangeLabel()->text().contains(QStringLiteral("0.2 \u2013 20")));
}

// The low handle never passes the high one, and the ends always contain both.
TEST_F(ChartControls, RangeSliderKeepsLowBelowHigh) {
    auto *slider = toolbar->rangeSlider();
    slider->setDomain(0.01, 100);
    const QPoint low(int(slider->xOf(slider->low())), slider->height() / 2);
    QTest::mousePress(slider, Qt::LeftButton, {}, low);
    QTest::mouseRelease(slider, Qt::LeftButton, {}, QPoint(slider->width() - 1, slider->height() / 2));
    EXPECT_LT(model->settings().sensitivityMin, model->settings().sensitivityMax);
    EXPECT_GE(model->settings().sensitivityMax / model->settings().sensitivityMin, 1.0);
    ASSERT_TRUE(model->apply({{"sensitivityMin", 1e-6}, {"sensitivityMax", 1e6}}).isEmpty());
    EXPECT_LE(slider->endLo(), 1e-6);
    EXPECT_GE(slider->endHi(), 1e6);
}

TEST_F(ChartControls, RangeSliderKeyboardEditsBaseAssetValuesAndPersists) {
    auto *slider = toolbar->rangeSlider();
    toolbar->setBaseAssetSymbol("ETH-USD");
    EXPECT_TRUE(slider->toolTip().contains("ETH per cell"));
    EXPECT_TRUE(toolbar->rangeLabel()->text().endsWith(" ETH"));
    EXPECT_EQ(slider->focusPolicy(), Qt::StrongFocus);
    QSignalSpy edits(slider, &LiquidityRangeSlider::rangeEdited);
    const double before = slider->low();
    slider->setFocus();
    QTest::keyClick(slider, Qt::Key_Home);
    QTest::keyClick(slider, Qt::Key_Right);
    ASSERT_EQ(edits.size(), 1);
    EXPECT_GT(slider->low(), before);
    EXPECT_TRUE(edits.at(0).at(2).toBool());
    ASSERT_TRUE(t.reloadSensitivity("BTC-USD"));
    EXPECT_EQ(t.reloadSensitivity("BTC-USD")->min, slider->low());
    const double highBefore = slider->high();
    QTest::keyClick(slider, Qt::Key_End);
    QTest::keyClick(slider, Qt::Key_Left);
    EXPECT_LT(slider->high(), highBefore);
    EXPECT_GE(slider->high() / slider->low(), LiquidityRangeSlider::kMinRatio);
}

TEST_F(ChartControls, RangeSliderKeepsItsDragDomainWhileDataChanges) {
    auto *slider = toolbar->rangeSlider();
    slider->setDomain(0.01, 100);
    const double lo = slider->endLo(), hi = slider->endHi();
    const QPoint handle(int(slider->xOf(slider->low())), slider->height() / 2);
    QTest::mousePress(slider, Qt::LeftButton, {}, handle);
    slider->setDomain(1e-6, 1e6);
    EXPECT_DOUBLE_EQ(slider->endLo(), lo);
    EXPECT_DOUBLE_EQ(slider->endHi(), hi);
    QTest::mouseRelease(slider, Qt::LeftButton, {}, handle + QPoint(8, 0));
    EXPECT_LE(slider->endLo(), 1e-6);
    EXPECT_GE(slider->endHi(), 1e6);
}

TEST_F(ChartControls, HiddenComboSubmenusRoundTripInlineAndChartState) {
    UnifiedGridRenderer renderer;
    renderer.layers()->setTpoEnabled(true);
    controls->setRenderer(&renderer);
    toolbar->resize(280, 44);
    QTest::qWait(20);
    ASSERT_FALSE(toolbar->chartTypeCombo()->isVisible());
    ASSERT_FALSE(toolbar->tpoSessionCombo()->isVisible());
    QSignalSpy styles(toolbar.get(), &TopToolbar::chartTypeSelected);
    QSignalSpy sessions(toolbar.get(), &TopToolbar::tpoSessionSelected);
    useOverflow(*toolbar, [&](QMenu *menu) {
        ASSERT_NE(menu, toolbar->controlsMenu()) << "choose the hidden control from the extension, not the complete keyboard menu";
        auto *stylesMenu = menu->findChild<QMenu *>("controlsCandleStyles");
        ASSERT_TRUE(stylesMenu);
        EXPECT_TRUE(stylesMenu->actions()[toolbar->chartTypeCombo()->currentIndex()]->isChecked());
        clickSubmenuEntry(menu, stylesMenu, stylesMenu->actions()[1]);
    });
    EXPECT_EQ(styles.size(), 1);
    EXPECT_EQ(toolbar->chartTypeCombo()->currentIndex(), 1);
    EXPECT_EQ(renderer.candles()->candleStyle(), 1);
    useOverflow(*toolbar, [&](QMenu *menu) {
        auto *sessionsMenu = menu->findChild<QMenu *>("controlsTpoSession");
        ASSERT_TRUE(sessionsMenu);
        clickSubmenuEntry(menu, sessionsMenu, sessionsMenu->actions()[1]);
    });
    EXPECT_EQ(sessions.size(), 1);
    EXPECT_EQ(toolbar->tpoSessionCombo()->currentData().toInt(), 1);
    EXPECT_EQ(renderer.tpo()->tpoSessionType(), 1);
    toolbar->chartTypeCombo()->setCurrentIndex(2);
    EXPECT_EQ(renderer.candles()->candleStyle(), 2);
    toolbar->tpoSessionCombo()->setCurrentIndex(2);
    emit toolbar->tpoSessionCombo()->activated(2);
    EXPECT_EQ(renderer.tpo()->tpoSessionType(), 2);
    useOverflow(*toolbar, [&](QMenu *menu) {
        EXPECT_TRUE(menu->findChild<QMenu *>("controlsCandleStyles")->actions()[2]->isChecked());
        EXPECT_TRUE(menu->findChild<QMenu *>("controlsTpoSession")->actions()[2]->isChecked());
    });
    renderer.candles()->setCandleStyle(0);
    renderer.tpo()->setTpoSessionType(4);
    controls->syncNow();
    useOverflow(*toolbar, [&](QMenu *menu) {
        EXPECT_EQ(toolbar->chartTypeCombo()->currentIndex(), 0);
        EXPECT_EQ(toolbar->tpoSessionCombo()->currentData().toInt(), 4);
        EXPECT_TRUE(menu->findChild<QMenu *>("controlsCandleStyles")->actions()[0]->isChecked());
        EXPECT_TRUE(menu->findChild<QMenu *>("controlsTpoSession")->actions()[4]->isChecked());
    });
}

TEST_F(ChartControls, OverflowSlidersDragAndShareInlineAndChartState) {
    toolbar->resize(280, 44);
    QTest::qWait(20);
    QSignalSpy ranges(toolbar.get(), &TopToolbar::liquidityRangeEdited);
    useOverflow(*toolbar, [&](QMenu *menu) {
        QPointer<LiquidityRangeSlider> slider = menu->findChild<LiquidityRangeSlider *>("overflowRangeSlider");
        auto *label = menu->findChild<QLabel *>("overflowRangeLabel");
        ASSERT_TRUE(slider && label);
        EXPECT_TRUE(menu->findChildren<QDoubleSpinBox *>().isEmpty());
        EXPECT_EQ(slider->size(), toolbar->rangeSlider()->size());
        EXPECT_EQ(label->text(), toolbar->rangeLabel()->text());
        EXPECT_DOUBLE_EQ(slider->low(), toolbar->rangeSlider()->low());
        EXPECT_DOUBLE_EQ(slider->high(), toolbar->rangeSlider()->high());
        EXPECT_DOUBLE_EQ(slider->endLo(), toolbar->rangeSlider()->endLo());
        EXPECT_DOUBLE_EQ(slider->endHi(), toolbar->rangeSlider()->endHi());
        const auto previous = t.reloadSensitivity("BTC-USD");
        const QPoint start(int(slider->xOf(slider->low())), slider->height() / 2);
        const QPoint target = start + QPoint(30, 0);
        QTest::mousePress(slider, Qt::LeftButton, {}, start);
        ASSERT_TRUE(slider->dragging());
        QMouseEvent move(QEvent::MouseMove, QPointF(target), slider->mapToGlobal(QPointF(target)),
                         Qt::NoButton, Qt::LeftButton, {});
        QApplication::sendEvent(slider, &move);
        QTest::qWait(20);
        ASSERT_TRUE(slider) << "fit updates during a live drag must keep the editor";
        EXPECT_TRUE(menu->isVisible()) << "the QWidgetAction must allow mouse dragging";
        EXPECT_GT(model->settings().sensitivityMin, previous ? previous->min : 0.05);
        EXPECT_EQ(bool(t.reloadSensitivity("BTC-USD")), bool(previous)) << "drag is process-only until release";
        EXPECT_DOUBLE_EQ(toolbar->rangeSlider()->low(), slider->low());
        EXPECT_EQ(label->text(), toolbar->rangeLabel()->text());
        QTest::mouseRelease(slider, Qt::LeftButton, {}, target);
        EXPECT_FALSE(slider->dragging());
        EXPECT_TRUE(menu->isVisible());
        ASSERT_FALSE(ranges.isEmpty());
        EXPECT_TRUE(ranges.last()[2].toBool());
        ASSERT_TRUE(t.reloadSensitivity("BTC-USD"));
        EXPECT_DOUBLE_EQ(t.reloadSensitivity("BTC-USD")->min, slider->low());
        const int edits = ranges.size();
        ASSERT_TRUE(model->apply({{"sensitivityMin", 0.3}, {"sensitivityMax", 30.0}}).isEmpty());
        EXPECT_DOUBLE_EQ(slider->low(), 0.3);
        EXPECT_DOUBLE_EQ(slider->high(), 30);
        EXPECT_EQ(label->text(), toolbar->rangeLabel()->text());
        EXPECT_EQ(ranges.size(), edits) << "model synchronization must not emit user edits";
        toolbar->rangeSlider()->setValues(0.4, 40);
        emit toolbar->rangeSlider()->rangeEdited(0.4, 40, true);
        EXPECT_DOUBLE_EQ(slider->low(), 0.4);
        EXPECT_DOUBLE_EQ(slider->high(), 40);
        EXPECT_DOUBLE_EQ(model->settings().sensitivityMin, 0.4);
        ASSERT_TRUE(t.reloadSensitivity("BTC-USD"));
        EXPECT_DOUBLE_EQ(t.reloadSensitivity("BTC-USD")->max, 40);
        toolbar->setBaseAssetSymbol("ETH-USD");
        EXPECT_EQ(label->text(), toolbar->rangeLabel()->text());
        EXPECT_TRUE(label->text().endsWith(" ETH"));
        EXPECT_TRUE(slider->toolTip().contains("ETH per cell"));
    });
}

TEST_F(ChartControls, GearMovedCommandsSurviveHostRebuildWithoutVisibleDuplicates) {
    HeatmapChartControls::MenuHooks hooks;
    int saves = 0;
    hooks.saveLayout = [&] { ++saves; };
    hooks.restoreLayout = [] {};
    hooks.screenshot = [] {};
    for (int pass = 0; pass < 2; ++pass) {
        controls->setMenuHooks(hooks);
        emit toolbar->chartMenu()->aboutToShow();
        const auto entries = menuEntries(toolbar->chartMenu());
        EXPECT_EQ(entries.count("Layouts"), 1);
        EXPECT_EQ(entries.count("Quick Search"), 1);
        EXPECT_EQ(entries.count("Screenshot"), 1);
        EXPECT_FALSE(entries.contains("Save chart screenshot"));
        auto *layouts = menuAction(toolbar->chartMenu(), "chartLayoutsAction");
        ASSERT_TRUE(layouts);
        ASSERT_TRUE(layouts->menu());
        EXPECT_TRUE(menuAction(layouts->menu(), "chartMenuSaveLayout")->isEnabled());
        useGear(*toolbar, [&](QMenu *menu) {
            menu->setActiveAction(layouts);
            QTest::keyClick(menu, Qt::Key_Right);
            ASSERT_TRUE(layouts->menu()->isVisible());
            auto *save = menuAction(layouts->menu(), "chartMenuSaveLayout");
            layouts->menu()->setActiveAction(save);
            QTest::keyClick(layouts->menu(), Qt::Key_Return);
        });
        EXPECT_EQ(saves, pass + 1);
        QSignalSpy shots(toolbar.get(), &TopToolbar::screenshotRequested);
        useGear(*toolbar, [&](QMenu *menu) {
            auto *shot = menuAction(menu, "chartScreenshotAction");
            ASSERT_TRUE(shot);
            QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(shot).center());
        });
        EXPECT_EQ(shots.size(), 1);
        for (auto *action : toolbar->actions()) {
            auto *button = qobject_cast<QToolButton *>(toolbar->widgetForAction(action));
            if (button && button->defaultAction()) EXPECT_FALSE(entries.contains(button->defaultAction()->text()));
        }
    }
}

TEST_F(ChartControls, CompleteKeyboardMenuSharesPersistedLabelsAndRebuiltLayoutHooks) {
    UnifiedGridRenderer renderer;
    controls->setRenderer(&renderer);
    toolbar->resize(480, 44);
    QTest::qWait(20);
    int saved = 0, restored = 0;
    for (int pass = 0; pass < 2; ++pass) {
        HeatmapChartControls::MenuHooks hooks;
        hooks.saveLayout = [&] { ++saved; };
        hooks.restoreLayout = [&] { ++restored; };
        controls->setMenuHooks(hooks); // destroys/rebuilds the gear's owned actions
        useCompleteMenu(*toolbar, [&](QMenu *menu) {
            auto *layouts = menu->findChild<QMenu *>("controlsLayouts");
            auto *save = menuAction(menu, "chartMenuSaveLayout");
            EXPECT_EQ(save, menuAction(toolbar->chartMenu(), "chartMenuSaveLayout"));
            clickSubmenuEntry(menu, layouts, save);
        });
        EXPECT_EQ(saved, pass + 1);
        useCompleteMenu(*toolbar, [&](QMenu *menu) {
            auto *layouts = menu->findChild<QMenu *>("controlsLayouts");
            clickSubmenuEntry(menu, layouts, menuAction(menu, "chartMenuRestoreLayout"));
        });
        EXPECT_EQ(restored, pass + 1);
        const bool before = model->settings().showLabels;
        useCompleteMenu(*toolbar, [&](QMenu *menu) {
            auto *labels = menu->findChild<QMenu *>("controlsLabels");
            auto *toggle = menuAction(menu, "chartMenuLabels");
            EXPECT_EQ(toggle, menuAction(toolbar->chartMenu(), "chartMenuLabels"));
            EXPECT_EQ(toggle->isChecked(), before);
            clickSubmenuEntry(menu, labels, toggle);
        });
        EXPECT_EQ(model->settings().showLabels, !before);
        EXPECT_EQ(t.reload().showLabels, !before);
        useCompleteMenu(*toolbar, [&](QMenu *menu) {
            auto *labels = menu->findChild<QMenu *>("controlsLabels");
            menu->setActiveAction(labels->menuAction());
            QTest::keyClick(menu, Qt::Key_Right);
            auto *currency = toolbar->chartMenu()->findChild<QMenu *>("chartMenuCurrency");
            clickSubmenuEntry(labels, currency, menuAction(menu, pass ? "chartMenuCurrencyAsset" : "chartMenuCurrencyUsd"));
        });
        EXPECT_EQ(model->settings().labelCurrency, pass ? "asset" : "usd");
        EXPECT_EQ(t.reload().labelCurrency, model->settings().labelCurrency);
        useCompleteMenu(*toolbar, [&](QMenu *menu) {
            auto *labels = menu->findChild<QMenu *>("controlsLabels");
            menu->setActiveAction(labels->menuAction());
            QTest::keyClick(menu, Qt::Key_Right);
            auto *sizes = toolbar->chartMenu()->findChild<QMenu *>("chartMenuLabelSize");
            clickSubmenuEntry(labels, sizes, sizes->actions().last());
        });
        EXPECT_EQ(t.reload().textMinPx, model->settings().textMinPx);
        EXPECT_EQ(t.reload().textMaxPx, model->settings().textMaxPx);
    }
    toolbar->resize(1920, 44);
    QTest::qWait(20);
    EXPECT_FALSE(toolbar->controlsButton()->isVisible());
    EXPECT_EQ(toolbar->labelsButton()->isChecked(), model->settings().showLabels);
    EXPECT_EQ(toolbar->liquidityModeCombo()->currentIndex(), model->settings().labelCurrency == "usd" ? 1 : 0);
}

TEST_F(ChartControls, CandleStyleMenuAndComboReachTheExistingRenderer) {
    UnifiedGridRenderer renderer;
    controls->setRenderer(&renderer);
    toolbar->chartTypeCombo()->setCurrentIndex(1);
    EXPECT_EQ(renderer.candles()->candleStyle(), 1);
    auto *styles = toolbar->controlsMenu()->findChild<QMenu *>("controlsCandleStyles");
    ASSERT_TRUE(styles);
    styles->actions().at(2)->trigger();
    EXPECT_EQ(renderer.candles()->candleStyle(), 2);
    EXPECT_EQ(toolbar->chartTypeCombo()->currentIndex(), 2);
    renderer.candles()->setCandleStyle(0);
    QCoreApplication::processEvents();
    EXPECT_EQ(toolbar->chartTypeCombo()->currentIndex(), 0);
    controls->setRenderer(nullptr);
    emit toolbar->controlsMenu()->aboutToShow();
    EXPECT_FALSE(styles->menuAction()->isEnabled());
    EXPECT_FALSE(toolbar->chartTypeCombo()->isEnabled());
}

TEST_F(ChartControls, GearPaletteAndLayoutActionsPersistAndUseHostHooks) {
    int saves = 0, restores = 0, resets = 0;
    QString openedTab;
    HeatmapChartControls::MenuHooks hooks;
    hooks.saveLayout = [&] { ++saves; };
    hooks.restoreLayout = [&] { ++restores; };
    hooks.resetLayout = [&] { ++resets; };
    hooks.openSettings = [&](const QString &tab) { openedTab = tab; };
    controls->setMenuHooks(hooks);
    auto *gear = toolbar->chartMenu();
    EXPECT_EQ(gear->findChildren<QMenu *>("chartMenuLayouts").size(), 1) << "rebuilt menus discard old submenus";
    menuAction(gear, "chartMenuSaveLayout")->trigger();
    menuAction(gear, "chartMenuRestoreLayout")->trigger();
    menuAction(gear, "chartMenuResetLayout")->trigger();
    EXPECT_EQ(saves, 1);
    EXPECT_EQ(restores, 1);
    EXPECT_EQ(resets, 1);
    menuAction(gear, "chartMenuPalettePreset", 1)->trigger();
    EXPECT_EQ(model->settings().palettePreset, "Fire");
    EXPECT_EQ(t.reload().palettePreset, "Fire");
    emit gear->aboutToShow();
    EXPECT_TRUE(menuAction(gear, "chartMenuPalettePreset", 1)->isChecked());
    menuAction(gear, "chartMenuDebugSettings")->trigger();
    EXPECT_EQ(openedTab, "Debug");
}

// The chart settings menu: one entry point; every entry round-trips through the
// settings model (persisted), and the model's changes show in the menu.
TEST_F(ChartControls, ChartMenuRoundTripsTheLabelSettings) {
    int opened = 0, shots = 0;
    QString tab;
    HeatmapChartControls::MenuHooks hooks;
    hooks.openSettings = [&](const QString &name) { ++opened; tab = name; };
    hooks.screenshot = [&] { ++shots; };
    controls->setMenuHooks(hooks);
    QMenu *menu = toolbar->chartMenu();
    ASSERT_TRUE(menu);
    EXPECT_EQ(toolbar->chartMenuButton()->menu(), menu);
    menuAction(menu, "chartMenuSettings")->trigger();
    EXPECT_EQ(opened, 1);
    EXPECT_EQ(tab, "Chart");
    menuAction(menu, "chartMenuScreenshot")->trigger();
    EXPECT_EQ(shots, 1);
    EXPECT_FALSE(menuAction(menu, "chartMenuSaveLayout")->isEnabled()) << "no hook, disabled";

    // The menu shows the model (labels on, USD, the small size by default).
    EXPECT_TRUE(menuAction(menu, "chartMenuLabels")->isChecked());
    EXPECT_TRUE(menuAction(menu, "chartMenuCurrencyUsd")->isChecked());
    EXPECT_TRUE(menuAction(menu, "chartMenuLabelSizePreset", 1)->isChecked()) << "the default 13-18 px";
    // Labels off, asset currency, the large size: model and store.
    menuAction(menu, "chartMenuLabels")->trigger();
    emit menu->aboutToShow();
    EXPECT_FALSE(menuAction(menu, "chartMenuLabels")->isChecked());
    menuAction(menu, "chartMenuCurrencyAsset")->trigger();
    menuAction(menu, "chartMenuLabelSizePreset", 2)->trigger();
    const auto &s = model->settings();
    EXPECT_FALSE(s.showLabels);
    EXPECT_EQ(s.labelCurrency, "asset");
    EXPECT_EQ(s.textMinPx, 16);
    EXPECT_EQ(s.textMaxPx, 22);
    const auto saved = t.reload();
    EXPECT_FALSE(saved.showLabels);
    EXPECT_EQ(saved.labelCurrency, "asset");
    EXPECT_EQ(saved.textMaxPx, 22);
    // The toolbar shows them.
    EXPECT_FALSE(toolbar->labelsButton()->isChecked());
    EXPECT_EQ(toolbar->liquidityModeCombo()->currentText(), "Asset");

    // The other way: an API-style patch shows in the menu and the toolbar.
    ASSERT_TRUE(model->apply({{"showLabels", true}, {"labelCurrency", "usd"}, {"textMinPx", 13.0}, {"textMaxPx", 18.0}})
                    .isEmpty());
    emit menu->aboutToShow();
    EXPECT_TRUE(menuAction(menu, "chartMenuLabels")->isChecked());
    EXPECT_TRUE(menuAction(menu, "chartMenuCurrencyUsd")->isChecked());
    EXPECT_FALSE(menuAction(menu, "chartMenuCurrencyAsset")->isChecked());
    EXPECT_TRUE(menuAction(menu, "chartMenuLabelSizePreset", 1)->isChecked());
    EXPECT_TRUE(toolbar->labelsButton()->isChecked());
    EXPECT_EQ(toolbar->liquidityModeCombo()->currentText(), "USD");
    // Appearance edits now live in the gear, reachable at narrow widths.
    menuAction(menu, "chartMenuLabels")->trigger();
    EXPECT_FALSE(model->settings().showLabels);
    menuAction(menu, "chartMenuCurrencyAsset")->trigger();
    EXPECT_EQ(model->settings().labelCurrency, "asset");
}

// MENU-2: one gear entry opens the settings dialog (it was two names for one
// dialog on different tabs).
TEST_F(ChartControls, GearHasOneSettingsDialogEntry) {
    QStringList opened;
    HeatmapChartControls::MenuHooks hooks;
    hooks.openSettings = [&](const QString &tab) { opened << tab; };
    controls->setMenuHooks(hooks);
    emit toolbar->chartMenu()->aboutToShow();
    const auto entries = menuEntries(toolbar->chartMenu());
    EXPECT_EQ(entries.filter(QRegularExpression("settings\\.\\.\\.$", QRegularExpression::CaseInsensitiveOption)),
              QStringList{"Chart settings..."});
    for (auto *action : toolbar->chartMenu()->actions())
        if (!action->menu() && !action->isSeparator() && action->text().endsWith("settings...")) action->trigger();
    EXPECT_EQ(opened, QStringList{"Chart"});
}

// MENU-4: each overlay switch sits in one group with its parameters, set apart
// by a separator on both sides.
TEST_F(ChartControls, GearGroupsEachOverlaySwitchWithItsParameters) {
    controls->setMenuHooks({});
    emit toolbar->chartMenu()->aboutToShow();
    QList<QAction *> shown;
    for (auto *action : toolbar->chartMenu()->actions()) if (action->isVisible()) shown << action;
    auto at = [&](const QString &name) {
        for (int i = 0; i < shown.size(); ++i)
            if (shown[i]->objectName() == name || (shown[i]->menu() && shown[i]->menu()->objectName() == name)) return i;
        ADD_FAILURE() << "no gear entry " << name.toStdString();
        return -1;
    };
    const std::vector<std::pair<const char *, QStringList>> groups{
        {"chartMenuTrades", {"chartMenuTradeSize"}},
        {"chartMenuLadder", {"chartMenuLadderWidth"}},
        {"chartMenuWallRadar", {"chartMenuWallMultiple"}},
        {"chartMenuLabels", {"chartMenuCurrency", "chartMenuLabelSize"}}};
    for (const auto &[toggle, parameters] : groups) {
        SCOPED_TRACE(toggle);
        const int i = at(toggle);
        ASSERT_GT(i, 0);
        EXPECT_TRUE(shown[i - 1]->isSeparator()) << "a group starts at its switch";
        for (int k = 0; k < parameters.size(); ++k) EXPECT_EQ(at(parameters[k]), i + 1 + k);
        const int end = i + 1 + int(parameters.size());
        ASSERT_LT(end, shown.size());
        EXPECT_TRUE(shown[end]->isSeparator()) << "the group ends after its parameters";
    }
}

// One renderer, so the Labels toggle is always in the gear menu (it was
// hidden in other chart modes), and the currency stays an appearance entry.
TEST_F(ChartControls, LabelsToggleAndCurrencyAreAlwaysInTheAppearanceMenu) {
    controls->syncNow();
    EXPECT_FALSE(toolbar->shownControls().liquidity) << "currency is secondary appearance, not primary-strip chrome";
    emit toolbar->chartMenu()->aboutToShow();
    auto* labels = menuAction(toolbar->chartMenu(), "chartMenuLabels");
    ASSERT_TRUE(labels);
    EXPECT_TRUE(labels->isVisible());
    auto* currency = toolbar->chartMenu()->findChild<QMenu*>("chartMenuCurrency");
    ASSERT_TRUE(currency);
    EXPECT_TRUE(currency->menuAction()->isVisible());
    EXPECT_TRUE(currency->menuAction()->isEnabled());
    auto* asset = menuAction(currency, "chartMenuCurrencyAsset");
    auto* usd = menuAction(currency, "chartMenuCurrencyUsd");
    ASSERT_TRUE(asset && usd);
    asset->trigger();
    EXPECT_EQ(model->settings().labelCurrency, "asset");
    emit toolbar->chartMenu()->aboutToShow();
    EXPECT_TRUE(asset->isChecked());
    EXPECT_FALSE(usd->isChecked());
    usd->trigger();
    EXPECT_EQ(model->settings().labelCurrency, "usd");
    emit toolbar->chartMenu()->aboutToShow();
    EXPECT_TRUE(usd->isChecked());
    EXPECT_FALSE(asset->isChecked());
}

// The dialog's Chart tab edits the same keys, and follows the model.
TEST_F(ChartControls, DialogChartTabRoundTrip) {
    HeatmapSettingsDialog dialog(model.get(), nullptr);
    controls->setDialog(&dialog);
    EXPECT_EQ(dialog.tabs()->tabText(0), "Chart");
    auto *show = dialog.findChild<QCheckBox *>("showLabels");
    auto *currency = dialog.findChild<QComboBox *>("labelCurrency");
    auto *minPx = dialog.findChild<QSpinBox *>("textMinPx");
    auto *maxPx = dialog.findChild<QSpinBox *>("textMaxPx");
    ASSERT_TRUE(show && currency && minPx && maxPx);
    EXPECT_TRUE(show->isChecked());
    EXPECT_EQ(currency->currentData().toString(), "usd");
    show->setChecked(false);
    currency->setCurrentIndex(currency->findData("asset"));
    maxPx->setValue(20);
    minPx->setValue(16);
    EXPECT_FALSE(model->settings().showLabels);
    EXPECT_EQ(model->settings().labelCurrency, "asset");
    EXPECT_EQ(model->settings().textMinPx, 16);
    EXPECT_EQ(model->settings().textMaxPx, 20);
    EXPECT_EQ(t.reload().textMinPx, 16);
    ASSERT_TRUE(model->apply({{"showLabels", true}, {"textMaxPx", 24}}).isEmpty());
    EXPECT_TRUE(show->isChecked());
    EXPECT_EQ(maxPx->value(), 24);
    // A minimum above the maximum moves the maximum with it (never invalid).
    minPx->setValue(22);
    maxPx->setValue(18);
    EXPECT_LE(model->settings().textMinPx, model->settings().textMaxPx);
    // The padding edits its own key; the three sit in the Advanced group.
    auto *padPx = dialog.findChild<QSpinBox *>("textPadPx");
    ASSERT_TRUE(padPx);
    padPx->setValue(4);
    EXPECT_EQ(model->settings().textPadPx, 4);
    auto *advanced = dialog.findChild<QGroupBox *>("textRuleGroup");
    ASSERT_TRUE(advanced);
    EXPECT_EQ(advanced->title(), "Advanced");
    for (QWidget *w : {static_cast<QWidget *>(minPx), static_cast<QWidget *>(maxPx), static_cast<QWidget *>(padPx)})
        EXPECT_TRUE(advanced->isAncestorOf(w));
    // Reset Chart restores the defaults.
    dialog.findChild<QPushButton *>("resetChart")->click();
    EXPECT_EQ(model->settings().textMinPx, 13);
    EXPECT_EQ(model->settings().textMaxPx, 18);
    EXPECT_EQ(model->settings().textPadPx, 2);
    EXPECT_EQ(model->settings().labelCurrency, "usd");
}

// Patch validation of the new keys (Agent API heatmap/settings).
TEST_F(ChartControls, LabelSettingsAreValidated) {
    EXPECT_FALSE(model->apply({{"labelCurrency", "eur"}}).isEmpty());
    EXPECT_FALSE(model->apply({{"showLabels", 1}}).isEmpty());
    // The chart text rule: whole pixels, clamped to its limits, the largest never below the smallest.
    ASSERT_TRUE(model->apply({{"textMinPx", 2}, {"textMaxPx", 99}, {"textPadPx", -3}}).isEmpty());
    EXPECT_EQ(model->settings().textMinPx, 10); // clamped
    EXPECT_EQ(model->settings().textMaxPx, 32);
    EXPECT_EQ(model->settings().textPadPx, 0);
    ASSERT_TRUE(model->apply({{"textMinPx", 20}, {"textMaxPx", 14}, {"textPadPx", 30}}).isEmpty());
    EXPECT_EQ(model->settings().textMinPx, 20);
    EXPECT_EQ(model->settings().textMaxPx, 20);
    EXPECT_EQ(model->settings().textPadPx, 8);
    EXPECT_FALSE(model->apply({{"textMinPx", 13.5}}).isEmpty()) << "whole pixels only";
}

// ------------------------------------------------------------- GPU chart
QTemporaryDir *fixtureDir = nullptr;

class ChartLabels : public testing::Test {
protected:
    std::unique_ptr<lab::OffscreenQuick> scene;
    UnifiedGridRenderer *ugr = nullptr;
    QString error;
    QImage image;
    TempStore t;
    std::unique_ptr<HeatmapSettingsModel> model;
    std::unique_ptr<HeatmapChartControls> controls;
    std::unique_ptr<TopToolbar> toolbar;
    const int64_t viewLo = epoch + 2 * kHourMs;
    void SetUp() override {
        if (const QString why = lab::gpuUnavailableReason(); !why.isEmpty())
            GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
        scene = std::make_unique<lab::OffscreenQuick>();
        ASSERT_TRUE(scene->create(QSize(640, 320), &error)) << error.toStdString();
        scene->window()->setColor(Qt::black);
        ugr = new UnifiedGridRenderer(scene->window()->contentItem());
        ugr->setSize(QSizeF(640, 320));
        ugr->setHeatmapService(&lab::LabData::instance().service());
        ugr->setActiveSymbol("BTC-USD");
        ugr->view()->setTimeframe(int(minute));
        model = std::make_unique<HeatmapSettingsModel>(t.store, "main", t.config);
        ASSERT_TRUE(t.store.saveManualTick("BTC-USD", minute, 100));
        // Bright fixture colours (sizes 0.01..0.53), Manual $1, no crossfade unless a case asks.
        ASSERT_TRUE(model->apply({{"palettePreset", "Fire"}, {"sensitivityMin", 0.001},
                                  {"sensitivityMax", 1.0}, {"tickMode", "manual"}, {"manualTick", 100},
                                  {"crossfadeMs", 0}}, false)
                        .isEmpty());
        controls = std::make_unique<HeatmapChartControls>(model.get());
        toolbar = std::make_unique<TopToolbar>();
        controls->setToolbar(toolbar.get());
        controls->setRenderer(ugr);
        ASSERT_TRUE(layer().manualTickLocked());
        ASSERT_EQ(layer().manualTickUnits(), 100);
    }
    void TearDown() override {
        controls.reset();
        delete ugr;
        ugr = nullptr;
        if (scene) scene->renderFrame(&error);
        scene.reset();
    }
    heatmap::gpu::HeatmapGpuLayer &layer() const { return *ugr->gpuHeatmapLayer(); }
    // 10 minutes x $16 over 640 x 320: $1 cells of 64 x 20 px.
    void zoomIn(double priceLo = 100'000) { ugr->view()->setViewport(viewLo, viewLo + 10 * minute, priceLo, priceLo + 16); }
    // onFrame runs after every frame (invariants), done ends the pump.
    template <class Done, class OnFrame> bool pump(int ms, Done done, OnFrame onFrame) {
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
    template <class Done> bool pump(int ms, Done done) { return pump(ms, done, [] {}); }
    bool labelsDrawn() const { return !ugr->gpuLabelGlyphs().empty() && ugr->gpuLabelLayout().stats().labels > 0; }
    // Labels must belong to the drawn picture in every frame (plan section 3).
    void checkFrame() {
        const auto labels = layer().labelsForFrame();
        const auto &st = layer().tileStats();
        if (labels) {
            ASSERT_EQ(labels->key.tickUnits, st.drawnTickUnits.load());
            ASSERT_EQ(labels->key.tfMs, st.drawnTfMs.load());
            ASSERT_FALSE(st.crossfading.load());
        }
        if (!labels) ASSERT_TRUE(ugr->gpuLabelGlyphs().empty()) << "glyphs without a matched result";
        for (const auto &g : ugr->gpuLabelGlyphs()) {
            ASSERT_GE(g.rect.left(), 0.0);
            ASSERT_GE(g.rect.top(), 0.0);
            ASSERT_LE(g.rect.right(), 640.0);
            ASSERT_LE(g.rect.bottom(), 320.0);
        }
    }
    bool waitForLabels(int ms = 20'000) {
        return pump(ms, [&] { return labelsDrawn(); }, [&] { checkFrame(); });
    }
    heatmap::HeatmapCellQuery *query() const { return layer().controller()->cellQuery(); }
};

TEST_F(ChartLabels, LabelsDrawOnColouredCellsAtTheDrawnTick) {
    zoomIn();
    ASSERT_TRUE(waitForLabels()) << error.toStdString();
    const auto labels = layer().labelsForFrame();
    ASSERT_TRUE(labels);
    EXPECT_EQ(labels->key.tickUnits, 100);
    EXPECT_EQ(labels->key.tfMs, minute);
    const auto &stats = ugr->gpuLabelLayout().stats();
    EXPECT_GE(stats.sizePx, 13.0);
    EXPECT_LE(stats.sizePx, 18.0);
    EXPECT_EQ(stats.sizePx, std::floor(stats.sizePx)) << "whole logical pixels";
    // About the visible $1 x 1m cells (10 x 16), all coloured in the fixture's near band.
    EXPECT_GE(stats.labels, 100u);
    EXPECT_LE(stats.labels, 11u * 17u);
    // The request covered the view plus a margin, within the query's limit.
    const auto request = layer().postedLabelRequest();
    EXPECT_LE(uint64_t(request.columns) * request.rows, heatmap::gpu::HeatmapGpuLayer::kMaxLabelCells);
    EXPECT_LE(request.firstBucket, viewLo / minute);
    EXPECT_GE(request.firstBucket + int64_t(request.columns), (viewLo + 10 * minute) / minute);
    // The slider's ends follow the window's liquidity.
    pump(400, [] { return false; });
    const auto range = layer().liquidityRange();
    ASSERT_TRUE(range.valid);
    EXPECT_GT(range.lo, 0.0);
    EXPECT_LE(range.hi, 0.6);
    EXPECT_DOUBLE_EQ(toolbar->rangeSlider()->endHi(), std::max(range.hi, 1.0 * 1.25));
    // The low handle above every cell hides every label with the colour.
    ASSERT_TRUE(model->apply({{"sensitivityMin", 0.9}, {"sensitivityMax", 2.0}}, false).isEmpty());
    ASSERT_TRUE(pump(2000, [&] { return ugr->gpuLabelLayout().stats().labels == 0; }));
    // Labels off: none drawn (the request still runs for the slider's ends).
    ASSERT_TRUE(model->apply({{"sensitivityMin", 0.001}, {"sensitivityMax", 1.0}, {"showLabels", false}}, false).isEmpty());
    pump(300, [] { return false; });
    EXPECT_TRUE(ugr->gpuLabelGlyphs().empty());
    EXPECT_FALSE(layer().labelsForFrame());
}

// The gate: with more than kMaxLabelCells visible cells nothing is posted.
TEST_F(ChartLabels, ZoomedOutPostsNoLabelRequest) {
    ugr->view()->setViewport(viewLo, viewLo + 120 * minute, 99'900, 100'300); // 120 x 400 $1 cells
    const auto before = layer().labelCounters().posted;
    pump(1500, [] { return false; }, [&] { checkFrame(); });
    EXPECT_EQ(layer().labelCounters().posted, before);
    EXPECT_EQ(layer().postedLabelRequest().serial, 0u);
    EXPECT_TRUE(ugr->gpuLabelGlyphs().empty());
}

// Wall badges stay present when the heatmap's cell value labels toggle.
QStringList *gBadgeProbes = nullptr;
void captureBadgeProbe(QtMsgType, const QMessageLogContext &, const QString &message) {
    if (gBadgeProbes && message.startsWith(QLatin1String("[ladder.badges]"))) gBadgeProbes->append(message);
}
TEST_F(ChartLabels, WallBadgesRemainWhenCellLabelsToggle) {
    ASSERT_TRUE(sentinel::logging::probeEnabled("ladder.badges")) << "main enables the probe";
    QStringList probes;
    gBadgeProbes = &probes;
    const auto previous = qInstallMessageHandler(captureBadgeProbe);
    LiveOrderBook book("BTC-USD");
    book.initialize(99'900, 100'100, 0.01);
    std::vector<BookLevelUpdate> levels;
    for (int p = 100'000; p <= 100'007; ++p) levels.push_back({true, p + 0.5, p == 100'005 ? 10.0 : 1.0});
    for (int p = 100'008; p <= 100'015; ++p) levels.push_back({false, p + 0.5, 1.0});
    book.applyUpdates(levels, std::chrono::system_clock::now(), nullptr);
    ugr->layers()->setLadderEnabled(true);
    ugr->layers()->setWallRadarEnabled(true);
    ugr->setLiveBook(book);
    zoomIn();
    // One $1M wall badge (bin 100'005, 10x the near-touch median) in each label state.
    QString last; // the newest badge probe line, for a failure message
    const auto badge = [&](bool expectedLabels) {
        return pump(20'000, [&] {
            if (!probes.isEmpty()) last = probes.back();
            if (labelsDrawn() != expectedLabels) {
                probes.clear();
                return false;
            }
            for (const auto &line : probes)
                if (line.contains(QLatin1String(" rows=1 ")) && line.contains(QLatin1String(" pills=0 glyphs=3 ")))
                    return true;
            probes.clear();
            return false;
        });
    };
    const bool drawn = badge(true);
    ASSERT_TRUE(model->apply({{"showLabels", false}}, false).isEmpty());
    probes.clear();
    const bool hidden = badge(false);
    qInstallMessageHandler(previous);
    gBadgeProbes = nullptr;
    EXPECT_TRUE(drawn) << "no badge laid out while cell labels drew; last: " << last.toStdString();
    EXPECT_TRUE(hidden) << "no badge laid out after cell labels went off; last: " << last.toStdString();
}

// HeatmapCellQuery::cancel() drops its result without a signal: the chart must
// not keep drawing a held copy, and it asks again (retry with backoff).
TEST_F(ChartLabels, ACancelledQueryDrawsNoStaleLabelsAndRetries) {
    zoomIn();
    ASSERT_TRUE(waitForLabels()) << error.toStdString();
    auto *q = query();
    auto cancel = [&] {
        if (q->thread() == QThread::currentThread()) q->cancel();
        else QMetaObject::invokeMethod(q, [q] { q->cancel(); }, Qt::BlockingQueuedConnection);
        ASSERT_FALSE(q->latestLabels());
    };
    // A quiet chart: settled, labels drawn and no request for 20 frames.
    auto quiet = [&] {
        int frames = 0;
        uint64_t posted = layer().labelCounters().posted;
        return pump(20'000, [&] {
            frames = layer().settled() && layer().labelCounters().posted == posted && labelsDrawn() ? frames + 1 : 0;
            posted = layer().labelCounters().posted;
            return frames >= 20;
        });
    };
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        ASSERT_TRUE(quiet());
        const uint64_t drawnSerial = ugr->gpuLabelSerial(), posted = layer().labelCounters().posted;
        const uint64_t retries = layer().labelCounters().retries;
        ASSERT_GT(drawnSerial, 0u);
        cancel();
        // The very next frame never draws the cancelled result.
        ASSERT_TRUE(pump(1000, [] { return true; }));
        EXPECT_NE(ugr->gpuLabelSerial(), drawnSerial) << "no label drawn from a cancelled result";
        // They come back: by a new request (releasing the query's wants can republish
        // the SpanSet) or, with nothing else changing, by the retry.
        // Rendering can observe the worker's published result before the queued
        // labelsChanged handler resets the retry policy. Wait for that handler's
        // result for the current request, not just for drawable glyphs.
        ASSERT_TRUE(pump(30'000, [&] {
            const auto labels = q->latestLabels();
            return labelsDrawn() && ugr->gpuLabelSerial() > drawnSerial && labels &&
                   labels->key.serial == layer().labelCounters().lastPostedSerial &&
                   layer().labelRetryMs() == heatmap::gpu::HeatmapGpuLayer::kLabelRetryMs;
        }, [&] { checkFrame(); })) << error.toStdString();
        const bool retried = layer().labelCounters().retries > retries;
        if (layer().labelCounters().posted == posted + 1 && !retried) continue; // a version change re-posted
        if (retried) {
            EXPECT_GT(layer().labelCounters().retries, retries);
            // Four scheduled retries can reach the 30 s bound (2+4+8+16 s); more is a retry storm.
            EXPECT_LE(layer().labelCounters().retries, retries + 4);
            EXPECT_EQ(layer().labelRetryMs(), heatmap::gpu::HeatmapGpuLayer::kLabelRetryMs) << "reset after a result";
            return; // the retry path ran
        }
    }
    std::cout << "[note] every cancel was followed by a republished SpanSet; the retry ran: "
              << layer().labelCounters().retries << std::endl;
}

// Tick changes: a result of another tick never draws; during the crossfade none
// draws; the new tick's labels arrive.
TEST_F(ChartLabels, LabelsNeverDrawForAnotherTickOrDuringACrossfade) {
    ASSERT_TRUE(model->apply({{"crossfadeMs", 600}}, false).isEmpty());
    zoomIn();
    ASSERT_TRUE(waitForLabels()) << error.toStdString();
    ASSERT_TRUE(model->apply({{"tickMode", "manual"}, {"manualTick", 200}}, false).isEmpty());
    bool sawCrossfade = false;
    ASSERT_TRUE(pump(20'000, [&] {
        const auto labels = layer().labelsForFrame();
        return labels && labels->key.tickUnits == 200 && labelsDrawn();
    }, [&] {
        checkFrame();
        if (layer().tileStats().crossfading.load()) {
            sawCrossfade = true;
            EXPECT_TRUE(ugr->gpuLabelGlyphs().empty()) << "no labels during the crossfade";
        }
    })) << error.toStdString();
    EXPECT_TRUE(sawCrossfade);
    // The old tick's result is gone from use: the drawn tick is $2 now.
    EXPECT_EQ(layer().tileStats().drawnTickUnits.load(), 200);
}

// A symbol switch while a request is in flight: the old symbol's labels (and a
// result that lands after the switch) never draw on the new symbol's picture.
TEST_F(ChartLabels, ASymbolSwitchMidRequestDropsTheOldSymbolsLabels) {
    zoomIn();
    ASSERT_TRUE(waitForLabels()) << error.toStdString();
    const uint64_t oldSerial = layer().labelsForFrame()->key.serial;
    // A new window (a request in flight), then the switch in the same turn.
    zoomIn(100'004);
    pump(1, [] { return true; });
    ugr->setActiveSymbol("ETH-USD");
    EXPECT_FALSE(layer().labelsForFrame()) << "dropped at once, before any frame";
    pump(1500, [] { return false; }, [&] {
        checkFrame();
        EXPECT_TRUE(ugr->gpuLabelGlyphs().empty());
    });
    // Whatever the query holds now, only a request made after the switch may draw.
    if (const auto labels = layer().labelsForFrame()) EXPECT_GE(labels->key.serial, layer().labelCounters().epoch);
    // Back to BTC: only a request made after the switch draws.
    ugr->setActiveSymbol("BTC-USD");
    zoomIn();
    ASSERT_TRUE(waitForLabels()) << error.toStdString();
    EXPECT_GT(layer().labelsForFrame()->key.serial, oldSerial);
    EXPECT_GE(layer().labelsForFrame()->key.serial, layer().labelCounters().epoch);
}

// The toolbar follows the chart's layers (TPO hides the heatmap-only controls),
// and the appearance menu drives the model's label currency.
TEST_F(ChartLabels, ToolbarFollowsTheChartsLayers) {
    pump(300, [] { return false; });
    EXPECT_TRUE(toolbar->shownControls().rangeSlider);
    EXPECT_TRUE(toolbar->shownControls().tickSelector);
    EXPECT_FALSE(toolbar->shownControls().tpoSession);
    ugr->layers()->setTpoEnabled(true); // exclusive today: the heatmap goes off
    pump(300, [] { return false; });
    auto shown = toolbar->shownControls();
    EXPECT_TRUE(shown.tickSelector) << "a fixed slot (TB-3)";
    EXPECT_FALSE(toolbar->tickModeCombo()->isEnabled()) << "disabled while the heatmap and the footprint are off";
    EXPECT_FALSE(shown.rangeSlider);
    EXPECT_FALSE(shown.palette);
    EXPECT_FALSE(shown.liquidity);
    EXPECT_TRUE(shown.tpoSession);
    EXPECT_TRUE(shown.tpoLayout);
    // TPO controls drive the renderer and follow it.
    const int split = toolbar->tpoLayoutCombo()->findData("split");
    toolbar->tpoLayoutCombo()->setCurrentIndex(split);
    emit toolbar->tpoLayoutCombo()->activated(split);
    EXPECT_EQ(ugr->tpo()->tpoLayout().toStdString(), "split");
    ugr->tpo()->setTpoLayout("collapsed"); // the dialog or the API: tpoStyleChanged, normal event processing
    pump(100, [] { return false; });
    EXPECT_EQ(toolbar->tpoLayoutCombo()->currentData().toString(), "collapsed");
    ugr->layers()->setHeatmapEnabled(true);
    pump(300, [] { return false; });
    shown = toolbar->shownControls();
    EXPECT_TRUE(shown.tickSelector);
    EXPECT_TRUE(shown.rangeSlider);
    EXPECT_FALSE(shown.tpoSession);
    emit toolbar->chartMenu()->aboutToShow();
    EXPECT_TRUE(menuAction(toolbar->chartMenu(), "chartMenuLabels")->isVisible()) << "the Labels toggle is always shown";
    EXPECT_FALSE(shown.liquidity) << "appearance stays in the gear menu";
    auto *currency = toolbar->chartMenu()->findChild<QMenu *>("chartMenuCurrency");
    ASSERT_TRUE(currency);
    EXPECT_TRUE(currency->menuAction()->isVisible());
    EXPECT_TRUE(currency->menuAction()->isEnabled());
    auto *asset = menuAction(currency, "chartMenuCurrencyAsset");
    ASSERT_TRUE(asset && asset->isVisible() && asset->isEnabled());
    asset->trigger();
    EXPECT_EQ(model->settings().labelCurrency, "asset");
    EXPECT_EQ(layer().settings().labelCurrency, "asset") << "the GPU labels follow the model";
    emit toolbar->chartMenu()->aboutToShow();
    EXPECT_TRUE(asset->isChecked());
    ASSERT_TRUE(model->apply({{"labelCurrency", "usd"}}, false).isEmpty());
    EXPECT_EQ(layer().settings().labelCurrency, "usd");
    emit toolbar->chartMenu()->aboutToShow();
    EXPECT_TRUE(menuAction(currency, "chartMenuCurrencyUsd")->isChecked());
    EXPECT_FALSE(asset->isChecked());
}

// Renderer state changed elsewhere (Agent API, another surface) shows in the
// toolbar and the dialog through normal event processing (no explicit sync),
// without echoing back to the renderer.
TEST_F(ChartLabels, RendererBackedControlsFollowTheRendererThroughEvents) {
    HeatmapSettingsDialog dialog(model.get(), ugr);
    controls->setDialog(&dialog);
    pump(100, [] { return false; });
    QSignalSpy styleSignals(ugr->candles(), &chart::ChartLookSettings::candleStyleChanged);
    ugr->candles()->setCandleStyle(2);
    ugr->tpo()->setTpoLayout("split");
    pump(200, [] { return false; });
    EXPECT_EQ(dialog.findChild<QComboBox *>("candleStyle")->currentIndex(), 2);
    EXPECT_EQ(toolbar->chartTypeCombo()->currentIndex(), 2);
    EXPECT_EQ(toolbar->tpoLayoutCombo()->currentData().toString(), "split");
    EXPECT_EQ(dialog.findChild<QComboBox *>("tpoLayout")->currentData().toString(), "split");
    EXPECT_EQ(styleSignals.count(), 1) << "no echo from the controls back to the renderer";
    ugr->candles()->setCandleStyle(0);
    pump(200, [] { return false; });
    EXPECT_EQ(dialog.findChild<QComboBox *>("candleStyle")->currentIndex(), 0);
    EXPECT_EQ(toolbar->chartTypeCombo()->currentIndex(), 0);
}

// The crossfade's last frame lays labels out with the previous frame's
// "crossfading" flag (the node prepares after the layout), so it draws none; the
// node then stops asking for frames. The chart must request one more frame on its
// own (frames render ONLY when the scene asks: no update() from the test).
TEST_F(ChartLabels, LabelsReturnAfterACrossfadeOnAnIdleChart) {
    ASSERT_TRUE(model->apply({{"crossfadeMs", 300}}, false).isEmpty());
    zoomIn();
    ASSERT_TRUE(waitForLabels()) << error.toStdString();
    auto pumpOnRequest = [&](int ms, auto done) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < ms) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            if (scene->frameRequested()) {
                image = scene->renderFrame(&error);
                if (image.isNull()) return false;
                checkFrame();
            }
            if (done()) return true;
        }
        return false;
    };
    // Idle first: no frames are asked for.
    pumpOnRequest(500, [] { return false; });
    ASSERT_TRUE(model->apply({{"tickMode", "manual"}, {"manualTick", 200}}, false).isEmpty());
    bool faded = false;
    ASSERT_TRUE(pumpOnRequest(5000, [&] {
        faded = faded || layer().tileStats().crossfading.load();
        return faded && !layer().tileStats().crossfading.load();
    })) << "the crossfade ended";
    // After the fade's last frame, labels of the new tick appear with no outside
    // redraw, at once (an unrelated periodic frame about 2 s later must not be what
    // brings them back).
    ASSERT_TRUE(pumpOnRequest(1000, [&] {
        const auto labels = layer().labelsForFrame();
        return labels && labels->key.tickUnits == 200 && labelsDrawn() && ugr->gpuLabelSerial() == labels->key.serial;
    })) << "labels stayed hidden after the crossfade on an idle chart";
}

// Lifecycle: the settings dialog, the chart menu and the toolbar stay usable when
// the chart (renderer) is destroyed under them.
TEST_F(ChartLabels, DialogAndMenuSurviveTheRendererBeingDestroyed) {
    HeatmapSettingsDialog dialog(model.get(), ugr);
    controls->setDialog(&dialog);
    dialog.show();
    zoomIn();
    ASSERT_TRUE(waitForLabels()) << error.toStdString();
    delete ugr;
    ugr = nullptr;
    QCoreApplication::processEvents();
    // Every surface still edits the model; renderer-backed entries do nothing.
    dialog.findChild<QCheckBox *>("showLabels")->setChecked(false);
    EXPECT_FALSE(model->settings().showLabels);
    dialog.findChild<QComboBox *>("candleStyle")->setCurrentIndex(2);
    controls->syncNow();
    emit toolbar->chartMenu()->aboutToShow();
    menuAction(toolbar->chartMenu(), "chartMenuCandleStylePreset", 1)->trigger();
    EXPECT_FALSE(menuAction(toolbar->chartMenu(), "chartMenuCandleStylePreset", 1)->isEnabled()) << "no chart";
    emit toolbar->chartTypeCombo()->activated(2); // the toolbar's candle style with no chart
    menuAction(toolbar->chartMenu(), "chartMenuCurrencyAsset")->trigger();
    EXPECT_EQ(model->settings().labelCurrency, "asset");
    emit toolbar->tpoLayoutCombo()->activated(1);
    emit toolbar->rangeSlider()->rangeEdited(0.01, 2.0, true);
    EXPECT_DOUBLE_EQ(model->settings().sensitivityMax, 2.0);
    dialog.refreshFromRenderer();
    dialog.close();
}

// Every icon in resources/svg is drawn somewhere (as ":/svg/<name>" in GUI code or
// QML), and every .qrc under resources/ is built by CMake. A file nobody loads is
// dead weight that reads like a live icon set.
TEST(IconResources, EverySvgIsUsedAndEveryQrcIsBuilt) {
    const QString root = testpaths::qsource();
    auto readAll = [&](const QStringList& dirs, const QStringList& patterns) {
        QString text;
        for (const QString& dir : dirs) {
            QDirIterator it(root + "/" + dir, patterns, QDir::Files, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                QFile file(it.next());
                if (file.open(QIODevice::ReadOnly)) text += QString::fromUtf8(file.readAll()) + '\n';
            }
        }
        return text;
    };
    const QString code = readAll({"libs", "apps"}, {"*.cpp", "*.hpp", "*.h", "*.qml"});
    ASSERT_TRUE(code.contains(":/svg/chevron_down.svg")) << "source scan found no GUI code";
    QStringList unused;
    for (const QString& name : QDir(root + "/resources/svg").entryList({"*.svg"}, QDir::Files)) {
        if (!code.contains(":/svg/" + name)) unused << name;
    }
    EXPECT_TRUE(unused.isEmpty()) << "unused icons: " << qPrintable(unused.join(", "));
    QFile top(root + "/CMakeLists.txt");
    ASSERT_TRUE(top.open(QIODevice::ReadOnly));
    const QString cmake = QString::fromUtf8(top.readAll()) +
                          readAll({"libs", "apps", "tests", "cmake"}, {"CMakeLists.txt", "*.cmake"});
    QStringList unbuilt;
    QDirIterator qrc(root + "/resources", {"*.qrc"}, QDir::Files, QDirIterator::Subdirectories);
    while (qrc.hasNext()) {
        const QString name = QFileInfo(qrc.next()).fileName();
        if (!cmake.contains(name)) unbuilt << name;
    }
    EXPECT_TRUE(unbuilt.isEmpty()) << "resource files no target builds: " << qPrintable(unbuilt.join(", "));
}
} // namespace

int main(int argc, char **argv) {
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("SENTINEL_PROBES", "ladder.badges");
    QApplication app(argc, argv);
    QTemporaryDir settingsDir;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settingsDir.path());
    qmlRegisterModule("Sentinel", 1, 0);
    qmlRegisterType<UnifiedGridRenderer>("Sentinel", 1, 0, "UnifiedGridRenderer");
    qmlRegisterType<TimeAxisModel>("Sentinel", 1, 0, "TimeAxisModel");
    qmlRegisterType<PriceAxisModel>("Sentinel", 1, 0, "PriceAxisModel");
    qml_register_types_Sentinel_Charts();
    // Focus/toolbar tests need a real QQuickWindow but no GPU. Honor the
    // explicit software request in sandboxed focused runs before Qt fixes it.
    if (qEnvironmentVariable("QT_QUICK_BACKEND") == "software")
        QQuickWindow::setSceneGraphBackend(QStringLiteral("software"));
    else
        lab::selectQuickSceneGraph();
    Q_INIT_RESOURCE(sentinel_ui_fonts);
    Q_INIT_RESOURCE(sentinel_svg_resources);
    ThemeManager::instance().initializeDefaults();
    ThemeManager::instance().applyTheme("dark", &app);
    const QString fixtureFont = qEnvironmentVariable("SENTINEL_TOOLBAR_FONT");
    if (!fixtureFont.isEmpty()) {
        QSettings fixtureSettings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelGUI");
        fixtureSettings.setValue("ui/fontFamily", fixtureFont);
    }
    FontManager::instance().initialize(&app);
    ::testing::InitGoogleTest(&argc, argv);
    std::cout << "[sentinel] " << lab::describeRhi().toStdString() << std::endl;
    fixtureDir = new QTemporaryDir;
    writeRecording(*fixtureDir, 4 * 60);
    lab::LabData::configure(fixtureDir->path().toStdString(), epoch + 4 * kHourMs);
    return RUN_ALL_TESTS();
}

TEST(FootprintFlowFeed, CoalescesRearmsAndWithdrawsOnSymbolSwitch) {
    chart::FootprintCellsLayer layer;
    chart::FlowFeed feed(layer.mailbox());
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    frame.raster.valid = true; frame.raster.tick = 1;
    frame.raster.dpr = 1; frame.raster.tfMs = 1000; frame.raster.colPxF = 56; frame.raster.rowPxF = 12;
    frame.raster.widthDev = 56; frame.raster.heightDev = 120;
    frame.raster.drawnStartMs = 0; frame.raster.drawnEndMs = 1000;
    frame.raster.drawnMinPrice = 95; frame.raster.drawnMaxPrice = 105;
    QString symbol = "BTC-USD";
    int updates = 0;
    feed.setPorts({[&] { return frame; }, [&] { return symbol; }, [&] { ++updates; }});
    feed.setEnabled(true);
    auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol = symbol; batch->timeframeMs = 1000;
    auto& record = batch->bars.emplace_back();
    record.bar.startMs = 0; record.bar.timeframeMs = 1000;
    record.bar.nativeTick = 1; record.bar.baseScale = 100; record.bar.lowRow = 100;
    record.bar.rows = {{0, 100, 200}};
    record.bar.sellVol = 100; record.bar.buyVol = 200; record.bar.delta = 100;
    for (int i = 0; i < 10; ++i) feed.receive(batch);
    EXPECT_TRUE(feed.pending());
    EXPECT_EQ(updates, 0);
    QTest::qWait(100);
    EXPECT_EQ(updates, 1);
    auto current = std::make_unique<chart::FlowSnapshot>();
    ASSERT_TRUE(layer.mailbox().take(current));
    ASSERT_TRUE(current->valid); EXPECT_EQ(current->cellCount, 1);
    frame.raster.tick = 2;
    feed.onFrameChanged(); EXPECT_TRUE(feed.pending());
    QTest::qWait(100);
    ASSERT_TRUE(layer.mailbox().take(current)); EXPECT_EQ(current->tick, 2);
    symbol = "ETH-USD";
    feed.onFrameChanged();
    ASSERT_TRUE(layer.mailbox().take(current)); EXPECT_FALSE(current->valid);
    feed.receive(batch); // stale symbol may not restore the withdrawn data
    QTest::qWait(100);
    ASSERT_TRUE(layer.mailbox().take(current)); EXPECT_FALSE(current->valid);
    feed.setEnabled(false); EXPECT_FALSE(feed.pending());
}

#include "render/CandlestickOverlayItem.hpp"
#include <QSGGeometryNode>
class FootprintMappingFixture final : public QObject, public ITimeAxisMappingProvider {
    Q_OBJECT
    Q_INTERFACES(ITimeAxisMappingProvider)
public:
    MappingFrameContext frame;
    chart::FootprintPresentation* look = nullptr;
    QObject* viewNotifications() override { return this; }
    MappingFrameContext currentFrameContext() const override { return frame; }
    TimeAxisMapping currentTimeAxisMapping() const override { return frame.mapping; }
    chart::FootprintPresentation* footprintPresentation() override { return look; }
signals:
    void viewportChanged();
    void panVisualOffsetChanged();
    void timeframeChanged();
};
class FootprintCandleFixture : public CandlestickOverlayItem {
public:
    QSGNode* paint(QSGNode* old) { return updatePaintNode(old, nullptr); }
};
TEST(FootprintCandles, BothDirectionsUseLeftSpineAndFullFallback) {
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    FootprintMappingFixture provider;
    provider.look = &layer.presentation();
    auto& f = provider.frame;
    f.activeTimeframeMs = 1000; f.viewportValid = true;
    f.viewportTimeStart = 1000; f.viewportTimeEnd = 3000;
    f.surfaceBounds = {0, 0, 200, 180};
    f.raster = chart_raster::computeRaster({1000, 3000, 95, 105, {}, 1000, 1, 200, 180, 1}, {});
    f.mapping = chart_raster::toMapping(f.raster);
    FlowSeriesBuffer::Series flow;
    for (int start : {1000, 2000}) {
        auto& bar = flow.bars[start].bar;
        bar.startMs = start; bar.timeframeMs = 1000; bar.nativeTick = 1; bar.baseScale = 1;
        bar.lowRow = 100; bar.rows = {{0, 10, 20}};
    }
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), flow, f));
    layer.mailbox().post();
    CandleSeriesBuffer buffer;
    buffer.applyHistory("BTC-USD", 1000, {{1000, 2000, 99, 103, 98, 102, 1}, {2000, 3000, 102, 103, 98, 99, 1}});
    FootprintCandleFixture candle;
    candle.setSize({200, 180}); candle.setSymbol("BTC-USD"); candle.setTimeframeMs(1000);
    candle.setCandleBuffer(&buffer); candle.setMappingProvider(&provider); candle.setWickWidth(3);
    std::unique_ptr<QSGNode> root(candle.paint(nullptr));
    auto* body = static_cast<QSGGeometryNode*>(root->childAtIndex(1))->geometry();
    auto* wick = static_cast<QSGGeometryNode*>(root->childAtIndex(0))->geometry();
    ASSERT_EQ(body->vertexCount(), 12);
    const auto* b = body->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(b[2].x - b[0].x, 6);
    EXPECT_FLOAT_EQ(b[0].x, 2);
    EXPECT_FLOAT_EQ(b[6].x, 102);
    // Square ends: every vertex of a spine body lies on the one rectangle
    // (x+2..x+8, bodyY0..bodyY1); a cap fan would reach outside it.
    for (int bar = 0; bar < 2; ++bar) {
        const auto* v = b + bar * 6;
        float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
        for (int i = 1; i < 6; ++i) {
            x0 = std::min(x0, v[i].x); x1 = std::max(x1, v[i].x);
            y0 = std::min(y0, v[i].y); y1 = std::max(y1, v[i].y);
        }
        EXPECT_FLOAT_EQ(x0, bar * 100 + 2);
        EXPECT_FLOAT_EQ(x1, bar * 100 + 8);
        for (int i = 0; i < 6; ++i) {
            EXPECT_TRUE(v[i].x == x0 || v[i].x == x1) << bar << ' ' << i;
            EXPECT_TRUE(v[i].y == y0 || v[i].y == y1) << bar << ' ' << i;
        }
        EXPECT_GT(y1, y0);
    }
    const auto* w = wick->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(w[2].x - w[0].x, 1.5);
    chart::ChartFrame layerFrame;
    layerFrame.context.raster = f.raster;
    layer.sync(layerFrame);
    EXPECT_EQ(layer.stage(), chart::FootprintStage::Numbers);
    provider.look->numbers = false;
    layer.sync(layerFrame);
    EXPECT_EQ(layer.stage(), chart::FootprintStage::Cells);
    EXPECT_EQ(candle.paint(root.get()), root.get());
    EXPECT_EQ(body->vertexCount(), 12);
    provider.look->spineCandles = false;
    EXPECT_EQ(candle.paint(root.get()), root.get());
    EXPECT_EQ(body->vertexCount(), 12);
    EXPECT_FLOAT_EQ(wick->vertexDataAsColoredPoint2D()[2].x - wick->vertexDataAsColoredPoint2D()[0].x, 3);
    provider.look->spineCandles = true;
    candle.setCandleStyle(2);
    candle.paint(root.get());
    EXPECT_EQ(body->vertexCount(), 12) << "footprint look overrides line mode too";
    candle.setMappingProvider(nullptr);
}

TEST(FootprintKnobs, ChartAgentPortUpdatesSharedRenderLook) {
    UnifiedGridRenderer renderer;
    renderer.layers()->setFootprintEnabled(true);
    auto port = renderer.agentPort();
    EXPECT_FALSE(port.footprintSettings().contains("footprintSource"));
    port.applyFootprintSettings({{"footprintIntensity", "window"}, {"footprintCandle", "full"}, {"footprintNumbers", false}});
    const auto state = port.footprintSettings();
    EXPECT_EQ(state["footprintIntensity"], "window");
    EXPECT_EQ(state["footprintCandle"], "full");
    EXPECT_EQ(state["footprintNumbers"], false);
    const auto* look = renderer.footprintPresentation();
    ASSERT_TRUE(look); EXPECT_TRUE(look->enabled); EXPECT_TRUE(look->windowIntensity);
    EXPECT_FALSE(look->spineCandles); EXPECT_FALSE(look->numbers);
    port.applyFootprintSettings({{"footprintIntensity", "bar"}, {"footprintCandle", "spine"}, {"footprintNumbers", true}});
    EXPECT_FALSE(look->windowIntensity); EXPECT_TRUE(look->spineCandles); EXPECT_TRUE(look->numbers);
}


TEST(FootprintFlowFeed, VisibilityGatesAllFeedWork) {
    UnifiedGridRenderer renderer;
    chart::PublishedFrame published;
    chart::FootprintCellsLayer layer;
    chart::FlowFeed feed(layer.mailbox());
    feed.bind(renderer.view()->controller(), published, *renderer.layers(), layer.presentation());
    int reads = 0, updates = 0;
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    frame.raster.valid = true; frame.raster.dpr = 1; frame.raster.colPxF = 56; frame.raster.rowPxF = 12;
    feed.setPorts({[&] { ++reads; return frame; },
                   [&] { ++reads; return QString("BTC-USD"); }, [&] { ++updates; }});
    auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol = "BTC-USD";
    const auto expectIdle = [&] {
        const int before = reads;
        feed.receive(batch); feed.onFrameChanged(); feed.publishRows();
        EXPECT_FALSE(feed.pending()); EXPECT_EQ(reads, before);
    };
    expectIdle(); // the footprint layer is off by default
    renderer.layers()->setFootprintEnabled(true);
    EXPECT_TRUE(feed.pending());
    renderer.layers()->setFootprintEnabled(false);
    expectIdle();
    QTest::qWait(100);
    EXPECT_EQ(updates, 0) << "hiding the layer cancels the pending publish";
}

TEST(FootprintCandles, DisabledFootprintMatchesOriginalGeometryAcrossStyles) {
    FootprintMappingFixture original, selected;
    auto& f = original.frame;
    f.activeTimeframeMs = 1000; f.viewportValid = true;
    f.viewportTimeStart = 1000; f.viewportTimeEnd = 3000;
    f.surfaceBounds = {0, 0, 112, 120};
    f.raster = chart_raster::computeRaster({1000, 3000, 95, 105, {}, 1000, 1, 112, 120, 1}, {});
    f.mapping = chart_raster::toMapping(f.raster);
    selected.frame = f;
    chart::FootprintPresentation look;
    look.enabled = false;
    look.coverage.tick = 1; look.coverage.timeframeMs = 1000;
    look.coverage.barCount = 2; look.coverage.bars[0] = {1000, 2000, 98, 104}; look.coverage.bars[1] = {2000, 3000, 98, 104};
    selected.look = &look; // original provider has no footprint presentation
    CandleSeriesBuffer buffer;
    buffer.applyHistory("BTC-USD", 1000, {{1000, 2000, 99, 103, 98, 102, 1}, {2000, 3000, 102, 103, 98, 99, 1}});
    FootprintCandleFixture baseline, candidate;
    for (auto* candle : {&baseline, &candidate}) {
        candle->setSize({112, 120}); candle->setSymbol("BTC-USD"); candle->setTimeframeMs(1000);
        candle->setCandleBuffer(&buffer); candle->setWickWidth(3);
    }
    baseline.setMappingProvider(&original); candidate.setMappingProvider(&selected);
    std::unique_ptr<QSGNode> expected(baseline.paint(nullptr)), actual(candidate.paint(nullptr));
    const auto bytes = [](QSGNode* root, int index) {
        const auto* geometry = static_cast<QSGGeometryNode*>(root->childAtIndex(index))->geometry();
        return QByteArray(static_cast<const char*>(geometry->vertexData()),
                          geometry->vertexCount() * geometry->sizeOfVertex());
    };
    for (int style : {0, 1, 2}) {
        baseline.setCandleStyle(style); candidate.setCandleStyle(style);
        baseline.paint(expected.get()); candidate.paint(actual.get());
        for (int node : {0, 1}) EXPECT_EQ(bytes(expected.get(), node), bytes(actual.get(), node));
        look.enabled = true;
        candidate.paint(actual.get());
        EXPECT_NE(bytes(expected.get(), 1), bytes(actual.get(), 1));
        look.enabled = false;
        candidate.paint(actual.get());
        for (int node : {0, 1}) EXPECT_EQ(bytes(expected.get(), node), bytes(actual.get(), node));
    }
    look.enabled = true; look.coverage.barCount = 0; ++look.coverage.revision;
    candidate.paint(actual.get());
    for (int node : {0, 1}) EXPECT_EQ(bytes(expected.get(), node), bytes(actual.get(), node)) << "no flow keeps the original look";
    look.coverage.barCount = 1; ++look.coverage.revision;
    candidate.paint(actual.get());
    auto* wicks = static_cast<QSGGeometryNode*>(actual->childAtIndex(0))->geometry()->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(wicks[2].x - wicks[0].x, 1.5);
    EXPECT_FLOAT_EQ(wicks[8].x - wicks[6].x, 3) << "missing bar keeps its full wick";
    baseline.setMappingProvider(nullptr); candidate.setMappingProvider(nullptr);
}


TEST(FootprintKnobs, ApiIntensityPersistsThroughSettingsModelAndChartControls) {
    TempStore store;
    HeatmapSettingsModel model(store.store, "main", store.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    for (const char* path : {"/api/v1/layers", "/api/v1/heatmap/settings"}) {
        for (const char* source : {"window", "bar"}) {
            const QByteArray body = QByteArray("{\"footprintIntensity\":\"") + source + "\"}";
            const auto validated = AgentApi::validateControl({"POST", path, {}, body}, std::nullopt);
            ASSERT_EQ(validated.status, 200);
            const auto patch = validated.body.layers.isEmpty() ? validated.body.heatmapSettings
                : ChartAgentPort::footprintPatch(validated.body.layers);
            ASSERT_TRUE(model.apply(patch).isEmpty());
            controls.syncNow();
            EXPECT_EQ(renderer.agentPort().footprintSettings()["footprintIntensity"], source);
            EXPECT_EQ(store.reload().footprintIntensity, source);
        }
    }
}


#include "render/ChartTextRenderer.hpp"
TEST(FootprintSource, EnabledFootprintDrawsCellGeometryAsTheOnlyFootprintNode) {
    QQuickWindow window;
    chart::ChartLayers layers;
    chart::ChartFrame frame;
    auto& f = frame.context;
    f.overlays.footprint = true;
    f.time.activeTimeframeMs = 1000;
    f.surfaceBounds = {0, 0, 112, 120};
    f.raster = chart_raster::computeRaster({1000, 3000, 95, 105, {}, 1000, 1, 112, 120, 1}, {});
    f.mapping = chart_raster::toMapping(f.raster);
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    std::unique_ptr<QSGNode> root(layers.registry.createRoot(nullptr));
    std::unique_ptr<QSGNode> profiles(layers.registry.createOutputRoot(chart::LayerPlane::Profiles));
    std::unique_ptr<QSGNode> foreground(layers.registry.createOutputRoot(chart::LayerPlane::Foreground));
    layers.footprintCells.presentation().enabled = true;
    MappingFrameContext binFrame;
    binFrame.activeTimeframeMs = 1000; binFrame.raster = f.raster;
    FlowSeriesBuffer::Series series;
    auto& bar = series.bars[1000].bar;
    bar.startMs = 1000; bar.timeframeMs = 1000; bar.baseScale = 1;
    bar.nativeTick = 1; bar.lowRow = 100; bar.rows = {{0, 10, 20}};
    ASSERT_TRUE(chart::FlowFeed::bin(layers.footprintCells.mailbox().back(), series, binFrame));
    layers.footprintCells.mailbox().post();
    layers.registry.sync(frame);
    layers.registry.updateNodes(frame, {&window, root.get(), text, atlas, false});
    EXPECT_TRUE(layers.footprintCells.drawing());
    EXPECT_GT(layers.footprintCells.vertexCount(), 0);
    ASSERT_EQ(root->childAtIndex(1)->childCount(), 1);
    EXPECT_EQ(root->childAtIndex(1)->firstChild()->type(), QSGNode::GeometryNodeType);
    f.overlays.footprint = false;
    layers.registry.sync(frame);
    EXPECT_FALSE(layers.footprintCells.drawing());
}


TEST(FootprintFlowFeed, HiddenLodDoesNotArmOrPublishAndResumesFromSourceBuffer) {
    chart::FootprintCellsLayer layer;
    chart::FlowFeed feed(layer.mailbox());
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    frame.raster.valid = true; frame.raster.dpr = 1; frame.raster.tick = 1; frame.raster.tfMs = 1000;
    frame.raster.colPxF = 0; frame.raster.rowPxF = 3; // no drawable column: Hidden
    int updates = 0;
    feed.setPorts({[&] { return frame; }, [] { return QString("BTC-USD"); }, [&] { ++updates; }});
    feed.setEnabled(true);
    EXPECT_FALSE(feed.pending());
    feed.receive(std::make_shared<SentinelStreamClient::FlowBatch>());
    feed.publishRows(); EXPECT_EQ(updates, 0);
    frame.raster.colPxF = 24; frame.raster.rowPxF = 6;
    feed.onFrameChanged(); EXPECT_TRUE(feed.pending());
    frame.raster.colPxF = 0; frame.raster.rowPxF = .5;
    feed.onFrameChanged(); EXPECT_FALSE(feed.pending());
    frame.raster.colPxF = 1;
    feed.onFrameChanged(); EXPECT_TRUE(feed.pending()) << "Strip arms at 1 device px columns with sub-pixel rows";
    frame.raster.valid = false;
    feed.onFrameChanged(); EXPECT_FALSE(feed.pending());
    QTest::qWait(100); EXPECT_EQ(updates, 0);
}

// A source without the remote cache (synthetic, lab) keeps no history of its own: a batch
// that arrives while the footprint is too zoomed out to draw is kept in the feed's
// buffer, so zooming in shows it without another delivery.
TEST(FootprintFlowFeed, LocalSourceKeepsBatchesReceivedWhileHidden) {
    chart::FootprintCellsLayer layer;
    chart::FlowFeed feed(layer.mailbox());
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    frame.raster = chart_raster::computeRaster({1000, 2000, 95, 105, {}, 1000, 1, 56, 120, 1}, {});
    const auto visibleRaster = frame.raster;
    frame.raster.colPxF = 0; // no drawable column: Hidden
    int updates = 0;
    feed.setPorts({[&] { return frame; }, [] { return QString("BTC-USD"); }, [&] { ++updates; }});
    feed.setEnabled(true);
    auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol = "BTC-USD"; batch->timeframeMs = 1000;
    auto& bar = batch->bars.emplace_back().bar;
    bar.startMs = 1000; bar.timeframeMs = 1000; bar.nativeTick = 1; bar.baseScale = 1;
    bar.lowRow = 100; bar.rows = {{0, 10, 20}};
    feed.receive(batch);
    EXPECT_FALSE(feed.pending()) << "a hidden footprint arms nothing";
    EXPECT_EQ(updates, 0);
    frame.raster = visibleRaster;
    feed.onFrameChanged();
    feed.publishRows();
    auto current = std::make_unique<chart::FlowSnapshot>();
    ASSERT_TRUE(layer.mailbox().take(current));
    ASSERT_TRUE(current->valid);
    EXPECT_EQ(current->cellCount, 1) << "the batch received while hidden was kept";
    EXPECT_EQ(layer.presentation().coverage.barCount, 1);
}

// Exercise the same remote cache that stores a batch before emitting its GUI signal.
struct FlowDataSourceTest {
    static void deliver(RemoteGridDataSource& source, SentinelStreamClient::FlowBatchPtr batch) {
        source.m_flow.m_flowBuffer.apply(*batch, 0);
        emit source.flowBarsReceived(batch);
    }
};
TEST(FootprintFlowFeed, EarlyNewSymbolHistorySurvivesSelectionAndHiddenLod) {
    RemoteGridDataSource source("127.0.0.1", "1");
    chart::FootprintCellsLayer layer;
    chart::FlowFeed feed(layer.mailbox());
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    frame.raster = chart_raster::computeRaster({1000, 2000, 95, 105, {}, 1000, 1, 56, 120, 1}, {});
    QString symbol = "BTC-USD";
    feed.setPorts({[&] { return frame; }, [&] { return symbol; }, [] {}});
    feed.bindSource(source); feed.setEnabled(true);
    auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol = "ETH-USD"; batch->timeframeMs = 1000;
    auto& bar = batch->bars.emplace_back().bar;
    bar.startMs = 1000; bar.timeframeMs = 1000; bar.nativeTick = 1; bar.baseScale = 1;
    bar.lowRow = 100; bar.rows = {{0, 10, 20}};
    FlowDataSourceTest::deliver(source, batch); // reply beats the chart session change
    feed.publishRows();
    auto current = std::make_unique<chart::FlowSnapshot>();
    ASSERT_TRUE(layer.mailbox().take(current)); EXPECT_FALSE(current->valid);
    symbol = "ETH-USD"; feed.onFrameChanged(); feed.publishRows();
    ASSERT_TRUE(layer.mailbox().take(current)); ASSERT_TRUE(current->valid);
    EXPECT_EQ(current->cellCount, 1); EXPECT_EQ(layer.presentation().coverage.barCount, 1);
    // Hidden/source-off callbacks do no merging; authoritative remote history remains available.
    frame.raster.colPxF = 0; feed.onFrameChanged();
    bar.rows[0].bidVol = 40; FlowDataSourceTest::deliver(source, batch);
    frame.raster.colPxF = 56; feed.onFrameChanged(); feed.publishRows();
    ASSERT_TRUE(layer.mailbox().take(current)); EXPECT_EQ(current->cells[0].bidVol, 40);
    feed.setEnabled(false); bar.rows[0].bidVol = 50; FlowDataSourceTest::deliver(source, batch);
    feed.setEnabled(true); feed.publishRows();
    ASSERT_TRUE(layer.mailbox().take(current)); EXPECT_EQ(current->cells[0].bidVol, 50);
    symbol = "SOL-USD"; feed.onFrameChanged();
    EXPECT_EQ(layer.presentation().coverage.barCount, 0);
    feed.publishRows(); ASSERT_TRUE(layer.mailbox().take(current)); EXPECT_FALSE(current->valid);
}
TEST(FootprintFlowFeed, BandHistoryResetsOnSymbolAndTimeframeChange) {
    chart::FootprintCellsLayer layer;
    chart::FlowFeed feed(layer.mailbox());
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    auto& r = frame.raster;
    r.valid = true; r.dpr = 1; r.tick = 1; r.tfMs = 1000; r.colPxF = 50; r.rowPxF = 5.9; // Cells
    r.widthDev = 200; r.heightDev = 59;
    r.drawnStartMs = 1000; r.drawnEndMs = 5000; r.drawnMinPrice = 95; r.drawnMaxPrice = 105;
    QString symbol = "BTC-USD";
    feed.setPorts({[&] { return frame; }, [&] { return symbol; }, [] {}});
    feed.setEnabled(true);
    const auto deliver = [&] {
        auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
        batch->symbol = symbol; batch->timeframeMs = frame.activeTimeframeMs;
        auto& bar = batch->bars.emplace_back().bar;
        bar.startMs = frame.activeTimeframeMs; bar.timeframeMs = frame.activeTimeframeMs;
        bar.nativeTick = 1; bar.baseScale = 1; bar.lowRow = 100; bar.rows = {{0, 10, 20}};
        feed.receive(batch);
    };
    auto current = std::make_unique<chart::FlowSnapshot>();
    const auto band = [&](double row) {
        r.rowPxF = row;
        feed.publishRows();
        EXPECT_TRUE(layer.mailbox().take(current));
        EXPECT_TRUE(current->valid);
        return current->bandRows;
    };
    // 5.9 px rows need k = 2 for the 6 px Cells minimum; at 6 px k = 2 is held (6 + 1 margin).
    deliver();
    ASSERT_EQ(band(5.9), 2);
    ASSERT_EQ(band(6), 2) << "held history";
    symbol = "ETH-USD"; deliver();
    EXPECT_EQ(band(6), 1) << "a new symbol starts without the old band history";
    ASSERT_EQ(band(5.9), 2);
    ASSERT_EQ(band(6), 2);
    frame.activeTimeframeMs = 60000; r.tfMs = 60000;
    r.drawnStartMs = 0; r.drawnEndMs = 240000; deliver();
    EXPECT_EQ(band(6), 1) << "a new timeframe starts without the old band history";
}

TEST(FootprintKnobs, QmlWritesPersistAndProcessOnlyModelApplicationDoesNot) {
    TempStore store;
    HeatmapSettingsModel model(store.store, "main", store.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    auto* layers = renderer.layers();
    ASSERT_TRUE(QQmlProperty::write(layers, "footprintIntensity", "window"));
    ASSERT_TRUE(QQmlProperty::write(layers, "footprintNumbers", false));
    ASSERT_TRUE(QQmlProperty::write(layers, "footprintCandle", "full"));
    controls.syncNow();
    const auto saved = store.reload();
    EXPECT_EQ(saved.footprintIntensity, "window");
    EXPECT_FALSE(saved.footprintNumbers); EXPECT_EQ(saved.footprintCandle, "full");
    HeatmapSettingsModel restarted(store.store, "main", store.config);
    UnifiedGridRenderer second;
    HeatmapChartControls restored(&restarted); restored.setRenderer(&second);
    EXPECT_EQ(second.agentPort().footprintSettings(), renderer.agentPort().footprintSettings());
    ASSERT_TRUE(model.apply({{"footprintIntensity", "bar"}}, false).isEmpty());
    controls.syncNow();
    EXPECT_EQ(layers->footprintIntensity(), "bar"); EXPECT_EQ(store.reload().footprintIntensity, "window");
    ASSERT_TRUE(QQmlProperty::write(layers, "footprintIntensity", "bar"));
    EXPECT_EQ(store.reload().footprintIntensity, "bar") << "an explicit QML write persists even the process-only current value";
}


TEST(FootprintFlowFeed, PublicationWakesCandlesOnCoverageTransitionsIncludingReenable) {
    UnifiedGridRenderer renderer;
    renderer.view()->controller().session().setSymbol("BTC-USD");
    chart::PublishedFrame published;
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    frame.raster = chart_raster::computeRaster({1000, 3000, 95, 105, {}, 1000, 1, 112, 120, 1}, {});
    published.publish(frame);
    chart::FootprintCellsLayer layer;
    chart::FlowFeed feed(layer.mailbox());
    feed.bind(renderer.view()->controller(), published, *renderer.layers(), layer.presentation());
    renderer.layers()->setFootprintEnabled(true);
    QSignalSpy notifications(renderer.layers(), &chart::LayerVisibility::layerVisibilityChanged);
    auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol = "BTC-USD"; batch->timeframeMs = 1000;
    auto& bar = batch->bars.emplace_back().bar;
    bar.startMs = 1000; bar.timeframeMs = 1000; bar.nativeTick = 1; bar.baseScale = 1;
    bar.lowRow = 100; bar.rows = {{0, 10, 20}};
    for (int cycle = 0; cycle < 2; ++cycle) {
        notifications.clear();
        feed.receive(batch); feed.publishRows();
        EXPECT_EQ(notifications.count(), 1);
        EXPECT_TRUE(layer.presentation().spine(frame.raster));
        feed.publishRows(); EXPECT_EQ(notifications.count(), 1) << "no repeated readiness notification";
        renderer.layers()->setFootprintEnabled(false);
        EXPECT_FALSE(layer.presentation().spine(frame.raster));
        renderer.layers()->setFootprintEnabled(true);
    }
}

TEST(FootprintFlowFeed, BandsFollowTheNumbersSettingAndRepublishWhenItChanges) {
    UnifiedGridRenderer renderer;
    renderer.view()->controller().session().setSymbol("BTC-USD");
    chart::PublishedFrame published;
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    auto& r = frame.raster;
    r.valid = true; r.dpr = 1; r.tick = 1; r.tfMs = 1000; r.colPxF = 100; r.rowPxF = 7;
    r.widthDev = 200; r.heightDev = 70;
    r.drawnStartMs = 1000; r.drawnEndMs = 3000; r.drawnMinPrice = 95; r.drawnMaxPrice = 105;
    published.publish(frame);
    chart::FootprintCellsLayer layer;
    chart::FlowFeed feed(layer.mailbox());
    feed.bind(renderer.view()->controller(), published, *renderer.layers(), layer.presentation());
    renderer.layers()->setFootprintNumbers(false);
    renderer.layers()->setFootprintEnabled(true);
    auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol = "BTC-USD"; batch->timeframeMs = 1000;
    auto& bar = batch->bars.emplace_back().bar;
    bar.startMs = 1000; bar.timeframeMs = 1000; bar.nativeTick = 1; bar.baseScale = 1;
    bar.lowRow = 99; bar.rows = {{0, 10, 20}, {1, 11, 21}, {2, 12, 22}};
    auto current = std::make_unique<chart::FlowSnapshot>();
    feed.receive(batch); feed.publishRows();
    ASSERT_TRUE(layer.mailbox().take(current)); ASSERT_TRUE(current->valid);
    EXPECT_EQ(current->bandRows, 1) << "numbers off: Cells bands at 7 px rows";
    EXPECT_EQ(current->cellCount, 3);
    QTest::qWait(150); layer.mailbox().take(current);
    ASSERT_FALSE(feed.pending());
    for (bool numbers : {true, false}) {
        renderer.layers()->setFootprintNumbers(numbers);
        EXPECT_TRUE(feed.pending()) << "the setting change republishes";
        QTest::qWait(150);
        ASSERT_TRUE(layer.mailbox().take(current));
        EXPECT_EQ(current->bandRows, numbers ? 3 : 1);
        EXPECT_EQ(current->cellCount, numbers ? 1 : 3);
    }
    // At exactly 6 px rows, numbers off after Numbers keeps k = 2 (1 px band hysteresis):
    // k = 1 reaches the 6 px minimum but not 6 + 1.
    r.rowPxF = 6; published.publish(frame);
    renderer.layers()->setFootprintNumbers(true); QTest::qWait(150);
    ASSERT_TRUE(layer.mailbox().take(current)); EXPECT_EQ(current->bandRows, 3);
    renderer.layers()->setFootprintNumbers(false); QTest::qWait(150);
    ASSERT_TRUE(layer.mailbox().take(current)); EXPECT_EQ(current->bandRows, 2);
}

#include "test_chart_ui.moc"

TEST(CvdKnobs, QmlAndAgentPortPersistAndProcessOnlyChangesStayLocal) {
    TempStore store;
    HeatmapSettingsModel model(store.store, "main", store.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    auto* layers = renderer.layers();
    EXPECT_EQ(layers->cvdStripPx(), 0); EXPECT_EQ(layers->cvdReset(), "visible"); EXPECT_EQ(layers->cvdStyle(), "line");
    EXPECT_EQ(layers->cvdFillAnchor(), "auto");
    ASSERT_TRUE(QQmlProperty::write(layers, "cvdStripPx", 96));
    ASSERT_TRUE(QQmlProperty::write(layers, "cvdReset", "visible"));
    ASSERT_TRUE(QQmlProperty::write(layers, "cvdStyle", "area"));
    ASSERT_TRUE(QQmlProperty::write(layers, "cvdFillAnchor", "edge"));
    ASSERT_TRUE(QQmlProperty::write(layers, "cvdFillAnchor", "invalid"));
    EXPECT_EQ(layers->cvdFillAnchor(), "edge");
    controls.syncNow();
    auto saved = store.reload();
    EXPECT_EQ(saved.cvdStripPx, 96); EXPECT_EQ(saved.cvdReset, "visible"); EXPECT_EQ(saved.cvdStyle, "area");
    EXPECT_EQ(saved.cvdFillAnchor, "edge");
    const QJsonObject patch{{"cvdStripPx", 128}, {"cvdReset", "tpoSession"}, {"cvdStyle", "line"}, {"cvdFillAnchor", "none"}};
    ASSERT_TRUE(model.apply(ChartAgentPort::footprintPatch(patch), false).isEmpty()); controls.syncNow();
    for (auto it = patch.begin(); it != patch.end(); ++it) EXPECT_EQ(renderer.agentPort().footprintSettings()[it.key()], it.value());
    saved = store.reload();
    EXPECT_EQ(saved.cvdStripPx, 96); EXPECT_EQ(saved.cvdReset, "visible"); EXPECT_EQ(saved.cvdStyle, "area");
    EXPECT_EQ(saved.cvdFillAnchor, "edge");
    HeatmapSettingsModel restarted(store.store, "main", store.config);
    UnifiedGridRenderer second;
    HeatmapChartControls restored(&restarted); restored.setRenderer(&second);
    EXPECT_EQ(second.layers()->cvdStripPx(), 96); EXPECT_EQ(second.layers()->cvdReset(), "visible"); EXPECT_EQ(second.layers()->cvdStyle(), "area");
    EXPECT_EQ(second.layers()->cvdFillAnchor(), "edge");
    ASSERT_TRUE(QQmlProperty::write(layers, "cvdStripPx", 128));
    EXPECT_EQ(store.reload().cvdStripPx, 128);
}

TEST(CvdFeed, RemoteHistoryAndFormingReplacementWorkWithoutFootprintAtAnyZoom) {
    RemoteGridDataSource source("127.0.0.1", "1");
    chart::CvdLayer layer;
    layer.presentation().reset = chart::CvdReset::UtcDay;
    chart::CvdFeed feed(layer.mailbox(), layer.presentation());
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    frame.raster = chart_raster::computeRaster({1000, 2000, 95, 105, {}, 1000, 1, 10, 20, 1}, {});
    QString symbol = "BTC-USD";
    feed.setPorts({[&] { return frame; }, [&] { return symbol; }, [] { return 4; }, [] {}});
    feed.bindSource(source);
    auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol = symbol; batch->timeframeMs = 1000;
    for (int i = 0; i < 2; ++i) {
        auto& bar = batch->bars.emplace_back().bar;
        bar.startMs = i * 1000; bar.timeframeMs = 1000; bar.baseScale = 1; bar.delta = 5;
    }
    FlowDataSourceTest::deliver(source, batch); // while CVD and footprint are both off
    layer.presentation().stripPx = 80;
    feed.onFrameChanged(); feed.publish();
    auto current = std::make_unique<chart::CvdSnapshot>();
    ASSERT_TRUE(layer.mailbox().take(current)); ASSERT_EQ(current->series.count, 1);
    EXPECT_EQ(current->series.points[0].value, 10);
    batch->bars[1].bar.delta = -2;
    FlowDataSourceTest::deliver(source, batch); feed.publish();
    ASSERT_TRUE(layer.mailbox().take(current)); ASSERT_EQ(current->series.count, 1);
    EXPECT_EQ(current->series.points[0].value, 3);
    symbol = "ETH-USD"; feed.onFrameChanged(); feed.publish();
    ASSERT_TRUE(layer.mailbox().take(current)); EXPECT_EQ(current->series.count, 0);
}

TEST(CvdKnobs, BothApiRoutesPersistAllStyleFields) {
    TempStore store;
    HeatmapSettingsModel model(store.store, "main", store.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    for (const char* path : {"/api/v1/layers", "/api/v1/heatmap/settings"}) {
        for (const char* body : {R"({"flowFooter":true,"cvdStripPx":96,"cvdReset":"visible","cvdStyle":"area","cvdFillAnchor":"edge"})",
                                R"({"flowFooter":false,"cvdStripPx":0,"cvdReset":"utcDay","cvdStyle":"line","cvdFillAnchor":"none"})",
                                R"({"cvdStripPx":64,"cvdReset":"tpoSession","cvdStyle":"area","cvdFillAnchor":"auto"})"}) {
            const auto validated = AgentApi::validateControl({"POST", path, {}, body}, std::nullopt);
            ASSERT_EQ(validated.status, 200);
            const auto patch = validated.body.layers.isEmpty() ? validated.body.heatmapSettings
                : ChartAgentPort::footprintPatch(validated.body.layers);
            ASSERT_TRUE(model.apply(patch).isEmpty()); controls.syncNow();
            const auto saved = heatmap::settingsJson(store.reload());
            for (auto it = patch.begin(); it != patch.end(); ++it) {
                EXPECT_EQ(renderer.agentPort().footprintSettings()[it.key()], it.value());
                EXPECT_EQ(saved[it.key()], it.value());
            }
        }
    }
}

TEST(CvdFeed, FallbackAccumulatesWhileOffAndCanEnableWithoutAnotherBatch) {
    chart::CvdLayer layer;
    layer.presentation().reset = chart::CvdReset::UtcDay;
    chart::CvdFeed feed(layer.mailbox(), layer.presentation());
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000; frame.raster.valid = true;
    frame.raster.drawnStartMs = 1000; frame.raster.drawnEndMs = 2000;
    feed.setPorts({[&] { return frame; }, [] { return QStringLiteral("BTC-USD"); }, [] { return 4; }, [] {}});
    auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol = "BTC-USD"; batch->timeframeMs = 1000;
    for (int i = 0; i < 2; ++i) {
        auto& bar = batch->bars.emplace_back().bar;
        bar.startMs = 1000 * i; bar.timeframeMs = 1000; bar.baseScale = 1; bar.delta = 5;
    }
    feed.receive(batch);
    layer.presentation().stripPx = 96; feed.publish();
    auto current = std::make_unique<chart::CvdSnapshot>();
    ASSERT_TRUE(layer.mailbox().take(current)); ASSERT_EQ(current->series.count, 1);
    EXPECT_EQ(current->series.points[0].value, 10);
}
TEST(CvdKnobs, HeightClampsAndPersistsOnQmlAndBothApiRoutes) {
    TempStore store;
    HeatmapSettingsModel model(store.store, "main", store.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    for (const int input : {-100, 0, 96, 400, 401, INT_MAX}) {
        const int expected = std::clamp(input, 0, 400);
        ASSERT_TRUE(QQmlProperty::write(renderer.layers(), "cvdStripPx", input)); controls.syncNow();
        EXPECT_EQ(renderer.layers()->cvdStripPx(), expected); EXPECT_EQ(store.reload().cvdStripPx, expected);
        for (const char* path : {"/api/v1/layers", "/api/v1/heatmap/settings"}) {
            const auto body = QByteArray("{\"cvdStripPx\":") + QByteArray::number(input) + "}";
            const auto validated = AgentApi::validateControl({"POST", path, {}, body}, std::nullopt);
            ASSERT_EQ(validated.status, 200);
            const auto patch = validated.body.layers.isEmpty() ? validated.body.heatmapSettings : ChartAgentPort::footprintPatch(validated.body.layers);
            ASSERT_TRUE(model.apply(patch).isEmpty()); controls.syncNow();
            EXPECT_EQ(renderer.layers()->cvdStripPx(), expected); EXPECT_EQ(store.reload().cvdStripPx, expected);
        }
    }
    heatmap::HeatmapChartSettings direct;
    direct.cvdStripPx = INT_MAX; heatmap::clampSettings(direct); EXPECT_EQ(direct.cvdStripPx, 400);
}

TEST(CvdKnobs, RemovedResetIsRejectedByQmlAndNormalisedOnlyOnLoad) {
    TempStore store;
    EXPECT_EQ(store.reload().cvdReset, "visible");
    store.settings.setValue("heatmap/main/cvdReset", "none");
    EXPECT_EQ(store.reload().cvdReset, "visible");
    // A saved layout must also choose the default, even over a current day reset.
    store.settings.setValue("heatmap/main/cvdReset", "utcDay");
    store.settings.setValue("layouts/lab/heatmap/main/cvdReset", "none");
    EXPECT_EQ(store.store.restoreLayout("lab", "main", store.config).cvdReset, "visible");
    HeatmapSettingsModel model(store.store, "main", store.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    EXPECT_EQ(renderer.layers()->cvdReset(), "visible");
    ASSERT_TRUE(QQmlProperty::write(renderer.layers(), "cvdReset", "utcDay")); controls.syncNow();
    ASSERT_TRUE(QQmlProperty::write(renderer.layers(), "cvdReset", "none")); controls.syncNow();
    EXPECT_EQ(renderer.layers()->cvdReset(), "utcDay"); EXPECT_EQ(store.reload().cvdReset, "utcDay");
}

TEST(FlowFooterKnob, QmlPersistsAgentPatchIsReportedAndRestoreKeepsIt) {
    TempStore store;
    HeatmapSettingsModel model(store.store, "main", store.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    EXPECT_FALSE(renderer.layers()->flowFooter()); EXPECT_FALSE(store.reload().flowFooter);
    ASSERT_TRUE(QQmlProperty::write(renderer.layers(), "flowFooter", true)); controls.syncNow();
    EXPECT_TRUE(store.reload().flowFooter);
    EXPECT_EQ(renderer.agentPort().footprintSettings()["flowFooter"], true);
    ASSERT_TRUE(model.apply(ChartAgentPort::footprintPatch({{"flowFooter", false}}), false).isEmpty()); controls.syncNow();
    EXPECT_FALSE(renderer.layers()->flowFooter()); EXPECT_TRUE(store.reload().flowFooter);
    HeatmapSettingsModel restarted(store.store, "main", store.config);
    UnifiedGridRenderer second;
    HeatmapChartControls restored(&restarted); restored.setRenderer(&second);
    EXPECT_TRUE(second.layers()->flowFooter());
}

TEST(FlowFooterKnob, FooterAloneExtendsHistoryAndResetChangesRequestHistory) {
    UnifiedGridRenderer renderer;
    auto* visibility = renderer.layers();
    QSignalSpy history(visibility, &chart::LayerVisibility::cvdHistoryChanged);
    visibility->setCvdReset("utcDay");
    EXPECT_EQ(renderer.agentPort().cvdHistoryAnchor(3600000, 1000), -1);
    visibility->setFlowFooter(true);
    EXPECT_EQ(history.count(), 1);
    EXPECT_EQ(renderer.agentPort().cvdHistoryAnchor(3600000, 1000), 0);
    visibility->setCvdReset("tpoSession"); EXPECT_EQ(history.count(), 2);
    visibility->refreshCvdSessionHistory(); EXPECT_EQ(history.count(), 3);
    visibility->setFlowFooter(false);
    EXPECT_EQ(renderer.agentPort().cvdHistoryAnchor(3600000, 1000), -1);
}
