#include "chart/core/ProfileTimeframes.hpp"
#include "chart/core/PaneValueAxis.hpp"
#include <QPromise>
// Labels and the liquidity range on the GPU main chart, plus the chart
// UI follow-ups (owner request 2026-10-02): the header strip adapts to the chart's
// layers, the chart settings menu and dialog Chart tab round-trip their settings.
//
// GPU cases run a UnifiedGridRenderer over the synthetic HMC2 recording (as
// test_ugr_gpu) on the selected QRhi backend and skip with the reason when it
// cannot create one: a skipped case is no result. Header/menu cases need no GPU.
// Every QSettings is a temporary INI file (never the owner's).
#include "../support/FixedDisplayTime.hpp"
#include "models/DisplayTime.hpp"
#include <QScopeGuard>
#include "../support/TestPaths.hpp"
#include "UnifiedGridRenderer.h"
#include "drawing/DrawingStudyFeed.hpp"
#include "render/CandlestickOverlayItem.hpp"
#include "MainWindowGpu.h"
#include "config/GuiConfigStore.hpp"
#include "widgets/ServiceLocator.hpp"
#include "models/MarketHealth.hpp"
#include "config/TooltipHelp.hpp"
#include "mainwindow/QmlSceneController.h"
#include "marketdata/model/TradeData.h"
#include "datasources/RemoteGridDataSource.hpp"
#include "chart/feeds/BookLadderFeed.hpp"
#include "chart/layers/CvdLayer.hpp"
#include "SentinelLogging.hpp"
#include "chart/shell/PaneLayoutQml.hpp"
#include "models/PriceAxisModel.hpp"
#include "models/TimeAxisModel.hpp"
#include "lab/LabData.hpp"
#include "lab/OffscreenQuick.hpp"
#include "lab/RhiBackend.hpp"
#include "heatmap/HeatmapSpanPlanner.hpp"
#include "mainwindow/HeatmapChartControls.hpp"
#include "mainwindow/ChartAgentPort.hpp"
#include "mainwindow/AgentApiCodec.hpp"
#include "mainwindow/AgentApiInput.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "render/heatmap/HeatmapSettingsModel.hpp"
#include "render/PaperTradeOverlayModel.hpp"
#include "render/CandlestickBatched.hpp"
#include "render/HeaderSvgIcon.hpp"
#include "widgets/HeatmapSettingsDialog.hpp"
#include "widgets/HeaderStripModel.hpp"
#include "widgets/QuickTabChain.hpp"
#include "widgets/LiquidityRangeSlider.hpp"
#include "widgets/ChartDock.hpp"
#include "themes/ThemeManager.hpp"
#include "themes/HeaderMenuStyle.hpp"
#include "themes/WidgetToolTips.hpp"
#include "themes/FontManager.hpp"
#include "themes/ThemePalette.hpp"
#include "SyntheticHmc2Fixture.hpp"
#include <QAccessible>
#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QMainWindow>
#include <QDockWidget>
#include <QSet>
#include <QCheckBox>
#include <QAbstractItemView>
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
#include <QResource>
#include <QVBoxLayout>
#include <QToolButton>
#include <QPainter>
#include <QElapsedTimer>
#include <QMenu>
#include <QHelpEvent>
#include <QTextDocument>
#include <QToolTip>
#include <QQuickWindow>
#include <QWindow>
#include <QQuickView>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QtQuickTest/quicktest.h>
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
#include <limits>
#include <iostream>
#include <algorithm>
#include <functional>
#include <cmath>
#include <optional>

QT_BEGIN_NAMESPACE
inline void PrintTo(const QString &text, std::ostream *out) { *out << '"' << text.toStdString() << '"'; }
QT_END_NAMESPACE

namespace {
using namespace synthetic_hmc2;
using heatmap::HeatmapSettingsModel;
using heatmap::HeatmapSettingsStore;
using Mode = chartheader::ModeState;
using Shown = chartheader::ControlVisibility;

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

// The visible rows by name ("|" a separator); menuValue is a row's current value.
QStringList menuEntries(QMenu *menu) {
    QStringList entries;
    for (auto *action : menu->actions())
        if (action->isVisible()) entries << (action->isSeparator() ? QStringLiteral("|") : headerMenuLabel(action));
    return entries;
}
QString menuValue(QMenu *root, const char *submenu) {
    const auto *menu = root->findChild<QMenu *>(submenu);
    if (menu) return headerMenuValue(menu->menuAction());
    ADD_FAILURE() << "no submenu " << submenu;
    return {};
}

// QTest::keyClicks has no QWindow overload.
void typeInto(QWindow &window, const char *text) {
    for (const char *c = text; *c; ++c) QTest::keyClick(&window, *c);
}

void closeMenus() {
    for (int i = 0; i < 8 && QApplication::activePopupWidget(); ++i) QApplication::activePopupWidget()->close();
    for (auto *widget : QApplication::topLevelWidgets())
        if (qobject_cast<QMenu *>(widget) && widget->isVisible()) widget->close();
    QCoreApplication::processEvents();
}

// The Heatmap menu's liquidity slider on its own, painted into an image (no window).
struct LiquiditySliderProbe {
    std::unique_ptr<LiquidityRangeSlider> slider;
    explicit LiquiditySliderProbe(HeaderStripModel &model) : slider(std::make_unique<LiquidityRangeSlider>(&model)) {}
    QImage paint() const {
        QImage image(slider->size(), QImage::Format_ARGB32_Premultiplied);
        image.fill(QColor("#111418"));
        slider->render(&image);
        return image;
    }
};

// The production strip (ChartHeader.qml over HeaderStrip.qml) in its own QQuickView,
// bound to a model, at the top-left of the screen so global and scene points agree.
// A hang timeout, not a deadline: these waits end as soon as their condition holds.
constexpr int kHangMs = 10000;

struct StripView;
QList<StripView *> &liveViews() {
    static QList<StripView *> views;
    return views;
}
// Events, then a frame per live strip: a Row lays out (polish) only when its window syncs.
void settleViews();

struct StripView {
    HeaderStripModel model;
    QQuickView view;
    explicit StripView(int width = 1920, int height = 41) {
        liveViews() << this;
        view.setResizeMode(QQuickView::SizeRootObjectToView);
        view.setColor(Qt::black);
        view.setSource(QUrl("qrc:/qt/qml/Sentinel/Charts/qml/header/ChartHeader.qml"));
        EXPECT_EQ(view.status(), QQuickView::Ready) << view.errors().value(0).toString().toStdString();
        view.rootObject()->setProperty("model", QVariant::fromValue<QObject *>(&model));
        view.setPosition(0, 0);
        view.resize(width, height);
        new QuickTabChain(&view); // as ChartDock gives the chart scene (it wraps here)
        view.show();
        EXPECT_TRUE(QTest::qWaitForWindowExposed(&view, kHangMs));
        settleViews();
    }
    ~StripView() {
        liveViews().removeAll(this);
        closeMenus();
    }
    QQuickItem *strip() const { return model.strip(); }
    bool flag(const char *name) const { return strip()->property(name).toBool(); }
    QQuickItem *control(const QString &name) const { return model.control(name); }
    QPoint center(QQuickItem *item) const {
        return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
    }
    QRect globalRect(QQuickItem *item) const {
        return item->mapRectToScene(QRectF(0, 0, item->width(), item->height())).toAlignedRect().translated(view.position());
    }
    void click(const QString &name) {
        auto *item = control(name);
        ASSERT_TRUE(item) << name.toStdString();
        QTest::mouseClick(&view, Qt::LeftButton, {}, center(item));
        settleViews();
    }
    void resize(int width) {
        view.resize(width, view.height());
        settleViews();
    }
    void settle() { settleViews(); }
    void activate() {
        view.requestActivate();
        ASSERT_TRUE(QTest::qWaitForWindowActive(&view, kHangMs));
    }
};

// Until every live strip has laid out: a Row positions its children only when its
// window polishes, so a read before that sees stale widths.
void settleViews() {
    QCoreApplication::processEvents();
    for (auto *strip : liveViews()) EXPECT_TRUE(QQuickTest::qWaitForPolish(&strip->view, kHangMs));
    QCoreApplication::processEvents();
}

void clickSubmenuEntry(QMenu *root, QMenu *submenu, QAction *entry) {
    ASSERT_TRUE(submenu);
    ASSERT_TRUE(entry);
    ASSERT_TRUE(submenu->menuAction()->isEnabled());
    root->setActiveAction(submenu->menuAction());
    QTest::keyClick(root, Qt::Key_Right);
    settleViews();
    ASSERT_TRUE(submenu->isVisible());
    submenu->setActiveAction(entry);
    QTest::keyClick(submenu, Qt::Key_Return);
}

// Deliver keys to the focused widget, rather than directly to an unfocused
// QMenu: this catches the embedded QWindow popup focus failure.
void exerciseMenuKeyboard(QMenu *root) {
    ASSERT_TRUE(root->isEnabled()) << "popup availability must not depend on the overflow button";
    ASSERT_TRUE(QTest::qWaitFor([&] { return root->hasFocus(); }, kHangMs));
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
    ASSERT_TRUE(QTest::qWaitFor([&] { return submenu->isVisible() && submenu->hasFocus(); }, kHangMs));
    auto *subFirst = submenu->activeAction();
    ASSERT_TRUE(subFirst);
    press(Qt::Key_S);
    EXPECT_NE(submenu->activeAction(), subFirst);
    press(Qt::Key_W);
    EXPECT_EQ(submenu->activeAction(), subFirst);
    press(Qt::Key_A);
    EXPECT_FALSE(submenu->isVisible());
    ASSERT_TRUE(QTest::qWaitFor([&] { return root->hasFocus(); }, kHangMs));
    press(Qt::Key_D);
    ASSERT_TRUE(QTest::qWaitFor([&] { return submenu->isVisible() && submenu->hasFocus(); }, kHangMs));
    press(Qt::Key_Escape);
    EXPECT_FALSE(submenu->isVisible());
    ASSERT_TRUE(QTest::qWaitFor([&] { return root->hasFocus(); }, kHangMs));
    press(Qt::Key_Right);
    ASSERT_TRUE(QTest::qWaitFor([&] { return submenu->isVisible() && submenu->hasFocus(); }, kHangMs));
    auto *chosen = submenu->activeAction();
    ASSERT_TRUE(chosen);
    QSignalSpy triggered(chosen, &QAction::triggered);
    press(Qt::Key_Return);
    EXPECT_EQ(triggered.size(), 1);
    EXPECT_FALSE(root->isVisible());
}

// ------------------------------------------------------------ the pure rules
// The rules live in one place (chartheader::controlVisibility); the model and the
// strip apply them.
TEST(ChartHeader, ControlVisibilityRulesPerMode) {
    struct Case {
        const char *what;
        Mode mode;
        Shown shown;
    };
    // All chart modes share one renderer.
    const std::vector<Case> cases{
        {"heatmap + candles", {true, false, true}, {true, false, false, true, true, false}},
        {"candles only", {false, false, true}, {true, false, false, false, true, false}},
        {"footprint only", {false, true, false}, {true, false, false, false, true, false}},
        {"heatmap + footprint, no candles", {true, true, false}, {true, false, false, true, true, false}},
    };
    StripView strip(3200);
    strip.model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    for (const auto &c : cases) {
        SCOPED_TRACE(c.what);
        EXPECT_EQ(chartheader::controlVisibility(c.mode), c.shown);
        strip.model.setModeState(c.mode);
        settleViews();
        EXPECT_EQ(strip.model.shownControls(), c.shown) << "the model applies the rules";
        // Every layer's chevron is shown and live whatever the mode: a layer's options are set
        // while it is off, the tick and candle style included (owner 2026-12-09).
        for (const char *name : {"headerCandlesMenu", "headerHeatmapMenu", "headerFootprintMenu", "headerProfileMenu"}) {
            ASSERT_TRUE(strip.control(name)) << name;
            EXPECT_TRUE(strip.control(name)->isEnabled()) << name;
        }
        emit strip.model.heatmapMenu()->aboutToShow();
        EXPECT_TRUE(strip.model.tickMenu()->menuAction()->isEnabled());
        EXPECT_TRUE(menuAction(strip.model.candlesMenu(), "controlsCandleStyle", 1)->isEnabled());
        EXPECT_FALSE(strip.model.tickToolTip().contains("Enable the heatmap"));
        // The tick, candle style and liquidity range live in the layer menus, not on the strip.
        for (const char *gone : {"headerTick", "headerCandleStyle", "headerLiquidityRange", "headerHeatmapExtend", "headerMore"})
            EXPECT_FALSE(strip.control(gone)) << gone;
        EXPECT_EQ(strip.model.candlesChecked(), c.mode.candles);
        EXPECT_EQ(strip.control("headerCandles")->property("checked").toBool(), c.mode.candles);
        EXPECT_EQ(strip.control("headerHeatmap")->property("checked").toBool(), c.mode.heatmap);
    }
}

// Tick values read in fixed notation, never with an exponent.
TEST(ChartHeader, TickTextHasNoExponent) {
    using chartheader::fixedText;
    using chartheader::tickText;
    EXPECT_EQ(tickText(1, 1e8), "$0.00000001");
    EXPECT_EQ(tickText(1, 1e5), "$0.00001");
    EXPECT_EQ(tickText(1, 100), "$0.01");
    EXPECT_EQ(tickText(15, 100), "$0.15");
    EXPECT_EQ(tickText(500, 100), "$5");
    EXPECT_EQ(tickText(10000, 100), "$100");
    EXPECT_EQ(tickText(250000, 100), "$2,500");
    // Thousands separators apply to fractional values too, whatever the system locale.
    const QLocale previous;
    QLocale::setDefault(QLocale(QLocale::German, QLocale::Germany));
    EXPECT_EQ(fixedText(123456.789), "123,456.789");
    EXPECT_EQ(fixedText(1234.5), "1,234.5");
    EXPECT_EQ(fixedText(1e6), "1,000,000");
    EXPECT_EQ(tickText(12345678, 100), "$123,456.78");
    QLocale::setDefault(previous);
    for (const int64_t units : {1, 3, 7, 25})
        for (const double scale : {1e8, 1e10, 1e12})
            EXPECT_FALSE(tickText(units, scale).contains('e')) << units << "/" << scale;
}

// The liquidity range reads "<0.0001 – 9.41 BTC", never in scientific notation, in
// the Heatmap menu's row, the tooltips and the complete menu's entry.
TEST(ChartHeader, LiquidityRangeTextHasNoExponentAndAFloor) {
    const std::vector<std::pair<double, QString>> amounts{
        {6.7e-08, "<0.0001"}, {0.0001, "0.0001"}, {0.000235, "0.000235"}, {0.0642, "0.0642"},
        {0.2, "0.2"}, {9.41, "9.41"}, {20, "20"}, {999.4, "999"}, {12345.6, "12,346"}};
    for (const auto &[value, text] : amounts) EXPECT_EQ(LiquidityRangeScale::amountText(value), text) << value;
    HeaderStripModel model;
    model.setLiquidityRange(1e-9, 12, 6.7e-08, 9.41);
    EXPECT_EQ(model.liqText(), QStringLiteral("<0.0001 – 9.41 BTC"));
    emit model.controlsMenu()->aboutToShow();
    emit model.heatmapMenu()->aboutToShow();
    auto *menuText = model.heatmapMenu()->findChild<QLabel *>("heatmapMenuRangeText");
    ASSERT_TRUE(menuText);
    const QStringList surfaces{model.liqTextToolTip(), model.liqToolTip(), menuText->text(), model.heatmapMenuTip(),
                               menuAction(model.controlsMenu(), "controlsLiquidityRange")->text()};
    for (const QString &text : surfaces) {
        SCOPED_TRACE(text.toStdString());
        EXPECT_FALSE(text.contains(QRegularExpression("\\de[-+]\\d")));
        EXPECT_TRUE(text.contains("<0.0001"));
    }
}

// The Heatmap menu's slider draws the strip slider's look from the header tokens: the
// markOff track outside the range, the onLayerMark span, text2 handles; the handle the
// keyboard moves lights in text once the slider has focus.
TEST(ChartHeader, LiquiditySliderPaintsTheHeaderTokens) {
    HeaderStripModel model;
    model.setLiquidityRange(0.01, 100, 0.1, 10);
    LiquiditySliderProbe probe(model);
    const QImage image = probe.paint();
    const int cy = probe.slider->height() / 2;
    const int low = int(std::lround(probe.slider->xOf(model.liqLow()))), high = int(std::lround(probe.slider->xOf(model.liqHigh())));
    EXPECT_EQ(image.pixelColor((low - 6 + int(probe.slider->xOf(0))) / 2, cy), QColor("#2A2F36")) << "below the low handle: markOff";
    EXPECT_EQ(image.pixelColor((low + high) / 2, cy), QColor("#C58A1E")) << "the range: onLayerMark";
    EXPECT_EQ(image.pixelColor((high + 7 + probe.slider->width() - 6) / 2, cy), QColor("#2A2F36")) << "above the high handle";
    EXPECT_EQ(image.pixelColor(low, cy), QColor("#9AA5B1")) << "a handle at rest: text2";
    EXPECT_EQ(image.pixelColor(high, cy), QColor("#9AA5B1"));
}

// ------------------------------------------------------------- the strip
// The symbol button may clip a long symbol; its tooltip names it in full. A
// programmatic change shows without submitting.
TEST(ChartHeader, SymbolTooltipNamesTheFullSymbolAndProgrammaticChangesDoNotSubmit) {
    StripView strip;
    QSignalSpy submitted(&strip.model, &HeaderStripModel::symbolSubmitted);
    EXPECT_EQ(strip.model.symbolToolTip(), "BTC-USD");
    strip.model.setSymbolText("FARTCOIN-USD");
    settleViews();
    EXPECT_EQ(strip.model.symbolToolTip(), "FARTCOIN-USD");
    EXPECT_EQ(strip.control("headerSymbol")->property("text").toString(), "FARTCOIN-USD");
    EXPECT_EQ(strip.control("headerSymbol")->property("tip").toString(), "FARTCOIN-USD");
    strip.model.setSymbolText({});
    EXPECT_EQ(strip.model.symbolToolTip(), "Search Symbol");
    EXPECT_TRUE(submitted.isEmpty());
}

// Every strip control carries today's tooltip text, and the strip's owner shows the
// tooltip of the control under the pointer, enabled or not (a disabled control says why).
TEST(ChartHeader, EveryControlHasItsTooltipAndDisabledControlsSayWhy) {
    StripView strip(3200, 200);
    strip.model.setModeState({true, false, false}); // candles off: its options still live
    strip.model.setFullscreen(false);
    strip.model.setTickSelectorState({true, {}, 500, 500, {500, 1000}, 100, {}});
    settleViews();
    const std::vector<std::pair<const char *, QString>> tips{
        {"headerCandles", "Candles"}, {"headerHeatmap", "Heatmap"}, {"headerFootprint", "Footprint"},
        {"headerProfiles", "Market profile from the trade feed (TPO and volume)"},
        {"headerCandlesMenu", "Candle style: Candle"},
        {"headerHeatmapMenu", "Heatmap options: tick $5, liquidity 0.05 – 50 BTC, Tide palette, extend off"},
        {"headerFootprintMenu", "Footprint options: numbers on, fill by brightness, brightness per candle, spine candle, dust 2,500 USD"},
        {"headerProfileMenu", "Market profile options: Time, 15m squares, Day, naked levels Off"},
        {"headerLayouts", "Save, restore or reset a workspace layout"}, {"headerScreenshot", "Save chart PNG and copy the image"},
        {"headerFullscreen", "Enter fullscreen (F11)"}, {"headerSettings", "Chart menu: settings, order flow, overlays and layouts"},
        {"headerPointer", "Crosshair pointer: click for the regular arrow"},
        {"headerSymbol", "BTC-USD"}};
    for (const auto &[name, tip] : tips) {
        SCOPED_TRACE(name);
        auto *item = strip.control(name);
        ASSERT_TRUE(item);
        EXPECT_EQ(item->property("tip").toString(), tip);
    }
    auto *header = strip.view.rootObject();
    for (const char *name : {"headerHeatmap", "headerCandlesMenu", "headerHeatmapMenu"}) {
        SCOPED_TRACE(name);
        QTest::mouseMove(&strip.view, strip.center(strip.control(name)));
        settleViews();
        EXPECT_EQ(header->property("tipItem").value<QQuickItem *>(), strip.control(name));
        EXPECT_TRUE(header->property("tipPointer").value<QQuickItem *>());
    }
    QTest::mouseMove(&strip.view, QPoint(3100, 150)); // below the strip
    settleViews();
    EXPECT_FALSE(header->property("tipItem").value<QQuickItem *>());
}

// "On" is never a box. Every on layer has its colour icon and the amber underline, regardless
// of the mode controller's primary field. The current timeframe has a teal underline.
// The trade-feed profiles toggle (MP) sits after the layers and marks like them; its options
// chevron names the current measure in its tooltip.
TEST(ChartHeader, ProfilesToggleMarksLikeLayersAndOffersTheMeasure) {
    StripView strip(1920);
    strip.model.setChartAttached(true);
    strip.model.setModeState({true, true, true});
    settleViews();
    auto *toggle = strip.control("headerProfiles");
    ASSERT_TRUE(toggle);
    const auto mark = [&] { return toggle->property("mark").toString(); };
    const auto ink = [&] { return toggle->property("ink").value<QColor>(); };
    EXPECT_EQ(mark(), "");
    EXPECT_EQ(ink(), QColor("#9AA5B1")) << "off: text2 ink";
    EXPECT_TRUE(toggle->findChild<QQuickItem *>("layerIcon")->property("source").toString().contains("/color/"))
        << "off: the colour icon too (the underline alone says on)";
    ASSERT_TRUE(strip.control("headerProfileMenu")) << "MP's chevron shows while MP is off, like every layer's";
    QSignalSpy toggled(&strip.model, &HeaderStripModel::profilesToggled);
    strip.click("headerProfiles");
    ASSERT_EQ(toggled.count(), 1);
    EXPECT_TRUE(toggled[0][0].toBool());
    EXPECT_TRUE(strip.model.profiles());
    EXPECT_EQ(mark(), "layer");
    EXPECT_EQ(toggle->findChild<QQuickItem *>("mark")->property("color").value<QColor>(), QColor("#C58A1E"));
    EXPECT_TRUE(toggle->findChild<QQuickItem *>("layerIcon")->property("source").toString().contains("/color/"))
        << "on: the colour icon";
    ASSERT_TRUE(strip.control("headerProfileMenu"));
    EXPECT_TRUE(strip.control("headerProfileMenu")->property("tip").toString().contains("Time"));
    strip.model.setProfileState(true, "volume");
    settleViews();
    EXPECT_TRUE(strip.control("headerProfileMenu")->property("tip").toString().contains("Volume"));
    EXPECT_EQ(strip.model.modeState(), (Mode{true, true, true})) << "profiles never change the primary layer modes";
    strip.click("headerProfiles");
    ASSERT_EQ(toggled.count(), 2);
    EXPECT_FALSE(toggled[1][0].toBool());
    EXPECT_EQ(mark(), "");
}

// The heatmap's Extend is the Heatmap menu's first entry (checkable, the extend icon), live
// while the heatmap is off. A pick saves extendHeatmap (off by default), which reaches the
// chart's heatmap layer; a settings change from elsewhere (the Agent API's settings route)
// shows as its check. The strip has no Extend button any more.
TEST(ChartHeader, HeatmapMenuExtendPersistsAndReachesTheLayer) {
    StripView strip(1920);
    TempStore t;
    HeatmapSettingsModel settings(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    ASSERT_TRUE(renderer.gpuHeatmapLayer());
    HeatmapChartControls controls(&settings);
    controls.setRenderer(&renderer);
    controls.setHeader(&strip.model);
    settleViews();
    ASSERT_TRUE(strip.model.heatmap());
    EXPECT_FALSE(strip.control("headerHeatmapExtend")) << "no strip button";
    QMenu *menu = strip.model.heatmapMenu();
    ASSERT_FALSE(menu->actions().isEmpty());
    QAction *extend = menu->actions().first();
    EXPECT_EQ(extend->objectName(), "heatmapMenuExtend") << "the menu's first entry";
    EXPECT_EQ(extend->text(), "Extend to price axis");
    EXPECT_TRUE(extend->isCheckable());
    EXPECT_FALSE(extend->icon().isNull()) << "the extend icon";
    emit menu->aboutToShow();
    EXPECT_FALSE(extend->isChecked()) << "off by default";
    EXPECT_FALSE(settings.settings().extendHeatmap);
    strip.click("headerHeatmapMenu");
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs)) << "the chevron opens the Heatmap menu";
    QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(extend).center());
    EXPECT_FALSE(menu->isVisible());
    EXPECT_TRUE(settings.settings().extendHeatmap);
    EXPECT_TRUE(t.reload().extendHeatmap) << "saved";
    EXPECT_TRUE(renderer.gpuHeatmapLayer()->settings().extendHeatmap) << "reaches the heatmap layer";
    emit menu->aboutToShow();
    EXPECT_TRUE(extend->isChecked());
    EXPECT_TRUE(renderer.layers()->heatmapEnabled()) << "an option of the heatmap, not a layer switch";
    EXPECT_TRUE(strip.model.heatmapMenuTip().contains("extend on"));
    ASSERT_TRUE(settings.apply({{"extendHeatmap", false}}).isEmpty());
    emit menu->aboutToShow();
    EXPECT_FALSE(extend->isChecked());
    EXPECT_FALSE(renderer.gpuHeatmapLayer()->settings().extendHeatmap);
    renderer.layers()->setHeatmapEnabled(false);
    settleViews();
    emit menu->aboutToShow();
    EXPECT_TRUE(extend->isEnabled()) << "live while the heatmap is off";
    extend->trigger();
    EXPECT_TRUE(t.reload().extendHeatmap) << "set while the layer is off";
}

// MP's options are one menu behind a chevron right after MP, shown whether MP is on or off,
// like every layer's chevron. At the owner's 1920 px nothing shortens: every timeframe stays.
// The menu has Measure, Squares, Session and Naked levels sections;
// a click opens it under its control and each pick reaches the model. The old per-choice
// buttons and the retired TPO/VP toggles are gone.
TEST(ChartHeader, MpOptionsMenuHoldsEverySectionAndFitsAt1920) {
    StripView strip(1920);
    strip.model.setChartAttached(true);
    settleViews();
    for (const char *retired : {"headerTpo", "headerVolumeProfile", "headerTpoSession", "headerTpoLayout",
                                "headerProfileMeasure", "headerProfileSquares", "headerProfileSession", "headerProfileNaked"})
        EXPECT_FALSE(strip.control(retired)) << retired;
    EXPECT_TRUE(strip.control("headerProfileMenu")) << "shown while MP is off";
    strip.click("headerProfiles");
    ASSERT_TRUE(strip.model.profiles());
    for (const char *kept : {"headerTimeframe100", "headerTimeframe86400000", "headerCandlesMenu", "headerHeatmapMenu",
                             "headerFootprintMenu", "headerProfileMenu"})
        EXPECT_TRUE(strip.control(kept)) << kept << " stays on the strip at 1920 px with MP on";
    EXPECT_FALSE(strip.control("headerTimeframeMenu")) << "the timeframe row does not shorten";
    const auto x = [&](const char *name) {
        auto *item = strip.control(name);
        EXPECT_TRUE(item) << name << " is not shown";
        return item ? item->mapToScene(QPointF(0, 0)).x() : std::numeric_limits<double>::quiet_NaN();
    };
    EXPECT_LT(x("headerProfiles"), x("headerProfileMenu"));
    EXPECT_LT(x("headerProfileMenu"), x("headerTimeframe100"));
    EXPECT_TRUE(strip.control("headerProfileMenu")->property("caption").toString().isEmpty());
    EXPECT_EQ(strip.control("headerProfileMenu")->property("tip").toString(),
              "Market profile options: Time, 15m squares, Day, naked levels Off");

    auto *menu = strip.model.profileMenu();
    ASSERT_TRUE(menu);
    QStringList sections;
    for (auto *action : menu->actions())
        if (action->objectName() == "headerProfileMenuSection") sections << action->text();
    EXPECT_EQ(sections, (QStringList{"Measure", "Squares", "Session", "Naked levels"}));
    EXPECT_EQ(menuEntries(menu), (QStringList{"Measure", "Time", "Volume", "|", "Squares", "15 min", "30 min", "|",
                                              "Session", "Day", "Week", "Month", "Sessions", "|",
                                              "Naked levels", "Off", "nPOC", "nPOC+VA", "|",
                                              "Market profile settings…"}));
    QSignalSpy measure(&strip.model, &HeaderStripModel::profileMeasureSelected);
    QSignalSpy squares(&strip.model, &HeaderStripModel::profileSquaresSelected);
    QSignalSpy session(&strip.model, &HeaderStripModel::profileSessionSelected);
    QSignalSpy naked(&strip.model, &HeaderStripModel::profileNakedSelected);
    const auto pick = [&](const QString &text) {
        strip.click("headerProfileMenu");
        ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs)) << "a click opens the MP menu";
        QAction *found = nullptr;
        for (auto *action : menu->actions()) if (action->text() == text) found = action;
        ASSERT_TRUE(found) << text.toStdString();
        EXPECT_TRUE(found->isEnabled());
        found->trigger();
        closeMenus();
    };
    pick("Volume");
    pick("30 min");
    pick("Week");
    pick("nPOC");
    ASSERT_EQ(measure.size(), 1); EXPECT_EQ(measure[0][0].toString(), "volume");
    ASSERT_EQ(squares.size(), 1); EXPECT_EQ(squares[0][0].toString(), "30m");
    ASSERT_EQ(session.size(), 1); EXPECT_EQ(session[0][0].toString(), "week");
    ASSERT_EQ(naked.size(), 1); EXPECT_EQ(naked[0][0].toString(), "poc");
    // The keyboard through the real popup: it takes focus on the first choice (titles are
    // not selectable), arrows and W/S move, Enter picks.
    strip.activate();
    strip.click("headerProfileMenu");
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible() && menu->hasFocus(); }, kHangMs));
    const auto press = [](Qt::Key key) {
        auto *target = QApplication::focusWidget();
        ASSERT_TRUE(target);
        QTest::keyClick(target, key);
        QTest::qWait(10);
    };
    ASSERT_TRUE(menu->activeAction());
    EXPECT_EQ(menu->activeAction()->text(), "Time");
    press(Qt::Key_Down);
    EXPECT_EQ(menu->activeAction()->text(), "Volume");
    press(Qt::Key_W);
    EXPECT_EQ(menu->activeAction()->text(), "Time");
    press(Qt::Key_S);
    press(Qt::Key_S);
    EXPECT_EQ(menu->activeAction()->text(), "15 min") << "the Squares title is skipped";
    press(Qt::Key_Up);
    press(Qt::Key_Return);
    ASSERT_EQ(measure.size(), 2);
    EXPECT_EQ(measure[1][0].toString(), "volume");
    EXPECT_FALSE(menu->isVisible());

    // What the chart draws: the checks and the tooltip follow, and send no user choice.
    strip.model.setProfileState(true, "volume");
    strip.model.setProfileLook("30m", "week");
    strip.model.setProfileNaked("all");
    settleViews();
    emit strip.model.controlsMenu()->aboutToShow();
    QStringList checked;
    for (auto *action : menu->actions()) if (action->isChecked()) checked << action->text();
    EXPECT_EQ(checked, (QStringList{"Volume", "30 min", "Week", "nPOC+VA"}));
    EXPECT_EQ(strip.control("headerProfileMenu")->property("tip").toString(),
              "Market profile options: Volume, 30m squares, Week, naked levels nPOC+VA");
    EXPECT_EQ(squares.size(), 1) << "chart synchronization sends no user choice";
    strip.model.setChartAttached(false);
    emit strip.model.controlsMenu()->aboutToShow();
    for (auto *action : menu->actions())
        if (!action->isSeparator())
            EXPECT_EQ(action->isEnabled(), action->objectName() == "profileMenuSettings") << "no chart, no choice; settings stay live";
}

// Hover fills but keeps the ink (text on, text2 off); a disabled control is dim and unmarked.
TEST(ChartHeader, OnStatesAreInkAndUnderlinesNeverFills) {
    StripView strip(1920);
    strip.model.setModeState({true, true, true}); // heatmap, footprint, candles
    strip.model.setPrimaryField(1);
    settleViews();
    const auto mark = [&](const char *name) { return strip.control(name)->property("mark").toString(); };
    const auto markColor = [&](const char *name) {
        return strip.control(name)->findChild<QQuickItem *>("mark")->property("color").value<QColor>();
    };
    const auto ink = [&](const char *name) { return strip.control(name)->property("ink").value<QColor>(); };
    EXPECT_EQ(mark("headerFootprint"), "layer");
    EXPECT_EQ(markColor("headerFootprint"), QColor("#C58A1E"));
    EXPECT_EQ(ink("headerFootprint"), QColor("#E6EDF3"));
    EXPECT_EQ(mark("headerHeatmap"), "layer");
    EXPECT_EQ(markColor("headerHeatmap"), QColor("#C58A1E"));
    EXPECT_EQ(ink("headerHeatmap"), QColor("#E6EDF3"));
    EXPECT_EQ(mark("headerCandles"), "layer");
    EXPECT_EQ(markColor("headerCandles"), QColor("#C58A1E"));
    EXPECT_EQ(ink("headerCandles"), QColor("#E6EDF3"));
    EXPECT_EQ(ink("headerProfiles"), QColor("#9AA5B1")) << "off";
    int amberMarks = 0, greyMarks = 0;
    for (const char *name : {"headerCandles", "headerHeatmap", "headerFootprint", "headerProfiles"})
        if (!mark(name).isEmpty()) {
            amberMarks += markColor(name) == QColor("#C58A1E");
            greyMarks += markColor(name) == QColor("#8B929C");
        }
    EXPECT_EQ(amberMarks, 3);
    EXPECT_EQ(greyMarks, 0);
    strip.model.setPrimaryField(0); // another primary field changes no on-layer marks
    settleViews();
    EXPECT_EQ(mark("headerFootprint"), "layer");
    EXPECT_EQ(mark("headerHeatmap"), "layer");
    EXPECT_EQ(mark("headerCandles"), "layer");
    EXPECT_EQ(mark("headerProfiles"), "");
    EXPECT_EQ(ink("headerFootprint"), QColor("#E6EDF3"));
    strip.model.setPrimaryField(1);
    strip.model.setModeState({true, false, true});
    settleViews();
    EXPECT_EQ(strip.model.primaryField(), 1);
    EXPECT_EQ(mark("headerFootprint"), "") << "off: no underline";
    EXPECT_EQ(ink("headerFootprint"), QColor("#9AA5B1")) << "off: text2 ink";
    EXPECT_EQ(mark("headerCandles"), "layer");
    EXPECT_EQ(mark("headerHeatmap"), "layer");
    EXPECT_EQ(markColor("headerCandles"), QColor("#C58A1E"));
    EXPECT_EQ(markColor("headerHeatmap"), QColor("#C58A1E"));
    EXPECT_EQ(ink("headerCandles"), QColor("#E6EDF3"));
    EXPECT_EQ(ink("headerHeatmap"), QColor("#E6EDF3"));
    strip.model.setModeState({true, true, true});
    strip.model.setProfileState(true, "time");
    settleViews();
    for (const char *name : {"headerFootprint", "headerProfiles"}) {
        EXPECT_EQ(mark(name), "layer") << name;
        EXPECT_EQ(markColor(name), QColor("#C58A1E")) << name;
        EXPECT_EQ(ink(name), QColor("#E6EDF3")) << name;
    }
    strip.model.setProfileState(false, "time");
    strip.model.setTimeframeMs(60000);
    settleViews();
    EXPECT_EQ(mark("headerTimeframe60000"), "choice");
    EXPECT_EQ(markColor("headerTimeframe60000"), QColor("#0E9EB4"));
    EXPECT_EQ(mark("headerTimeframe300000"), "");
    for (auto *item : strip.strip()->findChildren<QQuickItem *>()) {
        if (item->objectName() == "mark" && item->isVisible()) {
            const QRectF r = item->mapRectToItem(strip.strip(), QRectF(0, 0, item->width(), item->height()));
            EXPECT_EQ(r.bottom(), 40) << "on the strip's bottom edge, above the 1 px edge line";
            EXPECT_EQ(r.height(), 2);
        }
    }
    for (const char *name : {"headerHeatmap", "headerFootprint", "headerTimeframe60000"}) {
        auto *face = strip.control(name)->findChild<QQuickItem *>("face");
        ASSERT_TRUE(face) << name;
        EXPECT_EQ(face->property("color").value<QColor>().alpha(), 0) << name << ": no fill for on";
    }
    const QColor offInk = ink("headerProfiles");
    strip.control("headerProfiles")->setProperty("forceState", "hover");
    strip.control("headerFootprint")->setProperty("forceState", "hover");
    settleViews();
    EXPECT_EQ(ink("headerProfiles"), offInk) << "hover keeps an off layer's ink";
    EXPECT_EQ(ink("headerFootprint"), QColor("#E6EDF3")) << "hover keeps an on layer's ink";
    EXPECT_EQ(mark("headerFootprint"), "layer");
    strip.model.setChartAttached(false);
    settleViews();
    EXPECT_EQ(mark("headerFootprint"), "") << "disabled: no underline";
    EXPECT_EQ(mark("headerTimeframe60000"), "");
    EXPECT_EQ(ink("headerFootprint"), QColor("#4A525B"));
}

// The pointer (TOKENS.md, Pointer): one SVG icon toggle immediately left of Candles, in the
// layers' 28 px control and 2 px gap. The icon is the active mode; every activation (click,
// Space, Return) asks for the other one (crosshairSelected); the tooltip and accessible name
// say the mode and the action. Owner state never emits; no chart, no toggle.
TEST(ChartHeader, PointerToggleShowsTheActiveModeLeftOfCandlesAndSwitchesOnEveryActivation) {
    StripView strip(1920);
    strip.model.setChartAttached(true);
    settleViews();
    EXPECT_FALSE(strip.control("headerCrosshair")) << "one toggle, not two buttons";
    EXPECT_FALSE(strip.control("headerArrow"));
    auto *toggle = strip.control("headerPointer");
    ASSERT_TRUE(toggle);
    auto *candles = strip.control("headerCandles");
    const QRectF t = strip.globalRect(toggle), c = strip.globalRect(candles);
    EXPECT_DOUBLE_EQ(c.left() - t.right(), 2) << "immediately left of Candles, the layers' gap";
    EXPECT_DOUBLE_EQ(t.top(), c.top());
    EXPECT_EQ(toggle->width(), 28) << "the layer buttons' size";
    auto *icon = toggle->findChild<QQuickItem *>("layerIcon");
    ASSERT_TRUE(icon);
    EXPECT_EQ(icon->width(), 20);
    EXPECT_TRUE(toggle->property("text").toString().isEmpty());
    EXPECT_EQ(toggle->property("mark").toString(), "") << "the icon says the mode: no underline";
    const auto expect = [&](bool crosshair) {
        SCOPED_TRACE(crosshair ? "crosshair" : "arrow");
        const QString source = QString(":/header-icons/color/%1.svg").arg(crosshair ? "crosshair" : "arrow");
        EXPECT_EQ(icon->property("source").toString(), source);
        EXPECT_TRUE(QFile::exists(source));
        EXPECT_EQ(toggle->property("tip").toString(), crosshair ? "Crosshair pointer: click for the regular arrow"
                                                                : "Arrow pointer: click for the crosshair");
        EXPECT_EQ(toggle->property("accessibleName").toString(),
                  crosshair ? "Pointer: crosshair, activate for the arrow" : "Pointer: arrow, activate for the crosshair");
        EXPECT_EQ(strip.model.crosshair(), crosshair);
    };
    expect(true); // on by default
    QSignalSpy selected(&strip.model, &HeaderStripModel::crosshairSelected);
    strip.click("headerPointer");
    ASSERT_EQ(selected.size(), 1);
    EXPECT_FALSE(selected.takeFirst().at(0).toBool());
    settleViews();
    expect(false);
    strip.click("headerPointer");
    ASSERT_EQ(selected.size(), 1);
    EXPECT_TRUE(selected.takeFirst().at(0).toBool());
    settleViews();
    expect(true);
    strip.activate();
    toggle->forceActiveFocus();
    QTest::keyClick(&strip.view, Qt::Key_Space);
    settleViews();
    expect(false);
    QTest::keyClick(&strip.view, Qt::Key_Return);
    settleViews();
    expect(true);
    EXPECT_EQ(selected.size(), 2) << "each key activation toggles too";
    selected.clear();
    strip.model.setCrosshair(false); // the setting changed elsewhere (dialog, API)
    settleViews();
    EXPECT_TRUE(selected.isEmpty()) << "owner state is no intent";
    expect(false);
    strip.model.setChartAttached(false);
    settleViews();
    EXPECT_FALSE(toggle->isEnabled());
    strip.click("headerPointer");
    EXPECT_TRUE(selected.isEmpty()) << "no chart: nothing to point at";
    expect(false);
}

// The layer buttons are the owner's icons (TOKENS.md, Layer icons): always the colour SVG, on and
// off alike (the amber underline alone says on), dimmed to iconOffOpacity while disabled; the old
// word is the tooltip and the accessible name, and no button draws text.
// The icon is rasterised at device pixels (20 px at 1x). The Candles icon shows the candle style.
TEST(ChartHeader, LayerButtonsShowTheirIconPerState) {
    StripView strip(1920);
    strip.model.setChartAttached(true);
    strip.model.setModeState({true, false, true}); // heatmap and candles on, footprint off
    settleViews();
    struct Layer { const char *name, *icon, *tip, *accessible; };
    const std::vector<Layer> layers{
        {"headerCandles", "candles", "Candles", "Candles"},
        {"headerHeatmap", "heatmap", "Heatmap", "Heatmap"},
        {"headerFootprint", "footprint", "Footprint", "Footprint"},
        {"headerProfiles", "mp", "Market profile from the trade feed (TPO and volume)", "MP"}};
    const auto icon = [&](const char *name) -> QQuickItem * {
        auto *control = strip.control(name);
        return control ? control->findChild<QQuickItem *>("layerIcon") : nullptr;
    };
    for (const auto &layer : layers) {
        SCOPED_TRACE(layer.name);
        auto *control = strip.control(layer.name);
        ASSERT_TRUE(control);
        ASSERT_TRUE(icon(layer.name)) << "an icon button";
        EXPECT_TRUE(icon(layer.name)->isVisible());
        EXPECT_TRUE(control->property("text").toString().isEmpty()) << "no word on the strip";
        EXPECT_EQ(control->property("tip").toString(), layer.tip);
        EXPECT_EQ(control->property("accessibleName").toString(), layer.accessible);
        EXPECT_EQ(control->width(), 28) << "20 px icon in the 28 px control";
        EXPECT_EQ(icon(layer.name)->width(), 20);
        const int devicePx = int(std::lround(20 * strip.view.effectiveDevicePixelRatio()));
        EXPECT_EQ(icon(layer.name)->property("rasterSize").toSize(), QSize(devicePx, devicePx)) << "device pixels";
    }
    const auto expectIcon = [&](const char *name, const QString &file, double opacity = 1.0) {
        SCOPED_TRACE(name);
        auto *item = icon(name);
        EXPECT_EQ(item->property("source").toString(), QString(":/header-icons/color/%1.svg").arg(file));
        EXPECT_FALSE(item->property("tinted").isValid()) << "no tint: the SVG's own colours";
        EXPECT_DOUBLE_EQ(item->opacity(), opacity);
    };
    const auto mark = [&](const char *name) { return strip.control(name)->property("mark").toString(); };
    expectIcon("headerCandles", "candles");
    expectIcon("headerHeatmap", "heatmap");
    expectIcon("headerFootprint", "footprint"); // off: the same colour icon
    expectIcon("headerProfiles", "mp");
    EXPECT_EQ(mark("headerCandles"), "layer") << "on is the amber underline";
    EXPECT_EQ(mark("headerFootprint"), "") << "off: no underline, the only difference";
    // The candle style picks the Candles icon, on and off.
    strip.model.setCandleStyle(1);
    settleViews();
    expectIcon("headerCandles", "candles-hollow");
    strip.model.setCandleStyle(2);
    strip.model.setModeState({true, false, false});
    settleViews();
    expectIcon("headerCandles", "candles-line");
    // Disabled (every layer without a chart): the colour icon, dimmed.
    strip.model.setChartAttached(false);
    settleViews();
    expectIcon("headerCandles", "candles-line", 0.35);
    expectIcon("headerHeatmap", "heatmap", 0.35);
    strip.model.setChartAttached(true);
    strip.model.setCandleStyle(0);
    settleViews();
}

// The candle style is the Candles chevron's menu: Candle, Hollow and Line, checkable, each
// with its colour icon. A pick reaches the chart, changes the
// Candles icon and is saved (candleStyle): a restart (a new model over the same store, a new
// chart and strip) draws and shows it. The strip's "Bars" button and the gear's "Candle style"
// submenu are gone.
TEST(ChartHeader, CandleStyleMenuChangesTheIconAndSurvivesARestart) {
    StripView strip(1920);
    TempStore t;
    HeatmapSettingsModel settings(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&settings);
    controls.setRenderer(&renderer);
    controls.setHeader(&strip.model);
    settleViews();
    EXPECT_FALSE(strip.control("headerCandleStyle")) << "no Bars button";
    emit strip.model.chartMenu()->aboutToShow();
    EXPECT_FALSE(strip.model.chartMenu()->findChild<QMenu *>("chartMenuCandleStyle")) << "not in the gear";
    EXPECT_FALSE(menuEntries(strip.model.chartMenu()).contains("Candle style"));
    EXPECT_EQ(settings.settings().candleStyle, "candle") << "the default";
    const auto candlesIcon = [&](StripView &view) {
        return view.control("headerCandles")->findChild<QQuickItem *>("layerIcon")->property("source").toString();
    };
    EXPECT_EQ(candlesIcon(strip), ":/header-icons/color/candles.svg");
    QMenu *menu = strip.model.candlesMenu();
    strip.click("headerCandlesMenu");
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs)) << "the chevron opens the Candles menu";
    EXPECT_EQ(menuEntries(menu), (QStringList{"Candle", "Hollow", "Line", "|", "Candle settings…", "Volume settings…"}));
    for (auto *a : menu->actions().first(3)) {
        EXPECT_TRUE(a->isCheckable()) << a->text().toStdString();
        EXPECT_FALSE(a->icon().isNull()) << a->text().toStdString();
        EXPECT_TRUE(a->isIconVisibleInMenu());
    }
    EXPECT_TRUE(menu->actions()[0]->isChecked());
    QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(menu->actions()[1]).center());
    settleViews();
    EXPECT_FALSE(menu->isVisible());
    EXPECT_EQ(renderer.candles()->candleStyle(), 1) << "the chart draws hollow candles";
    EXPECT_EQ(settings.settings().candleStyle, "hollow");
    EXPECT_EQ(t.reload().candleStyle, "hollow") << "saved";
    EXPECT_EQ(candlesIcon(strip), ":/header-icons/color/candles-hollow.svg") << "the icon shows the style";
    EXPECT_EQ(strip.model.candlesMenuTip(), "Candle style: Hollow");
    emit menu->aboutToShow();
    EXPECT_TRUE(menu->actions()[1]->isChecked());
    EXPECT_FALSE(menu->actions()[0]->isChecked());
    // Another surface (the settings dialog, QML) sets the chart: saved and shown too.
    renderer.candles()->setCandleStyle(2);
    QCoreApplication::processEvents();
    controls.syncNow();
    settleViews();
    EXPECT_EQ(t.reload().candleStyle, "line");
    EXPECT_EQ(candlesIcon(strip), ":/header-icons/color/candles-line.svg");
    // Restart: a new model over the same saved settings, a new chart and a new strip.
    QSettings again(t.path, QSettings::IniFormat);
    HeatmapSettingsStore store(again);
    HeatmapSettingsModel restarted(store, "main", t.config);
    EXPECT_EQ(restarted.settings().candleStyle, "line");
    StripView second(1920);
    UnifiedGridRenderer secondChart;
    HeatmapChartControls secondControls(&restarted);
    secondControls.setRenderer(&secondChart);
    secondControls.setHeader(&second.model);
    settleViews();
    EXPECT_EQ(secondChart.candles()->candleStyle(), 2) << "the restarted chart draws the saved style";
    EXPECT_EQ(candlesIcon(second), ":/header-icons/color/candles-line.svg");
}

// The retired header icon A/B: a saved key from before is ignored on load like any unknown
// key (no reader keeps it alive), and the settings route refuses it as unknown.
TEST(ChartHeader, ARetiredIconStyleKeyIsIgnoredOnLoad) {
    TempStore t;
    t.settings.setValue("heatmap/main/headerIconStyle", "monoAmber");
    t.settings.setValue("heatmap/main/candleStyle", "line");
    t.settings.setValue("heatmap/main/palettePreset", "Ocean");
    const auto loaded = t.reload();
    EXPECT_EQ(loaded.candleStyle, "line") << "the keys around it load";
    EXPECT_EQ(loaded.palettePreset, "Ocean");
    HeatmapSettingsModel settings(t.store, "main", t.config);
    EXPECT_EQ(settings.settings().candleStyle, "line");
    EXPECT_FALSE(settings.apply({{"headerIconStyle", "monoAmber"}}).isEmpty()) << "an unknown key";
    EXPECT_FALSE(heatmap::settingsJson(settings.settings()).contains("headerIconStyle"));
}

// MP's options menu: the Squares, Session and Naked levels headings carry the set's colour
// icons (Measure has none in the set). A heading is a disabled row, so its icon draws as every
// disabled menu icon: its colours at iconOffOpacity.
TEST(ChartHeader, MpMenuSectionsCarryTheOwnersIcons) {
    HeaderStripModel model;
    QMenu *menu = model.profileMenu();
    ASSERT_TRUE(menu);
    QMap<QString, QAction *> headings;
    for (auto *a : menu->actions())
        if (a->objectName() == "headerProfileMenuSection") headings[a->text()] = a;
    ASSERT_EQ(headings.keys(), (QStringList{"Measure", "Naked levels", "Session", "Squares"}));
    EXPECT_TRUE(headings["Measure"]->icon().isNull());
    const std::map<QString, QString> files{{"Squares", "squares"}, {"Session", "sessions"}, {"Naked levels", "naked-levels"}};
    for (const auto &[name, file] : files) {
        SCOPED_TRACE(name.toStdString());
        QAction *heading = headings[name];
        ASSERT_FALSE(heading->icon().isNull());
        EXPECT_FALSE(heading->isEnabled());
        EXPECT_TRUE(heading->isIconVisibleInMenu());
        // As the disabled heading draws it: every painted pixel dimmed, the colours kept.
        const QImage drawn = heading->icon().pixmap(QSize(16, 16), 1.0, QIcon::Disabled).toImage();
        const QImage want = HeaderSvgIcon::rasterize(headerIconPath(file), {16, 16}, headertokens::iconOffOpacity);
        ASSERT_FALSE(want.isNull());
        EXPECT_EQ(drawn.convertToFormat(want.format()), want) << "the colour SVG at iconOffOpacity";
        int maxAlpha = 0, saturation = 0;
        for (int y = 0; y < drawn.height(); ++y)
            for (int x = 0; x < drawn.width(); ++x) {
                const QColor c = drawn.pixelColor(x, y); // un-premultiplied
                maxAlpha = std::max(maxAlpha, c.alpha());
                if (c.alpha() > 60) saturation = std::max(saturation, c.hsvSaturation());
            }
        EXPECT_GT(maxAlpha, 0);
        EXPECT_LE(maxAlpha, int(std::lround(headertokens::iconOffOpacity * 255)) + 1) << "dimmed, not full strength";
        EXPECT_GT(saturation, 120) << "colour, not a greyed disabled icon";
    }
}

// The longest horizontal run of onLayerMark (#C58A1E) pixels in an entry's icon column (its
// left 30 px), in logical pixels: the checked-icon underline, which no icon draws.
int amberRun(QMenu *menu, QAction *action) {
    const QImage pixels = menu->grab().toImage();
    const qreal dpr = pixels.devicePixelRatio();
    const QRect row = menu->actionGeometry(action);
    int best = 0;
    // Search the underline strip. The Extend artwork itself contains an amber
    // arrow whose antialiased pixels can match the mark colour at high DPI.
    const int belowIcon = row.center().y() + headertokens::menuIconPx / 2 - 1;
    for (int y = int(belowIcon * dpr); y < int((row.bottom() + 1) * dpr); ++y) {
        int run = 0;
        for (int x = int(row.left() * dpr); x < int((row.left() + 30) * dpr); ++x) {
            const QColor c = pixels.pixelColor(x, y);
            const bool amber = std::abs(c.red() - 0xC5) <= 6 && std::abs(c.green() - 0x8A) <= 6 && std::abs(c.blue() - 0x1E) <= 6;
            run = amber ? run + 1 : 0;
            best = std::max(best, run);
        }
    }
    return int(best / dpr);
}

// A checked checkable entry with an icon shows the header's "on" (TOKENS.md, Menus): Qt draws
// the icon in place of the check box, so the icon gets the 2 px onLayerMark underline, and an
// unchecked one none. Every such entry in the layer menus: the candle styles and Extend.
TEST(ChartHeader, CheckedIconEntriesInTheLayerMenusShowTheAmberUnderline) {
    const auto restore = qScopeGuard([] { closeMenus(); });
    HeaderStripModel model;
    model.setModeState({true, false, true});
    model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    int seen = 0, checked = 0;
    for (const bool extend : {false, true}) {
        model.setHeatmapExtend(extend);
        for (const char *which : {"candles", "heatmap", "footprint", "profile"}) {
            SCOPED_TRACE(::testing::Message() << which << " extend=" << extend);
            model.openMenu(which, nullptr);
            QMenu *menu = which == QLatin1String("candles")     ? model.candlesMenu()
                          : which == QLatin1String("heatmap")   ? model.heatmapMenu()
                          : which == QLatin1String("footprint") ? model.footprintMenu()
                                                                : model.profileMenu();
            ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs));
            for (QAction *action : menu->actions()) {
                if (!action->isCheckable() || action->icon().isNull() || !action->isIconVisibleInMenu()) continue;
                SCOPED_TRACE(action->text().toStdString());
                ++seen;
                checked += action->isChecked();
                const int run = amberRun(menu, action);
                if (action->isChecked()) EXPECT_GE(run, 14) << "an amber underline under the icon";
                else EXPECT_LT(run, 4) << "no underline when unchecked";
            }
            closeMenus();
        }
    }
    EXPECT_EQ(seen, 2 * 4) << "three candle styles and Extend, in both passes";
    EXPECT_EQ(checked, 2 + 1) << "one candle style each pass, Extend once";
}

// A runtime resource registered for one scope (unregistered on every exit, ASSERTs included).
struct ResourceRegistration {
    explicit ResourceRegistration(QString path) : path(std::move(path)), ok(QResource::registerResource(this->path)) {}
    ~ResourceRegistration() {
        if (ok) QResource::unregisterResource(path);
    }
    ResourceRegistration(const ResourceRegistration &) = delete;
    ResourceRegistration &operator=(const ResourceRegistration &) = delete;
    const QString path;
    const bool ok;
};

// Tick and Palette take an icon exactly when the owner's SVG is there: dropping
// resources/icons/header/color/tick.svg or palette.svg in (TOKENS.md) is the whole change, and
// this holds before and after the drop. The other cases build the model over a test-only icon
// folder (its constructor's iconRoot), never the production paths.
TEST(ChartHeader, TickAndPaletteTakeTheirIconWhenItsSvgIsAdded) {
    initHeaderIconResources(); // the production paths as the app has them
    const bool tickBefore = QFile::exists(headerIconPath("tick")), paletteBefore = QFile::exists(headerIconPath("palette"));
    const ResourceRegistration drop(QStringLiteral(SENTINEL_HEADER_ICON_DROP_RCC));
    {
        HeaderStripModel model;
        EXPECT_EQ(model.tickMenu()->menuAction()->icon().isNull(), !QFile::exists(headerIconPath("tick")));
        EXPECT_EQ(model.heatmapMenu()->findChild<QMenu *>("heatmapMenuPalette")->menuAction()->icon().isNull(),
                  !QFile::exists(headerIconPath("palette")));
    }
    // A folder with neither: no icon, no empty slot.
    {
        HeaderStripModel model(nullptr, ":/test-header-icon-none");
        EXPECT_TRUE(model.tickMenu()->menuAction()->icon().isNull());
        EXPECT_TRUE(model.heatmapMenu()->findChild<QMenu *>("heatmapMenuPalette")->menuAction()->icon().isNull());
    }
    // A folder with both.
    ASSERT_TRUE(drop.ok) << "the fixture resource";
    const QString root = ":/test-header-icon-drop";
    ASSERT_TRUE(QFile::exists(headerIconPath("tick", root)));
    EXPECT_EQ(QFile::exists(headerIconPath("tick")), tickBefore) << "the fixture leaves the production paths as they were";
    EXPECT_EQ(QFile::exists(headerIconPath("palette")), paletteBefore);
    HeaderStripModel model(nullptr, root);
    const auto colourAt = [](const QIcon &icon) { return icon.pixmap(QSize(16, 16), 1.0).toImage().pixelColor(8, 8); };
    QAction *tick = model.tickMenu()->menuAction();
    QAction *palette = model.heatmapMenu()->findChild<QMenu *>("heatmapMenuPalette")->menuAction();
    ASSERT_FALSE(tick->icon().isNull());
    ASSERT_FALSE(palette->icon().isNull());
    EXPECT_TRUE(tick->isIconVisibleInMenu());
    EXPECT_TRUE(palette->isIconVisibleInMenu());
    EXPECT_EQ(colourAt(tick->icon()), QColor("#2EBD85")) << "the dropped SVG, in its own colours";
    EXPECT_EQ(colourAt(palette->icon()), QColor("#F6465D"));
    EXPECT_FALSE(model.footprintMenu()->actions().contains(tick));
    auto *rows = model.footprintMenu()->findChild<QMenu *>("footprintMenuRows");
    ASSERT_TRUE(rows);
    EXPECT_EQ(colourAt(rows->menuAction()->icon()), QColor("#2EBD85"));
}

// A choice with an icon in the owner's set shows the icon, not its name (owner 2026-12-09), and
// a name with no SVG yet stays text until the SVG is added (no code change): addIconChoice over
// the Tick/Palette drop fixture and over a folder with neither.
TEST(ChartHeader, AChoiceIsItsIconWhenItsSvgExistsElseItsName) {
    const ResourceRegistration drop(QStringLiteral(SENTINEL_HEADER_ICON_DROP_RCC));
    ASSERT_TRUE(drop.ok) << "the fixture resource";
    QComboBox none;
    addIconChoice(&none, "Tick", "tick", 7, ":/test-header-icon-none");
    EXPECT_EQ(none.itemText(0), "Tick") << "no SVG: the name";
    EXPECT_TRUE(none.itemIcon(0).isNull());
    EXPECT_EQ(none.itemData(0).toInt(), 7);
    EXPECT_TRUE(none.accessibleName().isEmpty()) << "a text choice names itself";
    QComboBox dropped;
    addIconChoice(&dropped, "Tick", "tick", 7, ":/test-header-icon-drop");
    addIconChoice(&dropped, "Fire", "no-such-icon", 8, ":/test-header-icon-drop");
    EXPECT_TRUE(dropped.itemText(0).isEmpty()) << "the SVG: the icon alone";
    ASSERT_FALSE(dropped.itemIcon(0).isNull());
    EXPECT_EQ(dropped.itemIcon(0).pixmap(QSize(16, 16), 1.0).toImage().pixelColor(8, 8), QColor("#2EBD85"))
        << "the dropped SVG, in its own colours";
    EXPECT_EQ(dropped.iconSize(), QSize(16, 16)) << "drawn at the menu icon size";
    EXPECT_EQ(dropped.itemData(0, Qt::ToolTipRole).toString(), "Tick");
    EXPECT_EQ(dropped.itemData(0, Qt::AccessibleTextRole).toString(), "Tick");
    EXPECT_EQ(dropped.itemData(0).toInt(), 7);
    EXPECT_EQ(dropped.accessibleName(), "Tick") << "the closed combo shows no text: its name is the choice's";
    dropped.setCurrentIndex(1);
    EXPECT_EQ(dropped.currentText(), "Fire");
    EXPECT_TRUE(dropped.accessibleName().isEmpty()) << "a text choice: the name given for the icon is cleared";
    dropped.setCurrentIndex(0);
    EXPECT_EQ(dropped.accessibleName(), "Tick");
    EXPECT_TRUE(dropped.accessibleDescription().isEmpty()) << "the name announces the choice";
}

// The helper names an icon-only combo only while the caller has not: a name the caller set
// before the choices, or later, survives every selection, and the current choice is then
// announced in the accessible description. An unnamed combo still announces it as its name.
TEST(ChartHeader, AnIconChoiceComboKeepsTheNameItsCallerGaveIt) {
    const ResourceRegistration drop(QStringLiteral(SENTINEL_HEADER_ICON_DROP_RCC));
    ASSERT_TRUE(drop.ok) << "the fixture resource";
    const QString root = ":/test-header-icon-drop";
    const auto fill = [&](QComboBox &combo) {
        addIconChoice(&combo, "Tick", "tick", {}, root);
        addIconChoice(&combo, "Palette", "palette", {}, root);
        ASSERT_TRUE(combo.itemText(0).isEmpty() && combo.itemText(1).isEmpty()) << "both icon-only";
    };
    // Named before its choices.
    QComboBox named;
    named.setAccessibleName("Chart look");
    fill(named);
    EXPECT_EQ(named.accessibleName(), "Chart look");
    EXPECT_EQ(named.accessibleDescription(), "Tick");
    named.setCurrentIndex(1);
    EXPECT_EQ(named.accessibleName(), "Chart look") << "a selection keeps the caller's name";
    EXPECT_EQ(named.accessibleDescription(), "Palette");
    // Renamed after the helper named it.
    QComboBox renamed;
    fill(renamed);
    EXPECT_EQ(renamed.accessibleName(), "Tick");
    renamed.setAccessibleName("Chart look");
    renamed.setCurrentIndex(1);
    EXPECT_EQ(renamed.accessibleName(), "Chart look") << "the later name survives the next selection";
    EXPECT_EQ(renamed.accessibleDescription(), "Palette");
    renamed.setCurrentIndex(0);
    EXPECT_EQ(renamed.accessibleName(), "Chart look");
    EXPECT_EQ(renamed.accessibleDescription(), "Tick");
    // Unnamed: the current choice is the name.
    QComboBox unnamed;
    fill(unnamed);
    unnamed.setCurrentIndex(1);
    EXPECT_EQ(unnamed.accessibleName(), "Palette");
    EXPECT_TRUE(unnamed.accessibleDescription().isEmpty());
}

// The documented limit of addIconChoice (HeaderSvgIcon.hpp): ownership is told by text alone,
// so a caller name or description equal to the choice name the helper last set is taken as the
// helper's own and follows the selection. Pinned so that changing it is a deliberate decision.
TEST(ChartHeader, AnIconChoiceComboTakesACallerNameEqualToAChoiceAsItsOwn) {
    const ResourceRegistration drop(QStringLiteral(SENTINEL_HEADER_ICON_DROP_RCC));
    ASSERT_TRUE(drop.ok) << "the fixture resource";
    const QString root = ":/test-header-icon-drop";
    QComboBox combo;
    addIconChoice(&combo, "Tick", "tick", {}, root);
    addIconChoice(&combo, "Palette", "palette", {}, root);
    ASSERT_EQ(combo.accessibleName(), "Tick");
    combo.setAccessibleName("Tick"); // the caller's, but the same text as the helper's
    combo.setCurrentIndex(1);
    EXPECT_EQ(combo.accessibleName(), "Palette") << "taken as the helper's own: replaced";
    EXPECT_TRUE(combo.accessibleDescription().isEmpty());
    // The same for a description: a caller-named combo whose description equals the choice.
    QComboBox named;
    named.setAccessibleName("Chart look");
    addIconChoice(&named, "Tick", "tick", {}, root);
    addIconChoice(&named, "Palette", "palette", {}, root);
    ASSERT_EQ(named.accessibleDescription(), "Tick");
    named.setAccessibleDescription("Tick");
    named.setCurrentIndex(1);
    EXPECT_EQ(named.accessibleName(), "Chart look");
    EXPECT_EQ(named.accessibleDescription(), "Palette") << "taken as the helper's own: replaced";
}

// The setting shows the header icon alongside its style name. The open and
// closed combo remain accessible, and selections still persist as candleStyle.
TEST(ChartHeader, SettingsCandleStyleChoicesAreIconsNamedForTooltipsAndScreenReaders) {
    TempStore t;
    HeatmapSettingsModel settings(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&settings);
    controls.setRenderer(&renderer);
    auto &help = TooltipHelp::instance();
    const bool explanatory = help.explanatory();
    help.setExplanatory(false);
    QAccessible::setActive(true);
    const auto restore = qScopeGuard([&] {
        QAccessible::setActive(false);
        help.setExplanatory(explanatory);
    });
    HeatmapSettingsDialog dialog(&settings, &renderer);
    auto *combo = dialog.findChild<QComboBox *>("candleStyle");
    ASSERT_TRUE(combo);
    const QStringList names{"Candle", "Hollow", "Line"}, icons{"candles", "candles-hollow", "candles-line"};
    ASSERT_EQ(combo->count(), 3);
    const auto pixels = [](const QIcon &icon) { return icon.pixmap(QSize(16, 16), 1.0).toImage(); };
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE(names[i].toStdString());
        EXPECT_EQ(combo->itemText(i), names[i]);
        ASSERT_FALSE(combo->itemIcon(i).isNull());
        EXPECT_EQ(pixels(combo->itemIcon(i)), pixels(headerMenuIcon(icons[i]))) << "the header's colour icon";
        EXPECT_EQ(combo->itemData(i, Qt::ToolTipRole).toString(), names[i]);
        EXPECT_EQ(combo->itemData(i, Qt::AccessibleTextRole).toString(), names[i]);
    }
    // The open list reads each choice's name.
    QAccessibleInterface *list = QAccessible::queryAccessibleInterface(combo->view());
    ASSERT_TRUE(list);
    QStringList read;
    for (int i = 0; i < list->childCount(); ++i)
        if (QAccessibleInterface *cell = list->child(i); cell && cell->role() == QAccessible::ListItem)
            read << cell->text(QAccessible::Name);
    EXPECT_EQ(read, names);
    // The closed combo names its current style.
    QAccessibleInterface *closed = QAccessible::queryAccessibleInterface(combo);
    ASSERT_TRUE(closed);
    EXPECT_EQ(combo->currentIndex(), 0);
    EXPECT_EQ(combo->accessibleName(), "Candle");
    EXPECT_EQ(closed->text(QAccessible::Name), "Candle");
    EXPECT_EQ(combo->toolTip(), "Candle");
    combo->setCurrentIndex(1);
    EXPECT_EQ(closed->text(QAccessible::Name), "Hollow");
    EXPECT_EQ(combo->toolTip(), "Hollow");
    // The pick reaches the chart and is saved under the same key.
    QCoreApplication::processEvents();
    controls.syncNow();
    EXPECT_EQ(renderer.candles()->candleStyle(), 1);
    EXPECT_EQ(t.reload().candleStyle, "hollow");
    combo->setCurrentIndex(2);
    QCoreApplication::processEvents();
    controls.syncNow();
    EXPECT_EQ(t.reload().candleStyle, "line");
    EXPECT_EQ(closed->text(QAccessible::Name), "Line");
    // A chart change elsewhere shows here, named.
    renderer.candles()->setCandleStyle(0);
    QCoreApplication::processEvents();
    EXPECT_EQ(combo->currentIndex(), 0);
    EXPECT_EQ(combo->accessibleName(), "Candle");
}

// Evidence shots, only with SENTINEL_HEADER_SHOT_DIR (skipped otherwise): the strip at 1920 and
// 1146 px and at the sweep's narrowest width (kNarrowestStrip), each layer menu open under its
// chevron at 1920 px and the gear menu (QMenu::grab of the open popup, the app stylesheet; run
// with QT_QPA_PLATFORM=cocoa for the macOS look).
constexpr int kNarrowestStrip = 480; // the chart dock's minimum width (ChartDock::minimumSizeHint)

TEST(ChartHeader, HeaderShotsForReview) {
    const QString dir = qEnvironmentVariable("SENTINEL_HEADER_SHOT_DIR");
    if (dir.isEmpty()) GTEST_SKIP() << "set SENTINEL_HEADER_SHOT_DIR to save the shots";
    TempStore t;
    HeatmapSettingsModel settings(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&settings);
    StripView strip(1920);
    controls.setRenderer(&renderer);
    controls.setHeader(&strip.model);
    controls.setMenuHooks({[](const QString &) {}, [] {}, [] {}, [] {}, [] {}, [] {}});
    strip.model.setModeState({true, false, true});
    strip.model.setLiquidityRange(0.01, 100, 0.05, 50);
    strip.model.setTickSelectorState({true, {}, 500, 500, {100, 250, 500, 1000}, 100, "Locked tick $5: columns are veiled"});
    settleViews();
    const auto save = [&](const QPixmap &pixmap, const QString &name) {
        ASSERT_FALSE(pixmap.isNull()) << name.toStdString();
        EXPECT_TRUE(pixmap.save(QDir(dir).filePath(name + ".png"))) << name.toStdString();
    };
    for (const int width : {1920, 1146, kNarrowestStrip}) {
        strip.resize(width);
        save(QPixmap::fromImage(strip.view.grabWindow()), QString("strip-%1").arg(width));
    }
    strip.resize(1920);
    for (const auto &[chevron, menu] : std::vector<std::pair<const char *, QMenu *>>{
             {"headerCandlesMenu", strip.model.candlesMenu()}, {"headerHeatmapMenu", strip.model.heatmapMenu()},
             {"headerFootprintMenu", strip.model.footprintMenu()}, {"headerProfileMenu", strip.model.profileMenu()},
             {"headerSettings", strip.model.chartMenu()}}) {
        strip.click(chevron);
        ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs)) << chevron;
        QTest::qWait(50);
        save(menu->grab(), QString("menu-%1").arg(QString(chevron).mid(6)));
        closeMenus();
    }
    // Every submenu open beside its parent's row, as the keyboard opens it: one image each.
    const auto saveSubmenu = [&](QMenu *root, QMenu *submenu, const QString &name) {
        ASSERT_TRUE(submenu) << name.toStdString();
        root->setActiveAction(submenu->menuAction());
        QTest::keyClick(root, Qt::Key_Right);
        ASSERT_TRUE(QTest::qWaitFor([&] { return submenu->isVisible(); }, kHangMs)) << name.toStdString();
        QTest::qWait(50);
        save(submenu->grab(), "menu-" + name);
        save(root->grab(), "menu-" + name + "-parent");
        submenu->close();
    };
    QMenu *gear = strip.model.chartMenu();
    for (const char *name : {"chartMenuSettingsSections", "chartMenuOrderFlow", "chartMenuTradeSize", "chartMenuLadderWidth",
                             "chartMenuWallMultiple", "chartMenuCurrency", "chartMenuLabelSize", "chartMenuLayouts",
                             "chartMenuUtilities", "chartMenuDiagnostics"}) {
        strip.click("headerSettings");
        saveSubmenu(gear, gear->findChild<QMenu *>(name), name);
        closeMenus();
    }
    strip.click("headerFootprintMenu");
    saveSubmenu(strip.model.footprintMenu(), strip.model.footprintMenu()->findChild<QMenu *>("footprintMenuFill"), "footprintMenuFill");
    closeMenus();
    strip.model.showControlsMenu();
    QTest::qWait(50);
    save(strip.model.controlsMenu()->grab(), "menu-Complete");
    closeMenus();
    // The strip with a menu open: the chevron that opened it.
    strip.click("headerHeatmapMenu");
    QTest::qWait(200); // the 80 ms hover fill
    settleViews();
    save(QPixmap::fromImage(strip.view.grabWindow()), "strip-menu-open");
    closeMenus();
    // Extend on (its checked icon's underline), as the owner would turn it on.
    strip.model.heatmapMenu()->findChild<QAction *>("heatmapMenuExtend")->trigger();
    settleViews();
    strip.click("headerHeatmapMenu");
    ASSERT_TRUE(QTest::qWaitFor([&] { return strip.model.heatmapMenu()->isVisible(); }, kHangMs));
    QTest::qWait(50);
    EXPECT_TRUE(strip.model.heatmapMenu()->findChild<QAction *>("heatmapMenuExtend")->isChecked());
    save(strip.model.heatmapMenu()->grab(), "menu-HeatmapMenu-extend-on");
    closeMenus();
}

// The layer toggles, timeframes and actions reach the model's signals; a click does not
// take keyboard focus from the chart.
TEST(ChartHeader, ClicksReachTheModelsSignals) {
    StripView strip(1920);
    QSignalSpy heatmap(&strip.model, &HeaderStripModel::heatmapToggled);
    QSignalSpy primary(&strip.model, &HeaderStripModel::primaryFieldRequested);
    QSignalSpy candles(&strip.model, &HeaderStripModel::candlesToggled);
    QSignalSpy timeframe(&strip.model, &HeaderStripModel::timeframeSelected);
    QSignalSpy shots(&strip.model, &HeaderStripModel::screenshotRequested);
    QSignalSpy fullscreen(&strip.model, &HeaderStripModel::fullscreenToggled);
    strip.click("headerHeatmap");
    ASSERT_EQ(heatmap.size(), 1);
    EXPECT_FALSE(heatmap[0][0].toBool());
    EXPECT_TRUE(primary.isEmpty()) << "turning a layer off asks for no primary field";
    strip.click("headerFootprint");
    ASSERT_EQ(primary.size(), 1);
    EXPECT_EQ(primary[0][0].toInt(), 1);
    strip.click("headerCandles");
    ASSERT_EQ(candles.size(), 1);
    EXPECT_FALSE(candles[0][0].toBool());
    EXPECT_FALSE(strip.model.candlesChecked());
    strip.click("headerTimeframe300000");
    ASSERT_EQ(timeframe.size(), 1);
    EXPECT_EQ(timeframe[0][0].toLongLong(), 300000);
    EXPECT_EQ(strip.model.timeframeMs(), 300000);
    strip.click("headerTimeframe300000"); // the current one: nothing to do
    EXPECT_EQ(timeframe.size(), 1);
    strip.click("headerScreenshot");
    strip.click("headerFullscreen");
    EXPECT_EQ(shots.size(), 1);
    EXPECT_EQ(fullscreen.size(), 1);
    EXPECT_FALSE(strip.control("headerHeatmap")->hasActiveFocus());
}

// Tab walks the strip's controls left to right; Space and Return activate them.
TEST(ChartHeader, KeyboardReachesEveryControlLeftToRight) {
    StripView strip(3200);
    strip.model.setModeState({true, false, true});
    strip.model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    strip.settle();
    strip.activate();
    strip.view.rootObject()->forceActiveFocus();
    QStringList order;
    double lastX = -1;
    for (int i = 0; i < 40; ++i) {
        QTest::keyClick(&strip.view, Qt::Key_Tab);
        auto *focused = strip.view.activeFocusItem();
        ASSERT_TRUE(focused);
        if (!order.isEmpty() && focused->objectName() == order.first()) break; // wrapped
        order << focused->objectName();
        const double x = focused->mapToScene(QPointF(0, 0)).x();
        EXPECT_GT(x, lastX) << focused->objectName().toStdString();
        lastX = x;
    }
    const QStringList expected{"headerSymbol", "headerPointer", "headerCandles", "headerCandlesMenu", "headerHeatmap", "headerHeatmapMenu",
                               "headerFootprint", "headerFootprintMenu", "headerProfiles", "headerProfileMenu",
                               "headerTimeframe100", "headerTimeframe1000",
                               "headerTimeframe60000", "headerTimeframe300000", "headerTimeframe900000",
                               "headerTimeframe3600000", "headerTimeframe14400000", "headerTimeframe86400000",
                               "headerLayouts", "headerScreenshot", "headerFullscreen", "headerSettings"};
    EXPECT_EQ(order, expected);
    QSignalSpy heatmap(&strip.model, &HeaderStripModel::heatmapToggled);
    strip.control("headerHeatmap")->forceActiveFocus();
    QTest::keyClick(&strip.view, Qt::Key_Space);
    QTest::keyClick(&strip.view, Qt::Key_Return);
    EXPECT_EQ(heatmap.size(), 2);
    strip.control("headerHeatmapMenu")->forceActiveFocus();
    QTest::keyClick(&strip.view, Qt::Key_Space);
    EXPECT_TRUE(strip.model.heatmapMenu()->isVisible()) << "Space opens the Heatmap menu";
}

// With no chart attached only symbol search, layouts, fullscreen and settings stay live
// (TOKENS.md): no other strip control, menu entry or invokable sends an intent.
TEST(ChartHeader, NoChartLeavesOnlySearchLayoutsFullscreenAndSettingsLive) {
    StripView strip(640);
    auto &model = strip.model;
    model.setModeState({true, false, true});
    model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    model.setChartAttached(false);
    settleViews();
    QList<std::shared_ptr<QSignalSpy>> forbidden;
    for (const char *signal : {SIGNAL(primaryFieldRequested(int)), SIGNAL(heatmapToggled(bool)), SIGNAL(footprintToggled(bool)),
                               SIGNAL(profilesToggled(bool)), SIGNAL(profileMeasureSelected(QString)),
                               SIGNAL(profileSquaresSelected(QString)), SIGNAL(profileSessionSelected(QString)),
                               SIGNAL(candlesToggled(bool)),
                               SIGNAL(timeframeSelected(qlonglong)), SIGNAL(candleStyleSelected(int)),
                               SIGNAL(heatmapExtendToggled(bool)), SIGNAL(palettePresetSelected(QString)),
                               SIGNAL(footprintOptionSelected(QString,QVariant)),
                               SIGNAL(liquidityRangeSettingsRequested()), SIGNAL(screenshotRequested()),
                               SIGNAL(tickPresetRequested(qint64)),
                               SIGNAL(liquidityRangeEdited(double,double,bool))})
        forbidden << std::make_shared<QSignalSpy>(&model, signal);
    auto quiet = [&](const char *what) {
        for (const auto &spy : forbidden) EXPECT_TRUE(spy->isEmpty()) << what << " sent " << spy->signal().constData();
    };
    // Every strip control but the four live ones.
    for (auto *item : strip.strip()->findChildren<QQuickItem *>()) {
        const QString name = item->objectName();
        if (!name.startsWith("header") || !item->isVisible() || name == "headerStrip" || name == "headerControls" ||
            name == "headerSymbol" || name == "headerLayouts" || name == "headerFullscreen" || name == "headerSettings" ||
            name == "headerSymbolField")
            continue;
        SCOPED_TRACE(name.toStdString());
        EXPECT_FALSE(item->isEnabled());
        QTest::mouseClick(&strip.view, Qt::LeftButton, {}, strip.center(item));
        item->forceActiveFocus();
        QTest::keyClick(&strip.view, Qt::Key_Space);
        QTest::keyClick(&strip.view, Qt::Key_Right);
        closeMenus();
    }
    quiet("a strip control");
    // Wide enough that nothing sits behind ">>": every inline control is off.
    strip.resize(3200);
    for (const char *name : {"headerCandles", "headerCandlesMenu", "headerHeatmap", "headerHeatmapMenu", "headerFootprintMenu",
                             "headerTimeframe60000", "headerProfiles", "headerProfileMenu", "headerScreenshot"}) {
        ASSERT_TRUE(strip.control(name)) << name;
        EXPECT_FALSE(strip.control(name)->isEnabled()) << name;
    }
    for (const char *name : {"headerSymbol", "headerLayouts", "headerFullscreen", "headerSettings"})
        EXPECT_TRUE(strip.control(name)->isEnabled()) << name;
    strip.resize(640);
    // Every entry of the complete menu but search, fullscreen and the settings-owned ones.
    emit model.controlsMenu()->aboutToShow();
    std::function<void(QMenu *)> triggerAll = [&](QMenu *menu) {
        for (auto *action : menu->actions()) {
            if (action->menu()) triggerAll(action->menu());
            else if (!action->isSeparator()) {
                action->trigger();
                // The shortcut reference is application-modal with a standalone strip.
                if (action->objectName() == "chartShortcutsAction") {
                    auto *reference = QApplication::activeModalWidget();
                    ASSERT_TRUE(reference);
                    EXPECT_EQ(reference->windowTitle(), "Keyboard Shortcuts");
                    EXPECT_TRUE(reference->close());
                }
            }
        }
    };
    triggerAll(model.controlsMenu());
    for (QMenu *menu : {model.candlesMenu(), model.heatmapMenu(), model.footprintMenu(), model.profileMenu()}) {
        emit menu->aboutToShow();
        triggerAll(menu);
    }
    EXPECT_FALSE(QApplication::activeModalWidget());
    quiet("a menu entry");
    // The invokables refuse too.
    model.toggleLayer("heatmap", false);
    model.selectTimeframe(60000);
    model.liquidityPress(0, 0.5);
    model.liquidityRelease(0.6);
    model.liquidityStep(0, 1, false);
    model.requestScreenshot();
    for (const char *menu : {"candles", "heatmap", "footprint", "profile", "timeframes"}) model.openMenu(menu, nullptr);
    EXPECT_FALSE(QApplication::activePopupWidget()) << "no chart: no layer menu opens";
    quiet("an invokable");
    // The live four.
    QSignalSpy fullscreen(&model, &HeaderStripModel::fullscreenToggled);
    strip.click("headerFullscreen");
    EXPECT_EQ(fullscreen.size(), 1);
    strip.click("headerSettings");
    EXPECT_TRUE(model.chartMenu()->isVisible());
    closeMenus();
    strip.click("headerSymbol");
    EXPECT_TRUE(model.searchOpen());
}

// At the dock's narrowest width the fixed controls scroll; Tab scrolls each one into view.
// Tab walks from the widgets into the chart scene (the strip first) and out again:
// a QQuickView in QWidget::createWindowContainer is outside the widget focus chain.
TEST(ChartHeader, TabEntersTheChartSceneAtTheStripAndLeavesIt) {
    QMainWindow window;
    auto *central = new QWidget(&window);
    auto *before = new QLineEdit(central);
    before->setObjectName("before");
    window.setCentralWidget(central);
    auto *dock = new ChartDock(&window);
    window.addDockWidget(Qt::RightDockWidgetArea, dock);
    auto *afterDock = new QDockWidget("after", &window);
    auto *after = new QLineEdit(afterDock);
    after->setObjectName("after");
    afterDock->setWidget(after);
    window.addDockWidget(Qt::RightDockWidgetArea, afterDock);
    auto *view = dock->qquickView();
    view->rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    view->rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    view->setSource(QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_EQ(view->status(), QQuickView::Ready) << view->errors().value(0).toString().toStdString();
    view->rootObject()->setProperty("headerModel", QVariant::fromValue<QObject *>(dock->header()));
    window.resize(1600, 600);
    window.show();
    window.activateWindow();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&window, kHangMs));
    auto focusedName = [&] { return view->activeFocusItem() ? view->activeFocusItem()->objectName() : QString(); };
    before->setFocus(Qt::TabFocusReason);
    ASSERT_TRUE(QTest::qWaitFor([&] { return before->hasFocus(); }, kHangMs));
    QTest::keyClick(before, Qt::Key_Tab);
    EXPECT_TRUE(QTest::qWaitFor([&] { return focusedName() == "headerSymbol"; }, kHangMs))
        << "Tab from a widget lands on the strip's first control, not " << focusedName().toStdString();
    EXPECT_TRUE(QTest::qWaitFor([&] { return QGuiApplication::focusWindow() == view; }, kHangMs));
    QTest::keyClick(view, Qt::Key_Tab);
    EXPECT_EQ(focusedName(), "headerPointer") << "Tab walks the strip: the pointer toggle, then Candles";
    QTest::keyClick(view, Qt::Key_Backtab);
    QTest::keyClick(view, Qt::Key_Backtab);
    EXPECT_TRUE(QTest::qWaitFor([&] { return before->hasFocus(); }, kHangMs)) << "Backtab before the strip leaves the scene";
    auto *last = QuickTabChain::items(view).last();
    ASSERT_TRUE(last);
    QTest::keyClick(before, Qt::Key_Tab);
    ASSERT_TRUE(QTest::qWaitFor([&] { return focusedName() == "headerSymbol"; }, kHangMs));
    last->forceActiveFocus(Qt::TabFocusReason);
    QTest::keyClick(view, Qt::Key_Tab);
    EXPECT_TRUE(QTest::qWaitFor([&] { return after->hasFocus(); }, kHangMs)) << "Tab past the scene's last control leaves it";
    QTest::keyClick(after, Qt::Key_Backtab);
    EXPECT_TRUE(QTest::qWaitFor([&] { return view->activeFocusItem() == last; }, kHangMs))
        << "Backtab from the next widget lands on the scene's last control";
}

// A floated chart dock: no other widget can take focus, so Tab and Backtab wrap at the
// scene's ends instead of sticking there.
TEST(ChartHeader, TabWrapsInsideAFloatedChartWithNothingElseToFocus) {
    QMainWindow window;
    auto *dock = new ChartDock(&window);
    window.addDockWidget(Qt::RightDockWidgetArea, dock);
    auto *view = dock->qquickView();
    view->rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    view->rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    view->setSource(QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_EQ(view->status(), QQuickView::Ready);
    view->rootObject()->setProperty("headerModel", QVariant::fromValue<QObject *>(dock->header()));
    window.show();
    dock->setFloating(true);
    dock->resize(1400, 600);
    dock->activateWindow();
    ASSERT_TRUE(QTest::qWaitForWindowActive(dock, kHangMs));
    const auto chain = QuickTabChain::items(view);
    ASSERT_GT(chain.size(), 2);
    dock->qmlContainer()->setFocus(Qt::OtherFocusReason);
    view->requestActivate();
    chain.last()->forceActiveFocus(Qt::TabFocusReason);
    ASSERT_TRUE(QTest::qWaitFor([&] { return view->activeFocusItem() == chain.last(); }, kHangMs));
    QTest::keyClick(view, Qt::Key_Tab);
    EXPECT_EQ(view->activeFocusItem(), chain.first()) << "Tab after the last control wraps to the first";
    QTest::keyClick(view, Qt::Key_Backtab);
    EXPECT_EQ(view->activeFocusItem(), chain.last()) << "Backtab before the first control wraps to the last";
}

TEST(ChartHeader, TabScrollsEachControlIntoViewAtTheNarrowestDock) {
    StripView strip(480);
    strip.model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    settleViews();
    auto *row = strip.strip()->findChild<QQuickItem *>("headerControls");
    ASSERT_TRUE(row);
    ASSERT_GT(row->property("contentWidth").toReal(), row->width());
    strip.activate();
    strip.view.rootObject()->forceActiveFocus();
    const QRectF clip = row->mapRectToScene(QRectF(0, 0, row->width(), row->height()));
    int inside = 0;
    for (int i = 0; i < 40; ++i) {
        QTest::keyClick(&strip.view, Qt::Key_Tab);
        settleViews();
        auto *focused = strip.view.activeFocusItem();
        ASSERT_TRUE(focused);
        if (!row->isAncestorOf(focused)) continue;
        ++inside;
        const QRectF at = focused->mapRectToScene(QRectF(0, 0, focused->width(), focused->height()));
        EXPECT_GE(at.left(), clip.left() - 0.5) << focused->objectName().toStdString();
        EXPECT_LE(at.right(), clip.right() + 0.5) << focused->objectName().toStdString();
    }
    EXPECT_GT(inside, 5);
}

// Each menu opens under the strip control that asked, as a native QMenu: left-aligned
// under drop-downs, right-aligned under the gear and layouts.
TEST(ChartHeader, MenusOpenUnderTheirControl) {
    StripView strip(790); // every fixed control shown, even on a scaled offscreen screen
    HeatmapChartControls::MenuHooks hooks;
    hooks.saveLayout = [] {};
    TempStore t;
    HeatmapSettingsModel settings(t.store, "main", t.config);
    HeatmapChartControls controls(&settings);
    controls.setHeader(&strip.model);
    controls.setMenuHooks(hooks);
    // As an attached chart would (the controls have no renderer here).
    strip.model.setChartAttached(true);
    strip.model.setModeState({true, false, true});
    strip.model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    settleViews();
    settleViews();
    const std::vector<std::tuple<const char *, QMenu *, bool>> menus{
        {"headerCandlesMenu", strip.model.candlesMenu(), false},
        {"headerHeatmapMenu", strip.model.heatmapMenu(), false},
        {"headerFootprintMenu", strip.model.footprintMenu(), false},
        {"headerProfileMenu", strip.model.profileMenu(), false},
        {"headerTimeframeMenu", strip.model.controlsMenu()->findChild<QMenu *>("controlsTimeframes"), false},
        {"headerSettings", strip.model.chartMenu(), true},
        {"headerLayouts", strip.model.chartMenu()->findChild<QMenu *>("chartMenuLayouts"), true}};
    for (const auto &[name, menu, right] : menus) {
        SCOPED_TRACE(name);
        ASSERT_TRUE(menu);
        auto *anchor = strip.control(name);
        ASSERT_TRUE(anchor);
        strip.click(name);
        ASSERT_TRUE(menu->isVisible());
        const QRect at = strip.globalRect(anchor);
        const QRect screen = menu->screen()->availableGeometry();
        const auto popup = menu->geometry();
        if (at.bottom() + menu->height() <= screen.bottom()) EXPECT_EQ(popup.top(), at.bottom() + 1);
        else EXPECT_NEAR(popup.top(), screen.top(), 1) << "Qt fits an overheight menu to the screen";
        const int desiredLeft = right ? at.right() - menu->width() + 1 : at.left();
        if (desiredLeft + menu->width() - 1 > screen.right())
            EXPECT_NEAR(popup.right(), screen.right(), 1) << "the native frame can add a pixel when clipped";
        else if (desiredLeft < screen.left()) EXPECT_NEAR(popup.left(), screen.left(), 1);
        else EXPECT_EQ(popup.left(), desiredLeft);
        closeMenus();
    }
}

// The timeframe level the strip shows: 2 every timeframe, 1 the favourites and a chevron, 0 one drop-down.
int timeframeLevel(const StripView &strip) { return strip.flag("showTfAll") ? 2 : strip.flag("showTfSome") ? 1 : 0; }

// The widest strip whose timeframe level is below `level` (the fit is monotonic in width).
int widestBelow(StripView &strip, int level) {
    int fits = 3200, shorter = 200;
    strip.resize(fits);
    EXPECT_EQ(timeframeLevel(strip), 2);
    while (fits - shorter > 1) {
        const int mid = (fits + shorter) / 2;
        strip.resize(mid);
        (timeframeLevel(strip) >= level ? fits : shorter) = mid;
    }
    strip.resize(shorter);
    return shorter;
}

// A control shown whole: inside the controls' clip (headerControls) for the controls, inside the
// strip for the actions pinned right.
bool shownWhole(const StripView &strip, QQuickItem *item) {
    if (!item || !item->isVisible()) return false;
    auto *controls = strip.strip()->findChild<QQuickItem *>("headerControls");
    QQuickItem *clip = controls && controls->isAncestorOf(item) ? controls : strip.strip();
    const QRectF view = clip->mapRectToScene(QRectF(0, 0, clip->width(), clip->height())).adjusted(-0.5, -0.5, 0.5, 0.5);
    return view.contains(item->mapRectToScene(QRectF(0, 0, item->width(), item->height())));
}

// The timeframe level from the timeframe buttons shown whole: 2 every one, 1 the favourites and a
// chevron, 0 one drop-down; -1 for anything else.
int shownTimeframeLevel(const StripView &strip) {
    int whole = 0;
    for (const auto &ms : strip.model.timeframes())
        whole += shownWhole(strip, strip.control("headerTimeframe" + QString::number(ms.toLongLong())));
    const bool chevron = shownWhole(strip, strip.control("headerTimeframeMenu"));
    if (whole == strip.model.timeframes().size() && !chevron) return 2;
    if (whole >= 4 && whole < strip.model.timeframes().size() && chevron) return 1;
    if (whole == 0 && chevron) return 0;
    return -1;
}

// Every control the strip keeps at any width (TOKENS.md, Order and fit).
const char *const kKeptControls[] = {"headerSymbol", "headerCandles", "headerCandlesMenu", "headerHeatmap",
                                     "headerHeatmapMenu", "headerFootprint", "headerFootprintMenu", "headerProfiles",
                                     "headerProfileMenu", "headerPointer", "headerLayouts",
                                     "headerScreenshot", "headerFullscreen", "headerSettings"};

// The fit table (TOKENS.md): only the timeframes shorten (every one, the four favourites and a
// chevron, one drop-down); nothing goes behind ">>" (there is none) and the layer icons with
// their chevrons never leave. The strip's content no longer depends on the layer mode or MP, so
// the table is one for every mode. Owner's widths, at base 45a11f3c (icon strip with Extend,
// Tick, Bars and LIQ) and now:
//   width  base 45a11f3c                       now
//   1920   everything                          every timeframe
//   1280   four favourites                     every timeframe
//   1146   one drop-down                       every timeframe
//   1100   four favourites, LIQ in >>          every timeframe
//   900    one drop-down, LIQ in >>            every timeframe
// Every timeframe shows down to kFitAll px, the favourites down to kFitSome px.
constexpr int kFitAll = 830, kFitSome = 728, kFitScroll = 580;

TEST(ChartHeader, FitTableAtTheOwnersWidths) {
    StripView strip(1920);
    auto *row = strip.strip()->findChild<QQuickItem *>("headerControls");
    ASSERT_TRUE(row);
    int fits = 1920, scrolls = 200; // the narrowest width whose fixed controls do not scroll
    while (fits - scrolls > 1) {
        const int mid = (fits + scrolls) / 2;
        strip.resize(mid);
        (row->property("contentWidth").toReal() > row->width() ? scrolls : fits) = mid;
    }
    std::cout << "[header-fit] the fixed controls scroll below " << fits << " px" << std::endl;
    EXPECT_EQ(fits, kFitScroll);
    struct Fit { int width, level; };
    for (const Mode mode : {Mode{true, false, true}, Mode{false, true, false}, Mode{true, true, true}})
        for (const bool mp : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "heatmap=" << mode.heatmap << " footprint=" << mode.footprint << " mp=" << mp);
            strip.model.setModeState(mode);
            strip.model.setProfileState(mp, "time");
            const int all = widestBelow(strip, 2) + 1, some = widestBelow(strip, 1) + 1;
            std::cout << "[header-fit] every timeframe from " << all << " px, the favourites from " << some << " px" << std::endl;
            EXPECT_EQ(all, kFitAll);
            EXPECT_EQ(some, kFitSome);
            for (const Fit f : {Fit{1920, 2}, Fit{1280, 2}, Fit{1146, 2}, Fit{1100, 2}, Fit{900, 2}, Fit{799, 1}, Fit{697, 0}}) {
                SCOPED_TRACE(f.width);
                strip.resize(f.width);
                EXPECT_EQ(timeframeLevel(strip), f.level);
                for (const char *name : kKeptControls) EXPECT_TRUE(strip.control(name)) << name;
                EXPECT_FALSE(strip.control("headerMore")) << "no >>";
            }
        }
}

// Nothing new collapses: at every width from the narrowest dock (kNarrowestStrip) to 1920 px
// (step 20), in every layer mode and with MP off and on, nothing is behind ">>" (the strip has
// no ">>"), every layer icon and chevron and every action is on the strip, and the timeframes
// show at least as much as the strip at base 45a11f3c did at the owner's widths (the table in
// FitTableAtTheOwnersWidths). What left the strip (Extend, Tick, Bars, LIQ) is in the layer
// menus at every width.
TEST(ChartHeader, IconStripHidesNothingTheWordStripKeptAtAnyWidth) {
    const std::map<int, int> baseLevel{{1920, 2}, {1280, 1}, {1140, 0}, {1100, 1}, {900, 0}};
    StripView icons(1920);
    icons.model.setLiquidityRange(0.01, 100, 0.05, 50);
    auto *controls = icons.strip()->findChild<QQuickItem *>("headerControls");
    ASSERT_TRUE(controls);
    int compared = 0, previous = -1;
    for (const Mode mode : {Mode{true, false, true}, Mode{true, true, true}, Mode{false, true, false}, Mode{false, false, true}})
        for (const bool mp : {false, true}) {
            icons.model.setModeState(mode);
            icons.model.setProfileState(mp, "time");
            previous = -1;
            for (int width = kNarrowestStrip; width <= 1920; width += 20) {
                SCOPED_TRACE(::testing::Message() << "width " << width << " heatmap=" << mode.heatmap
                                                  << " footprint=" << mode.footprint << " candles=" << mode.candles
                                                  << " mp=" << mp);
                icons.resize(width);
                EXPECT_FALSE(icons.control("headerMore")) << "nothing behind >>";
                const QRectF clip = controls->mapRectToScene(QRectF(0, 0, controls->width(), controls->height()));
                EXPECT_LE(clip.right() + 16, icons.globalRect(icons.control("headerLayouts")).left() + 0.5)
                    << "the controls stay 16 px clear of the actions";
                if (width >= kFitScroll) {
                    for (const char *name : kKeptControls) EXPECT_TRUE(shownWhole(icons, icons.control(name))) << name;
                    const int level = shownTimeframeLevel(icons);
                    EXPECT_NE(level, -1) << "the timeframe buttons shown match no level";
                    EXPECT_EQ(level, timeframeLevel(icons)) << "the buttons shown are the fit's level";
                    EXPECT_GE(level, previous) << "the fit is monotonic in width";
                    previous = level;
                    if (const auto base = baseLevel.find(width); base != baseLevel.end())
                        EXPECT_GE(level, base->second) << "the timeframes show at least what the base strip showed";
                } else {
                    // Below the scroll threshold the controls scroll: Tab brings each one into view,
                    // the timeframe drop-down (the one timeframe control at these widths) too.
                    EXPECT_EQ(timeframeLevel(icons), 0) << "one drop-down";
                    icons.activate();
                    icons.view.rootObject()->forceActiveFocus();
                    QSet<QString> reached;
                    bool timeframeShownWhole = false;
                    for (int i = 0; i < 40; ++i) {
                        QTest::keyClick(&icons.view, Qt::Key_Tab);
                        settleViews();
                        auto *focused = icons.view.activeFocusItem();
                        if (!focused || (!reached.isEmpty() && focused->objectName() == "headerSymbol")) break;
                        reached << focused->objectName();
                        EXPECT_TRUE(shownWhole(icons, focused)) << focused->objectName().toStdString() << " scrolled into view";
                        if (focused->objectName() == "headerTimeframeMenu") timeframeShownWhole = shownWhole(icons, focused);
                    }
                    for (const char *name : kKeptControls) EXPECT_TRUE(reached.contains(name)) << name << " reached by Tab";
                    EXPECT_TRUE(reached.contains("headerTimeframeMenu")) << "the timeframe drop-down reached by Tab";
                    EXPECT_TRUE(timeframeShownWhole) << "the timeframe drop-down shown whole when focused";
                    controls->setProperty("contentX", 0);
                }
                ++compared;
            }
        }
    EXPECT_EQ(compared, 8 * ((1920 - kNarrowestStrip) / 20 + 1));
}

// Fixed slots in a fixed order. Switching modes moves nothing: every chevron is shown in every
// mode, and the actions stay pinned right.
TEST(ChartHeader, ModeSwitchesNeverMoveTheSharedSlots) {
    StripView strip(3200);
    strip.model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    const QStringList shared{"headerCandlesMenu", "headerHeatmapMenu", "headerFootprintMenu", "headerProfileMenu",
                             "headerTimeframe100", "headerFullscreen", "headerSettings"};
    auto x = [&](const QString &name) { return strip.control(name)->mapToScene(QPointF(0, 0)).x(); };
    std::optional<QList<double>> first;
    for (const Mode mode : {Mode{}, Mode{false, false, true}, Mode{false, true, true},
                           Mode{false, false, false}, Mode{true, true, true}, Mode{false, true, false}}) {
        SCOPED_TRACE(::testing::Message() << "heatmap=" << mode.heatmap << " footprint=" << mode.footprint
                                          << " candles=" << mode.candles);
        strip.model.setModeState(mode);
        settleViews();
        QList<double> at;
        for (const auto &name : shared) {
            ASSERT_TRUE(strip.control(name)) << name.toStdString();
            at << x(name);
        }
        if (!first) first = at;
        EXPECT_EQ(at, *first);
        // symbol, each layer and its chevron, timeframes, actions
        const QStringList order{"headerSymbol", "headerCandles", "headerCandlesMenu", "headerHeatmap", "headerHeatmapMenu",
                                "headerFootprint", "headerFootprintMenu", "headerProfiles", "headerProfileMenu",
                                "headerTimeframe100", "headerTimeframe86400000", "headerLayouts"};
        for (qsizetype i = 1; i < order.size(); ++i) EXPECT_LT(x(order[i - 1]), x(order[i])) << order[i].toStdString();
    }
}

// The gear stays rightmost at every width; the gear owns the workspace commands.
TEST(ChartHeader, GearStaysRightmostAndOwnsWorkspaceCommands) {
    StripView strip(1920);
    for (int width : {480, 640, 960, 1920}) {
        SCOPED_TRACE(width);
        strip.resize(width);
        auto *gear = strip.control("headerSettings");
        ASSERT_TRUE(gear);
        const QRect at = strip.globalRect(gear);
        EXPECT_LE(at.right(), width - 1);
        EXPECT_GE(at.right(), width - 12);
        int left = -1; // the actions pinned right, the gear last
        for (const char *name : {"headerLayouts", "headerScreenshot", "headerFullscreen", "headerSettings"}) {
            EXPECT_GT(strip.globalRect(strip.control(name)).left(), left) << name;
            left = strip.globalRect(strip.control(name)).left();
        }
        EXPECT_TRUE(strip.control("headerSymbol"));
    }
    emit strip.model.chartMenu()->aboutToShow();
    QSignalSpy layouts(&strip.model, &HeaderStripModel::layoutsRequested);
    QSignalSpy search(&strip.model, &HeaderStripModel::quickSearchRequested);
    QSignalSpy shots(&strip.model, &HeaderStripModel::screenshotRequested);
    for (auto *name : {"chartLayoutsAction", "chartQuickSearchAction", "chartScreenshotAction"}) {
        auto *entry = menuAction(strip.model.chartMenu(), name);
        ASSERT_TRUE(entry);
        EXPECT_TRUE(entry->isVisible());
        EXPECT_FALSE(entry->text().isEmpty());
        entry->trigger();
    }
    EXPECT_EQ(layouts.size(), 1);
    EXPECT_EQ(search.size(), 1);
    EXPECT_EQ(shots.size(), 1);
}

// Below the width that holds every fixed control the controls scroll; the actions keep
// 16 px clear of them and stay reachable.
TEST(ChartHeader, NarrowChartKeepsTheActionsClearAndTheControlsScroll) {
    StripView strip(480);
    auto *row = strip.strip()->findChild<QQuickItem *>("headerControls");
    ASSERT_TRUE(row);
    EXPECT_TRUE(row->clip());
    const QRect actions = strip.globalRect(strip.control("headerLayouts"));
    EXPECT_LE(strip.globalRect(row).right() + 16, actions.left() - 1 + 1);
    EXPECT_GT(row->property("contentWidth").toReal(), row->width()) << "the fixed controls do not fit: they scroll";
    for (const char *name : {"headerLayouts", "headerScreenshot", "headerFullscreen", "headerSettings"})
        EXPECT_LE(strip.globalRect(strip.control(name)).right(), 479) << name;
}

// A feature that does not exist has no strip, overflow or menu entry.
TEST(ChartHeader, IndicatorsStayHiddenUntilTheFeatureExists) {
    StripView strip(400);
    strip.model.setModeState({true, true, true});
    settleViews();
    auto named = [](const QList<QAction *> &actions) {
        return std::any_of(actions.begin(), actions.end(), [](QAction *action) {
            return action->text() == "Indicators" || action->objectName().startsWith("chartIndicators");
        });
    };
    EXPECT_FALSE(named(strip.model.findChildren<QAction *>()));
    emit strip.model.controlsMenu()->aboutToShow();
    EXPECT_FALSE(named(strip.model.controlsMenu()->actions()));
    for (QMenu *menu : {strip.model.candlesMenu(), strip.model.heatmapMenu(), strip.model.footprintMenu()})
        EXPECT_FALSE(named(menu->actions()));
    for (auto *item : strip.strip()->findChildren<QQuickItem *>()) {
        EXPECT_FALSE(item->objectName().contains("Indicator"));
        EXPECT_FALSE(item->property("tip").toString().contains("Indicators"));
    }
}

// One glyph means one thing: every icon in the strip has one name and one use (the
// chevron marks every drop-down; the magnifier is only the symbol search).
TEST(ChartHeader, EachGlyphHasOneMeaning) {
    StripView strip(3200);
    QMap<QString, int> uses;
    for (auto *item : strip.strip()->findChildren<QQuickItem *>()) {
        if (!item->isVisible() || !item->inherits("QQuickShape")) continue;
        bool drawn = true; // the fit's rulers are never drawn (opacity 0)
        for (auto *p = item; p; p = p->parentItem()) drawn = drawn && p->opacity() > 0;
        if (!drawn) continue;
        const QString name = item->property("name").toString();
        if (!name.isEmpty() && name != "chevron") ++uses[name];
    }
    EXPECT_EQ(uses, (QMap<QString, int>{{"search", 1}, {"layouts", 1}, {"camera", 1}, {"fullscreen", 1}, {"settings", 1}}));
    EXPECT_FALSE(strip.control("headerSettings")->property("chevron").toBool()) << "the gear draws no menu indicator";
}

// No caption on the strip any more: the values they named (TICK, BARS, LIQ) are in the layer
// menus, and a chevron names its layer in its tooltip.
TEST(ChartHeader, TheStripHasNoCaptions) {
    StripView strip(3200);
    strip.model.setModeState({true, false, true});
    strip.model.setProfileState(true, "time");
    settleViews();
    for (auto *item : strip.strip()->findChildren<QQuickItem *>()) {
        const QString text = item->property("text").toString();
        EXPECT_FALSE(text.compare("Tick", Qt::CaseInsensitive) == 0 || text.compare("Bars", Qt::CaseInsensitive) == 0 ||
                     text.compare("Liq", Qt::CaseInsensitive) == 0)
            << text.toStdString();
    }
    for (const char *name : {"headerCandlesMenu", "headerHeatmapMenu", "headerFootprintMenu", "headerProfileMenu"})
        EXPECT_FALSE(strip.control(name)->property("tip").toString().isEmpty()) << name;
}

// Appearance (label visibility and currency) stays in the gear, the palette in the Heatmap
// menu; fullscreen follows the window and says what a click does.
TEST(ChartHeader, WideChartNamesTickAndLeavesAppearanceToTheGear) {
    StripView strip(1920);
    for (auto *item : strip.strip()->findChildren<QQuickItem *>()) {
        const QString text = item->property("text").toString();
        EXPECT_FALSE(text == "Labels" || text == "Electric" || text == "USD" || text == "Asset") << text.toStdString();
    }
    auto *fullscreen = strip.model.findChild<QAction *>("chartFullscreenAction");
    ASSERT_TRUE(fullscreen);
    EXPECT_TRUE(strip.model.controlsMenu()->actions().contains(fullscreen));
    strip.model.setFullscreen(true);
    settleViews();
    EXPECT_TRUE(fullscreen->isChecked());
    EXPECT_TRUE(fullscreen->toolTip().contains("Exit"));
    EXPECT_TRUE(strip.control("headerFullscreen")->property("checked").toBool());
    EXPECT_TRUE(strip.control("headerFullscreen")->property("tip").toString().contains("Exit"));
    strip.model.setFullscreen(false);
    EXPECT_FALSE(fullscreen->isChecked());
}

TEST(ChartHeader, ControlsMenuReachesLayersTimeframeTickAndSearch) {
    HeaderStripModel model;
    QSignalSpy heatmap(&model, &HeaderStripModel::heatmapToggled);
    QSignalSpy timeframe(&model, &HeaderStripModel::timeframeSelected);
    QSignalSpy tick(&model, &HeaderStripModel::tickPresetRequested);
    QSignalSpy search(&model, &HeaderStripModel::quickSearchRequested);
    auto *menu = model.controlsMenu();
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
    chartheader::TickSelectorState state;
    state.enabled = true;
    state.offeredUnits = {10, 20};
    state.drawnUnits = 10;
    model.setTickSelectorState(state);
    emit menu->aboutToShow();
    menuAction(menu, "controlsTickPreset", 0)->trigger();
    ASSERT_EQ(tick.size(), 1);
    EXPECT_EQ(tick.at(0).at(0).toLongLong(), 10);
    menuAction(menu, "chartQuickSearchAction")->trigger();
    EXPECT_EQ(search.size(), 1);
}

TEST(ProfileTimeframes, FitsFullCalendarAndTradingSessionsAtTheChartLimit) {
    for (const auto &[session, hours] : {std::pair{"day", 25}, {"week", 169}, {"month", 745}, {"sessions", 11}}) {
        const auto minimum = (hours * 3600000LL + 8191) / 8192;
        EXPECT_FALSE(chart::profileSessionFits(session, minimum - 1));
        EXPECT_TRUE(chart::profileSessionFits(session, minimum));
    }
    EXPECT_EQ(chart::profileDefaultTimeframe("day"), 900000);
    EXPECT_EQ(chart::profileDefaultTimeframe("week"), 14400000);
    EXPECT_EQ(chart::profileDefaultTimeframe("month"), 0);
    EXPECT_EQ(chart::profileDefaultTimeframe("sessions"), 0);
}

TEST(ChartHeader, ActiveProfileLimitsTimeframeChoicesWithoutChangingProviderOrSelection) {
    StripView strip(1920);
    auto &model = strip.model;
    QSignalSpy selected(&model, &HeaderStripModel::timeframeSelected);
    model.setAvailableTimeframes({1000, 60000, 300000, 900000, 14400000});
    model.setProfileState(true, "time");
    auto *menu = model.controlsMenu()->findChild<QMenu *>("controlsTimeframes");
    ASSERT_TRUE(menu);
    auto check = [&](const char *session, int first) {
        model.setProfileLook("30m", session);
        settleViews();
        emit model.controlsMenu()->aboutToShow();
        for (int i = 0; i < menu->actions().size(); ++i) {
            auto *entry = menu->actions()[i];
            const auto ms = entry->data().toLongLong();
            const bool enabled = i >= first && model.timeframeAvailable(ms);
            EXPECT_EQ(entry->isEnabled(), enabled) << session << ms;
            auto *button = strip.control("headerTimeframe" + QString::number(ms));
            ASSERT_TRUE(button);
            EXPECT_EQ(button->isEnabled(), enabled) << session << ms;
            if (!enabled) {
                EXPECT_EQ(button->property("tip").toString(), entry->toolTip());
                EXPECT_EQ(entry->toolTip().contains("session"), model.timeframeAvailable(ms));
                model.selectTimeframe(ms);
            }
        }
    };
    check("day", 2);
    check("week", 3);
    QTest::mouseMove(&strip.view, strip.center(strip.control("headerTimeframe60000")));
    settleViews();
    EXPECT_EQ(strip.view.rootObject()->property("tipItem").value<QQuickItem *>(), strip.control("headerTimeframe60000"));
    check("month", 4);
    check("sessions", 2);
    EXPECT_EQ(model.timeframeMs(), 1000);
    EXPECT_TRUE(selected.isEmpty());
    model.setProfileState(false, "time");
    settleViews();
    EXPECT_TRUE(strip.control("headerTimeframe1000")->isEnabled());
    EXPECT_FALSE(strip.control("headerTimeframe100")->isEnabled());
    model.setProfileState(true, "time");
    model.setAvailableTimeframes({1000, 60000}, true);
    EXPECT_TRUE(model.unavailableTimeframes().isEmpty());
}

TEST(ChartHeader, HundredMsTimeframeIsOfferedOnlyWhenServedAndRoundTrips) {
    StripView strip(1920);
    auto &model = strip.model;
    QSignalSpy timeframe(&model, &HeaderStripModel::timeframeSelected);
    ASSERT_EQ(model.timeframes().first().toLongLong(), 100);
    EXPECT_EQ(HeaderStripModel::timeframeLabel(100), "100ms");
    EXPECT_TRUE(model.unavailableTimeframes().isEmpty());
    EXPECT_EQ(model.timeframeMs(), 1000) << "the chart starts at 1s";

    // A server that does not serve 100 ms disables it like any other unserved timeframe.
    model.setAvailableTimeframes({1000, 60000, 300000});
    settleViews();
    EXPECT_FALSE(model.timeframeAvailable(100));
    EXPECT_FALSE(model.timeframeAvailable(3600000));
    EXPECT_FALSE(strip.control("headerTimeframe100")->isEnabled());
    EXPECT_FALSE(strip.control("headerTimeframe100")->property("tip").toString().isEmpty());
    EXPECT_TRUE(strip.control("headerTimeframe1000")->isEnabled());
    EXPECT_EQ(model.timeframeMs(), 1000);
    model.selectTimeframe(100);
    EXPECT_TRUE(timeframe.isEmpty()) << "an unserved timeframe cannot be chosen";

    model.setAvailableTimeframes({100, 1000, 60000, 300000});
    settleViews();
    EXPECT_TRUE(strip.control("headerTimeframe100")->isEnabled());
    EXPECT_TRUE(strip.control("headerTimeframe100")->property("tip").toString().isEmpty());
    ASSERT_TRUE(timeframe.isEmpty());

    strip.click("headerTimeframe100");
    ASSERT_EQ(timeframe.size(), 1);
    EXPECT_EQ(timeframe.at(0).at(0).toLongLong(), 100);

    model.setTimeframeMs(1000);
    model.setTimeframeMs(100);
    EXPECT_EQ(timeframe.size(), 1) << "setters never emit";
    model.selectTimeframe(1000);
    ASSERT_EQ(timeframe.size(), 2);
    EXPECT_EQ(timeframe.at(1).at(0).toLongLong(), 1000);
    model.selectTimeframe(100);
    ASSERT_EQ(timeframe.size(), 3);

    // Reconnecting to a server without 100 ms moves a 100 ms selection to the first served one.
    model.setAvailableTimeframes({1000, 60000});
    EXPECT_FALSE(model.timeframeAvailable(100));
    EXPECT_EQ(model.timeframeMs(), 1000);
    EXPECT_EQ(timeframe.size(), 3);
    emit model.controlsMenu()->aboutToShow();
    EXPECT_FALSE(model.controlsMenu()->findChild<QMenu *>("controlsTimeframes")->actions()[0]->isEnabled());
}

// The list a server with the production default (60000) and 100/1000 configured now
// advertises (ServerChartConfig.ServedTimeframesAreEveryConfiguredTimeframeTheServerAnswers).
TEST(ChartHeader, OneSecondIsSelectableWhenTheServerAdvertisesIt) {
    HeaderStripModel model;
    model.setAvailableTimeframes({100, 1000, 60000, 300000, 900000, 3600000, 14400000, 86400000});
    for (const auto &ms : model.timeframes()) EXPECT_TRUE(model.timeframeAvailable(ms.toLongLong())) << ms.toLongLong();
    EXPECT_TRUE(model.unavailableTimeframes().isEmpty());
    EXPECT_EQ(model.timeframeMs(), 1000);
}

// The tick menu keeps a locked value no loaded data builds (checked, disabled) and the
// resolution warning; the Heatmap chevron marks the warning (its tooltip says it) and the
// menus say why the tick is off. One tick menu serves the Heatmap and Footprint menus.
TEST(ChartHeader, TickMenuRetainsUnavailableValueResolutionWarningAndDisabledReason) {
    StripView strip(1920);
    auto &model = strip.model;
    QSignalSpy requests(&model, &HeaderStripModel::tickPresetRequested);
    auto &help = TooltipHelp::instance();
    const auto restore = qScopeGuard([&] { help.setExplanatory(false); });
    chartheader::TickSelectorState state;
    state.enabled = true;
    state.manualUnits = 15;
    state.drawnUnits = 15;
    state.offeredUnits = {10, 20};
    state.indicator = "Locked tick $0.15: columns are veiled";
    auto *tickMenu = model.tickMenu();
    {
        model.setTickSelectorState(state);
        emit model.controlsMenu()->aboutToShow();
        auto *unavailable = menuAction(tickMenu, "controlsTickPreset", 1);
        ASSERT_TRUE(unavailable);
        EXPECT_EQ(unavailable->text(), "$0.15 (unavailable)");
        EXPECT_EQ(model.presetText(), "$0.15 (unavailable)");
        help.setExplanatory(true);
        EXPECT_TRUE(model.tickToolTip().contains("$0.15 (unavailable)"));
        help.setExplanatory(false);
        EXPECT_TRUE(unavailable->isChecked());
        EXPECT_FALSE(unavailable->isEnabled());
        EXPECT_EQ(unavailable->toolTip(), "No loaded data builds this tick; its columns are veiled.");
        unavailable->trigger();
        EXPECT_TRUE(requests.isEmpty());
        auto *warning = menuAction(tickMenu, "controlsTickIndicator");
        ASSERT_TRUE(warning);
        EXPECT_EQ(warning->text(), state.indicator);
        EXPECT_FALSE(warning->isEnabled());
        EXPECT_EQ(tickMenu->menuAction()->toolTip(), state.indicator);
        settleViews();
        auto *chevron = strip.control("headerHeatmapMenu");
        EXPECT_TRUE(chevron->property("warnMark").toBool());
        EXPECT_TRUE(chevron->findChild<QQuickItem *>("warnMark")->isVisible());
        EXPECT_TRUE(chevron->property("tip").toString().endsWith("\n" + state.indicator));
        EXPECT_EQ(chevron->width(), strip.control("headerFootprintMenu")->width()) << "the mark adds no width";
        EXPECT_TRUE(strip.model.heatmapMenu()->actions().contains(tickMenu->menuAction()));
        EXPECT_FALSE(strip.model.footprintMenu()->actions().contains(tickMenu->menuAction()));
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
    model.setTickSelectorState(state);
    emit model.controlsMenu()->aboutToShow();
    EXPECT_EQ(tickMenu->findChildren<QAction *>("controlsTickPreset").size(), 3);
    auto *current = menuAction(tickMenu, "controlsTickPreset", 1);
    ASSERT_TRUE(current);
    EXPECT_EQ(current->text(), "$0.15");
    EXPECT_TRUE(current->isChecked());
    EXPECT_TRUE(current->isEnabled());
    EXPECT_TRUE(tickMenu->findChildren<QAction *>("controlsTickIndicator").isEmpty());
    settleViews();
    EXPECT_FALSE(strip.control("headerHeatmapMenu")->property("warnMark").toBool());

    // With the heatmap and footprint off the tick stays live (a layer's options are set while
    // it is off); without a chart it is disabled, with the reason.
    model.setModeState({false, false, true});
    emit model.heatmapMenu()->aboutToShow();
    EXPECT_TRUE(tickMenu->menuAction()->isEnabled());
    model.setTickSelectorState({false, "No chart is attached", 0, 0, {}, 100, {}});
    emit model.heatmapMenu()->aboutToShow();
    EXPECT_FALSE(tickMenu->menuAction()->isEnabled());
    EXPECT_TRUE(tickMenu->menuAction()->toolTip().contains("No chart"));
    EXPECT_TRUE(model.tickToolTip().contains("No chart"));
}

// Quiet, the tick tooltip keeps the veil warning only; the preset explanation is
// learning-mode help. The layers being off changes neither.
TEST(ChartHeader, QuietTickTooltipKeepsTheVeilAndLearningModeExplains) {
    auto &help = TooltipHelp::instance();
    help.setExplanatory(false);
    const auto restore = qScopeGuard([&] { help.setExplanatory(false); });
    HeaderStripModel model;
    QSignalSpy changed(&model, &HeaderStripModel::tickChanged);
    chartheader::TickSelectorState state;
    state.enabled = true;
    state.drawnUnits = 10;
    state.manualUnits = 10;
    state.offeredUnits = {10, 20};
    model.setTickSelectorState(state);
    EXPECT_TRUE(model.tickToolTip().isEmpty()) << model.tickToolTip().toStdString();
    const int before = changed.size();
    help.setExplanatory(true);
    EXPECT_GT(changed.size(), before) << "the strip re-reads the tooltip when the mode changes";
    EXPECT_EQ(model.tickToolTip(), "$0.1\nManual tick for this symbol and timeframe. Presets depend on the loaded data.");
    state.suggested = true;
    model.setTickSelectorState(state);
    EXPECT_TRUE(model.tickToolTip().contains("Suggested"));
    EXPECT_EQ(headerMenuValue(model.tickMenu()->menuAction()), "Suggested $0.1");
    state.suggested = false;
    model.setTickSelectorState(state);
    EXPECT_EQ(headerMenuValue(model.tickMenu()->menuAction()), "Manual $0.1");
    help.setExplanatory(false);
    state.indicator = "Drawn tick $0.1: columns are veiled";
    model.setTickSelectorState(state);
    EXPECT_EQ(model.tickToolTip(), "Drawn tick $0.1: columns are veiled");
    model.setModeState({false, false, false}); // no heatmap or footprint: the tick is still set here
    EXPECT_EQ(model.tickToolTip(), "Drawn tick $0.1: columns are veiled");
}

// The search field: the symbol button opens it focused with its text selected; Enter
// submits the trimmed upper-case text; Escape closes it without submitting.
TEST(ChartHeader, OldLookupCannotReplaceTheCurrentMarketList) {
    HeaderStripModel model;
    QPromise<QVariantList> old, current;
    QStringList requests;
    model.searchProvider = [&](const QString& text) {
        requests << text;
        return text == "BTC" ? old.future() : current.future();
    };
    model.openSearch();
    model.lookup("b");
    model.lookup("btc");
    ASSERT_TRUE(QTest::qWaitFor([&] { return !requests.empty(); }, kHangMs));
    EXPECT_EQ(requests, QStringList{"BTC"});
    model.lookup("eth");
    ASSERT_TRUE(QTest::qWaitFor([&] { return requests.size() == 2; }, kHangMs));
    current.addResult(QVariantList{QVariantMap{{"symbol", "EQ:ETH"}, {"name", "ETF"}}});
    current.finish();
    ASSERT_TRUE(QTest::qWaitFor([&] { return model.matches().size() == 2; }, kHangMs));
    old.addResult(QVariantList{QVariantMap{{"symbol", "EQ:BTC"}}});
    old.finish();
    QCoreApplication::sendPostedEvents();
    ASSERT_EQ(model.matches().size(), 2);
    EXPECT_EQ(model.matches()[0].toMap()["symbol"].toString(), "ETH-USD");
    EXPECT_EQ(model.matches()[1].toMap()["name"].toString(), "ETF");
}

TEST(ChartHeader, ConfiguredBaseRequiresChoiceAndClickCarriesTheMarket) {
    auto& config = GuiConfigStore::instance();
    const auto original = config.serverConfig();
    const auto restore = qScopeGuard([&] { config.setServerConfig(original); });
    auto withPair = original;
    withPair.defaultSymbols.push_back("ABC-USD");
    config.setServerConfig(withPair);
    StripView strip(1146, 260);
    strip.activate();
    QSignalSpy submitted(&strip.model, &HeaderStripModel::symbolSubmitted);
    for (const QString& key : {"EQ:ABC", "ABC-USD"}) {
        strip.model.openSearch();
        auto* field = strip.control("headerSymbolField");
        ASSERT_TRUE(QTest::qWaitFor([&] { return field && field->hasActiveFocus(); }, kHangMs));
        typeInto(strip.view, "abc");
        QTest::keyClick(&strip.view, Qt::Key_Return);
        settleViews();
        ASSERT_TRUE(submitted.empty());
        strip.click("searchResult-" + key);
        ASSERT_EQ(submitted.size(), 1);
        EXPECT_EQ(submitted.takeFirst()[0].toString(), key);
    }
}

TEST(ChartHeader, BareCoinRequiresAnExplicitMarket) {
    StripView strip(1146);
    strip.activate();
    QSignalSpy submitted(&strip.model, &HeaderStripModel::symbolSubmitted);
    for (QString coin : {"btc", "eth", "sol", "doge", "avax", "pepe", "fartcoin"}) {
        strip.model.openSearch();
        auto* field = strip.strip()->findChild<QQuickItem*>("headerSymbolField");
        ASSERT_TRUE(QTest::qWaitFor([&] { return field && field->hasActiveFocus(); }, kHangMs));
        typeInto(strip.view, coin.toLatin1().constData());
        QTest::keyClick(&strip.view, Qt::Key_Return);
        ASSERT_TRUE(submitted.empty());
        ASSERT_GE(strip.model.matches().size(), 2);
        QTest::keyClick(&strip.view, Qt::Key_Down);
        QTest::keyClick(&strip.view, Qt::Key_Down);
        QTest::keyClick(&strip.view, Qt::Key_Return);
        ASSERT_EQ(submitted.size(), 1);
        EXPECT_EQ(submitted.takeFirst()[0].toString(), "EQ:" + coin.toUpper());
        settleViews();
    }
}

TEST(ChartHeader, SearchFieldSubmitsOnEnterAndClosesOnEscape) {
    StripView strip(1146);
    strip.activate();
    QSignalSpy submitted(&strip.model, &HeaderStripModel::symbolSubmitted);
    strip.click("headerSymbol");
    ASSERT_TRUE(strip.model.searchOpen());
    settleViews();
    auto *field = strip.strip()->findChild<QQuickItem *>("headerSymbolField");
    ASSERT_TRUE(field);
    ASSERT_TRUE(QTest::qWaitFor([&] { return field->hasActiveFocus(); }, kHangMs));
    EXPECT_EQ(field->property("selectedText").toString(), "BTC-USD");
    typeInto(strip.view, "  eth-usd ");
    EXPECT_EQ(field->property("text").toString(), "  eth-usd ");
    QTest::keyClick(&strip.view, Qt::Key_Return);
    ASSERT_EQ(submitted.size(), 1);
    EXPECT_EQ(submitted[0][0].toString(), "ETH-USD");
    EXPECT_EQ(strip.model.symbol(), "ETH-USD");
    EXPECT_FALSE(strip.model.searchOpen());
    settleViews();
    EXPECT_TRUE(strip.control("headerSymbol"));

    strip.model.openSearch(); // the quick-search command
    ASSERT_TRUE(QTest::qWaitFor([&] { return field->hasActiveFocus(); }, kHangMs));
    EXPECT_EQ(field->property("selectedText").toString(), "ETH-USD");
    typeInto(strip.view, "sol");
    strip.model.setSymbolText("DOGE-USD"); // a programmatic change shows, without submitting
    settleViews();
    EXPECT_EQ(field->property("text").toString(), "DOGE-USD");
    QTest::keyClick(&strip.view, Qt::Key_Escape);
    EXPECT_FALSE(strip.model.searchOpen());
    EXPECT_EQ(submitted.size(), 1);
    EXPECT_EQ(strip.model.symbol(), "DOGE-USD");
}

// In the chart scene, Escape returns keyboard focus to the chart (its shortcuts work
// again) and a press on the chart closes an open search.
TEST(ChartHeader, SearchReturnsFocusToTheChart) {
    QQuickView view;
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    view.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    view.setSource(QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_EQ(view.status(), QQuickView::Ready) << view.errors().value(0).toString().toStdString();
    HeaderStripModel model;
    auto *shell = view.rootObject();
    auto *area = shell->findChild<QQuickItem *>("chartArea");
    ASSERT_TRUE(area);
    view.resize(1146, 500);
    view.show();
    ASSERT_TRUE(QTest::qWaitForWindowExposed(&view));
    settleViews();
    EXPECT_EQ(area->y(), 0) << "no model: no strip";
    shell->setProperty("headerModel", QVariant::fromValue<QObject *>(&model));
    settleViews();
    EXPECT_EQ(area->y(), 44) << "the strip and its 3 px gutter sit above the chart";
    EXPECT_EQ(area->height(), 500 - 44);
    view.requestActivate();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&view, kHangMs));
    model.openSearch();
    auto *field = shell->findChild<QQuickItem *>("headerSymbolField");
    ASSERT_TRUE(QTest::qWaitFor([&] { return field->hasActiveFocus(); }, kHangMs));
    QTest::keyClick(&view, Qt::Key_Escape);
    EXPECT_FALSE(model.searchOpen());
    EXPECT_TRUE(shell->hasActiveFocus()) << "the chart's keys work again";
    model.openSearch();
    ASSERT_TRUE(QTest::qWaitFor([&] { return field->hasActiveFocus(); }, kHangMs));
    QTest::mouseClick(&view, Qt::LeftButton, {}, QPoint(400, 300));
    settleViews();
    EXPECT_FALSE(model.searchOpen());
    EXPECT_TRUE(shell->hasActiveFocus());
}

TEST(ChartHeader, SlashAndEscapeAfterDismissingTheChartMenu) {
    const auto restore = qScopeGuard([] { closeMenus(); });
    HeaderStripModel model;
    TempStore t;
    HeatmapSettingsModel settings(t.store, "main", t.config);
    HeatmapChartControls controls(&settings);
    // In the desktop host the first enabled row is Chart settings. Without
    // its hook Qt may open the next submenu and Escape closes only that level.
    HeatmapChartControls::MenuHooks hooks;
    hooks.openSettings = [](const QString &) { ADD_FAILURE() << "Escape must not open settings"; };
    controls.setMenuHooks(hooks);
    controls.setHeader(&model);
    model.setChartAttached(true);
    QQuickView view;
    QObject::connect(view.engine(), &QQmlEngine::warnings, &view, [](const QList<QQmlError> &warnings) {
        for (const auto &warning : warnings)
            if (warning.url().fileName() == "LayerReadout.qml")
                EXPECT_FALSE(warning.description().contains("Binding loop")) << warning.toString().toStdString();
    });
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    view.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    view.setSource(QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_EQ(view.status(), QQuickView::Ready);
    auto *shell = view.rootObject();
    shell->setProperty("headerModel", QVariant::fromValue<QObject *>(&model));
    view.resize(1024, 500);
    new QuickTabChain(&view); // ChartDock routes Tab through the same chain on macOS.
    view.show();
    view.requestActivate();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&view, kHangMs));
    auto *button = model.control("headerSettings");
    ASSERT_TRUE(button);
    auto *menu = model.chartMenu();
    const auto dismiss = [&] {
        ASSERT_TRUE(model.acceptsChartKeys());
        for (int i = 0; i < 50 && !button->hasActiveFocus(); ++i) QTest::keyClick(&view, Qt::Key_Tab);
        ASSERT_TRUE(button->hasActiveFocus()) << "Tab reaches the chart menu";
        ASSERT_FALSE(model.searchOpen());
        QTest::keyClick(&view, Qt::Key_Return);
        ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible() && menu->activeAction() && menu->hasFocus(); }, kHangMs));
        ASSERT_EQ(menu->activeAction()->objectName(), "chartMenuSettings");
        ASSERT_EQ(QApplication::activePopupWidget(), menu);
        EXPECT_FALSE(model.acceptsChartKeys());
        QTest::keyClick(menu, Qt::Key_Escape);
        ASSERT_TRUE(QTest::qWaitFor([&] { return !menu->isVisible(); }, kHangMs));
        ASSERT_TRUE(model.acceptsChartKeys());
        // The offscreen plugin leaves its last popup as the active window.
        // Cocoa must restore the chart unaided. Never refocus a control here.
        if (QGuiApplication::platformName() == "offscreen") view.requestActivate();
        ASSERT_TRUE(QTest::qWaitFor([&] { return button->hasActiveFocus(); }, kHangMs));
    };
    ASSERT_NO_FATAL_FAILURE(dismiss());
    QTest::keyClick(&view, Qt::Key_Escape);
    EXPECT_TRUE(shell->hasActiveFocus()) << "second Escape returns to the plot";
    ASSERT_NO_FATAL_FAILURE(dismiss());
    QTest::keyClick(&view, Qt::Key_1);
    auto *entry = shell->findChild<QQuickItem *>("intervalField");
    ASSERT_TRUE(entry);
    EXPECT_FALSE(entry->hasActiveFocus());
    QTest::keyClick(&view, Qt::Key_Slash);
    ASSERT_TRUE(model.searchOpen()) << "slash works without a click after dismissing a menu";
    auto *field = model.control("headerSymbolField");
    ASSERT_TRUE(field && field->hasActiveFocus());
    QTest::keyClick(&view, Qt::Key_Escape);
    EXPECT_FALSE(model.searchOpen());
    EXPECT_TRUE(shell->hasActiveFocus());
}

// The Heatmap menu's liquidity row is built once: chart syncs (range, mode, tick) while the
// menu is open keep the same editor, and its value text follows.
TEST(ChartHeader, OpenHeatmapMenuKeepsItsRangeEditorThroughSyncs) {
    HeaderStripModel model;
    model.setLiquidityRange(0.01, 100, 0.05, 50);
    model.openMenu("heatmap", nullptr);
    auto *menu = model.heatmapMenu();
    ASSERT_TRUE(menu->isVisible());
    auto *entry = qobject_cast<QWidgetAction *>(menuAction(menu, "heatmapMenuLiquidityRange"));
    ASSERT_TRUE(entry);
    QPointer<QWidget> editor = entry->defaultWidget();
    QPointer<LiquidityRangeSlider> slider = menu->findChild<LiquidityRangeSlider *>("liquidityRangeSlider");
    ASSERT_TRUE(editor && slider);
    const auto before = menuEntries(menu);
    model.setModeState({false, true, true});
    model.setLiquidityRange(0.01, 100, 0.2, 20);
    model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    QCoreApplication::processEvents();
    EXPECT_TRUE(menu->isVisible());
    ASSERT_TRUE(editor && slider) << "a sync must not delete the open editor";
    EXPECT_EQ(menuEntries(menu), before);
    EXPECT_EQ(menu->findChild<QLabel *>("heatmapMenuRangeText")->text(), model.liqText());
    closeMenus();
}

// The slider row is a widget Qt does not lay out: its title starts on the text column of the
// rows around it, and it says whether the range is fitted or fixed.
TEST(ChartHeader, TheRangeRowLinesUpWithTheMenuAndNamesItsMode) {
    const auto restore = qScopeGuard([] { closeMenus(); });
    HeaderStripModel model;
    model.setLiquidityRange(0.01, 100, 0.05, 50);
    model.setTickSelectorState({true, {}, 500, 500, {500}, 100, {}});
    HeaderStripModel::DepthScale scale;
    scale.fitted = true;
    model.setDepthScale(scale);
    model.openMenu("heatmap", nullptr);
    QMenu *menu = model.heatmapMenu();
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs));
    menu->setActiveAction(nullptr);
    auto *title = menu->findChild<QLabel *>("heatmapMenuRangeTitle");
    ASSERT_TRUE(title);
    EXPECT_EQ(title->text(), "Liquidity range · Auto fit");
    const QImage pixels = menu->grab().toImage().convertToFormat(QImage::Format_ARGB32);
    const qreal dpr = pixels.devicePixelRatio();
    const auto inkLeft = [&](const QRect &area) { // past the icon column
        for (int x = int(35 * dpr); x < pixels.width(); ++x)
            for (int y = int(area.top() * dpr); y < int(area.bottom() * dpr); ++y)
                if (pixels.pixelColor(x, y).lightness() > 120) return x / dpr;
        return -1.0;
    };
    const double palette = inkLeft(menu->actionGeometry(menu->findChild<QMenu *>("heatmapMenuPalette")->menuAction()));
    const double row = inkLeft(QRect(title->mapTo(menu, QPoint(0, 0)), title->size()));
    ASSERT_GT(palette, 35);
    EXPECT_NEAR(row, palette, 1.5);
    scale.manual = true;
    model.setDepthScale(scale);
    EXPECT_EQ(title->text(), "Liquidity range · Fixed");
}

TEST(ChartHeader, ChartShortcutOpensCompleteMenuFromWidgetsAndEmbeddedQuickWindow) {
    QMainWindow window;
    auto *outside = new QLineEdit(&window);
    window.setCentralWidget(outside);
    auto *dock = new ChartDock(&window);
    window.addDockWidget(Qt::RightDockWidgetArea, dock);
    window.resize(2100, 500);
    window.show();
    window.raise();
    window.activateWindow();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&window, kHangMs));
    QTest::qWait(40);
    auto *header = dock->header();
    auto *shortcut = dock->findChild<QShortcut *>("chartControlsShortcut");
    ASSERT_TRUE(shortcut);
    EXPECT_EQ(shortcut->context(), Qt::WidgetWithChildrenShortcut);
    dock->qmlContainer()->setFocus();
    dock->qquickView()->requestActivate();
    ASSERT_TRUE(QTest::qWaitFor([&] { return QGuiApplication::focusWindow() == dock->qquickView(); }, kHangMs));
    QTest::keyClick(dock->qquickView(), Qt::Key_F10, Qt::ShiftModifier);
    QTest::qWait(10);
    EXPECT_TRUE(header->controlsMenu()->isVisible()) << "embedded QQuickView focus";
    EXPECT_EQ(menuEntries(header->controlsMenu()).first(), "Candles");
    EXPECT_TRUE(menuAction(header->controlsMenu(), "chartQuickSearchAction"));
    EXPECT_TRUE(menuAction(header->controlsMenu(), "chartScreenshotAction"));
    exerciseMenuKeyboard(header->controlsMenu());
    header->controlsMenu()->hide();
    QTest::qWait(20);
    window.raise();
    window.activateWindow();
    window.windowHandle()->requestActivate();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&window, kHangMs));
    outside->setFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return outside->hasFocus(); }, kHangMs));
    QTest::keyClick(outside, Qt::Key_F10, Qt::ShiftModifier);
    QTest::qWait(10);
    EXPECT_FALSE(header->controlsMenu()->isVisible());
}

// The Heatmap menu's editor row: WASD typed into an editor stays the editor's, arrows and
// WASD walk the menu and its submenus like every strip menu.
TEST(ChartHeader, HeatmapMenuKeyboardFocusArrowsWasdAndEditorTyping) {
    HeaderStripModel model;
    model.setModeState({true, false, true});
    model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    model.openMenu("heatmap", nullptr);
    auto *menu = model.heatmapMenu();
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, kHangMs));
    auto *entry = new QWidgetAction(menu);
    auto *editor = new QLineEdit(menu);
    entry->setDefaultWidget(editor);
    menu->addAction(entry);
    menu->setActiveAction(entry);
    editor->setFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return editor->hasFocus(); }, kHangMs));
    // Deliver through the popup window, which routes to its focused editor. Sending
    // directly to the QLineEdit would bypass that production path.
    for (int key : {Qt::Key_W, Qt::Key_A, Qt::Key_S, Qt::Key_D})
        QTest::keyClick(menu->windowHandle(), static_cast<Qt::Key>(key));
    EXPECT_EQ(editor->text(), "wasd");
    EXPECT_TRUE(menu->isVisible());
    EXPECT_TRUE(editor->hasFocus());
    auto *slider = menu->findChild<LiquidityRangeSlider *>("liquidityRangeSlider");
    ASSERT_TRUE(slider);
    menu->setActiveAction(menuAction(menu, "heatmapMenuLiquidityRange"));
    slider->setFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return slider->hasFocus(); }, kHangMs));
    auto *active = menu->activeAction();
    QTest::keyClick(slider, Qt::Key_D);
    EXPECT_TRUE(slider->hasFocus());
    EXPECT_EQ(menu->activeAction(), active) << "WASD must not redirect an editor's ignored keys";
    menu->removeAction(entry);
    delete entry;
    menu->setFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, kHangMs));
    menu->setActiveAction(menu->actions().first());
    active = menu->activeAction();
    QTest::keyClick(menu, Qt::Key_S, Qt::ControlModifier);
    EXPECT_EQ(menu->activeAction(), active);
    ASSERT_TRUE(QApplication::focusWidget());
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Escape);
    EXPECT_FALSE(menu->isVisible());
    // Arrows and WASD walk the Heatmap menu's submenus.
    model.openMenu("heatmap", nullptr);
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, kHangMs));
    menu->setActiveAction(model.tickMenu()->menuAction());
    QTest::keyClick(menu->windowHandle(), Qt::Key_D);
    EXPECT_TRUE(QTest::qWaitFor([&] { return model.tickMenu()->isVisible(); }, kHangMs));
    closeMenus();
}

// The keyboard reaches the Heatmap menu's liquidity row: Down from the entry above lands on it
// and gives the slider focus; Left and Right step the focused handle through the strip
// slider's call (liquidityStep: a final, persisted edit), Home and End pick the handle; Down
// goes on to the next entry without editing, and Escape closes.
TEST(ChartHeader, HeatmapMenuRangeRowTakesArrowStepsAndDownMovesOn) {
    HeaderStripModel model;
    model.setModeState({true, false, true});
    model.setLiquidityRange(0.01, 100, 0.05, 50);
    model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    QSignalSpy edits(&model, &HeaderStripModel::liquidityRangeEdited);
    model.openMenu("heatmap", nullptr);
    auto *menu = model.heatmapMenu();
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, kHangMs));
    auto *row = menuAction(menu, "heatmapMenuLiquidityRange");
    auto *slider = menu->findChild<LiquidityRangeSlider *>("liquidityRangeSlider");
    ASSERT_TRUE(row && slider);
    const auto press = [](Qt::Key key, Qt::KeyboardModifiers modifiers = {}) {
        auto *target = QApplication::focusWidget();
        ASSERT_TRUE(target);
        QTest::keyClick(target, key, modifiers);
        QTest::qWait(10);
    };
    menu->setActiveAction(model.tickMenu()->menuAction());
    press(Qt::Key_Down);
    ASSERT_EQ(menu->activeAction(), row) << "Down reaches the liquidity row";
    ASSERT_TRUE(QTest::qWaitFor([&] { return slider->hasFocus(); }, kHangMs)) << "the row gives its slider focus";
    const double low = model.liquidityRange().low(), high = model.liquidityRange().high();
    press(Qt::Key_Home);
    press(Qt::Key_Right);
    ASSERT_EQ(edits.size(), 1);
    EXPECT_GT(model.liquidityRange().low(), low);
    EXPECT_TRUE(edits[0][2].toBool()) << "a step is a final edit";
    press(Qt::Key_End);
    press(Qt::Key_Left, Qt::ShiftModifier);
    EXPECT_LT(model.liquidityRange().high(), high);
    EXPECT_EQ(slider->focusedHandle(), 1);
    const double steppedLow = model.liquidityRange().low(), steppedHigh = model.liquidityRange().high();
    press(Qt::Key_Down);
    EXPECT_NE(menu->activeAction(), row) << "Down moves on";
    EXPECT_EQ(menu->activeAction(), menu->findChild<QMenu *>("heatmapMenuPalette")->menuAction()) << "the Palette entry";
    EXPECT_DOUBLE_EQ(model.liquidityRange().low(), steppedLow) << "moving on does not edit";
    EXPECT_DOUBLE_EQ(model.liquidityRange().high(), steppedHigh);
    auto *palettes = menu->findChild<QMenu *>("heatmapMenuPalette");
    press(Qt::Key_Right); // now the Palette entry: opens its submenu, no range edit
    ASSERT_TRUE(QTest::qWaitFor([&] { return palettes->isVisible() && palettes->hasFocus(); }, kHangMs)) << "Right opens Palette";
    EXPECT_EQ(edits.size(), 2);
    press(Qt::Key_Escape);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !palettes->isVisible() && menu->hasFocus(); }, kHangMs)) << "Escape closes Palette";
    EXPECT_TRUE(menu->isVisible());
    // Escape with the slider focused (no drag) goes on to the menu: it closes.
    menu->setActiveAction(model.tickMenu()->menuAction());
    press(Qt::Key_Down);
    ASSERT_TRUE(QTest::qWaitFor([&] { return slider->hasFocus(); }, kHangMs));
    press(Qt::Key_Escape);
    EXPECT_TRUE(QTest::qWaitFor([&] { return !menu->isVisible(); }, kHangMs)) << "Escape closes the menu";
    // Escape during a drag ends the drag unchanged: the range at the press, nothing final.
    model.openMenu("heatmap", nullptr);
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, kHangMs));
    const double pressLow = model.liquidityRange().low(), pressHigh = model.liquidityRange().high();
    const QPoint at(int(std::lround(slider->xOf(model.liqLow()))), slider->height() / 2);
    QTest::mousePress(slider, Qt::LeftButton, {}, at);
    QMouseEvent move(QEvent::MouseMove, QPointF(at + QPoint(25, 0)), slider->mapToGlobal(QPointF(at + QPoint(25, 0))),
                     Qt::NoButton, Qt::LeftButton, {});
    QApplication::sendEvent(slider, &move);
    ASSERT_TRUE(model.liquidityRange().dragging());
    ASSERT_NE(model.liquidityRange().low(), pressLow);
    const int beforeEscape = edits.size();
    QTest::keyClick(slider, Qt::Key_Escape);
    EXPECT_FALSE(model.liquidityRange().dragging()) << "Escape ends the drag";
    EXPECT_FALSE(slider->dragging());
    EXPECT_DOUBLE_EQ(model.liquidityRange().low(), pressLow) << "the range at the press";
    EXPECT_DOUBLE_EQ(model.liquidityRange().high(), pressHigh);
    for (int i = beforeEscape; i < edits.size(); ++i) EXPECT_FALSE(edits[i][2].toBool()) << "no final edit";
    EXPECT_TRUE(menu->isVisible()) << "the first Escape is the drag's";
    QTest::mouseRelease(slider, Qt::LeftButton, {}, at + QPoint(25, 0));
    EXPECT_DOUBLE_EQ(model.liquidityRange().low(), pressLow) << "a late release does nothing";
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Escape);
    EXPECT_TRUE(QTest::qWaitFor([&] { return !menu->isVisible(); }, kHangMs));
}

// The liquidity row is a slider in the accessible tree: Qt shows a QWidgetAction as a leaf menu
// item, so the row's own item holds the slider. The slider's value is the focused handle's
// base-asset size; arrow keys and the increase/decrease actions change it (value-change
// events), press moves to the other handle, a set value is a final edit. It advertises only
// actions Qt's Cocoa bridge translates, and both handles move through those alone: the bridge
// drops any other action name, so VoiceOver could not use it.
TEST(ChartHeader, TheLiquidityRowIsAnAccessibleSliderInTheMenuTree) {
    // Qt 6.11.2, src/plugins/platforms/cocoa/qcocoaaccessibility.mm, getTranslatedAction: the Qt
    // actions with an NSAccessibility action; qcocoaaccessibilityelement.mm exports only these.
    const QStringList cocoaTranslated{QAccessibleActionInterface::pressAction(),
                                      QAccessibleActionInterface::increaseAction(),
                                      QAccessibleActionInterface::decreaseAction(),
                                      QAccessibleActionInterface::showMenuAction(),
                                      QAccessibleActionInterface::setFocusAction(),
                                      QAccessibleActionInterface::toggleAction()};
    static QList<double> values;
    values.clear();
    const auto previousHandler = QAccessible::installUpdateHandler([](QAccessibleEvent *event) {
        if (event->type() == QAccessible::ValueChanged && qobject_cast<LiquidityRangeSlider *>(event->object()))
            values << static_cast<QAccessibleValueChangeEvent *>(event)->value().toDouble();
    });
    QAccessible::setActive(true);
    const auto restore = qScopeGuard([&] {
        QAccessible::installUpdateHandler(previousHandler);
        QAccessible::setActive(false);
        closeMenus();
    });
    HeaderStripModel model;
    model.setLiquidityRange(0.01, 100, 0.05, 50);
    model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    QSignalSpy edits(&model, &HeaderStripModel::liquidityRangeEdited);
    model.openMenu("heatmap", nullptr);
    QMenu *menu = model.heatmapMenu();
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, kHangMs));
    QAction *rowAction = menuAction(menu, "heatmapMenuLiquidityRange");
    QAccessibleInterface *menuItem = QAccessible::queryAccessibleInterface(menu);
    ASSERT_TRUE(menuItem);
    QAccessibleInterface *row = nullptr;
    for (int i = 0; i < menuItem->childCount(); ++i)
        if (menuItem->child(i) && menuItem->child(i)->object() == rowAction) row = menuItem->child(i);
    ASSERT_TRUE(row) << "the row is in the menu's accessible tree";
    EXPECT_EQ(row->role(), QAccessible::MenuItem);
    EXPECT_EQ(row->text(QAccessible::Name), "Liquidity range");
    ASSERT_EQ(row->childCount(), 1) << "the row holds the slider";
    QAccessibleInterface *slider = row->child(0);
    ASSERT_TRUE(slider);
    EXPECT_EQ(slider->role(), QAccessible::Slider);
    EXPECT_EQ(slider->parent(), row);
    EXPECT_EQ(menuItem->indexOfChild(row), menuItem->indexOfChild(slider->parent()));
    QAccessibleValueInterface *value = slider->valueInterface();
    ASSERT_TRUE(value);
    EXPECT_DOUBLE_EQ(value->currentValue().toDouble(), 0.05);
    EXPECT_DOUBLE_EQ(value->minimumValue().toDouble(), model.liquidityRange().endLo());
    EXPECT_DOUBLE_EQ(value->maximumValue().toDouble(), model.liquidityRange().endHi());
    EXPECT_EQ(slider->text(QAccessible::Name), "Liquidity range, low handle (press for the high handle)");
    EXPECT_EQ(slider->text(QAccessible::Value), model.liqText());
    // The keyboard, through the menu: Down reaches the row, Right steps the low handle.
    menu->setActiveAction(model.tickMenu()->menuAction());
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Down);
    auto *widget = menu->findChild<LiquidityRangeSlider *>("liquidityRangeSlider");
    ASSERT_TRUE(QTest::qWaitFor([&] { return widget->hasFocus(); }, kHangMs));
    QTest::keyClick(widget, Qt::Key_Right);
    EXPECT_GT(value->currentValue().toDouble(), 0.05);
    ASSERT_FALSE(values.isEmpty()) << "a value-change event";
    EXPECT_DOUBLE_EQ(values.last(), value->currentValue().toDouble());
    // The actions: every advertised one is one the Cocoa bridge exports, and both handles move
    // through advertised actions only (no direct name, as a macOS client sees them).
    QAccessibleActionInterface *actions = slider->actionInterface();
    ASSERT_TRUE(actions);
    const QStringList advertised = actions->actionNames();
    for (const QString &name : advertised)
        EXPECT_TRUE(cocoaTranslated.contains(name)) << name.toStdString() << " is dropped by the Cocoa bridge";
    auto act = [&](const QString &name) {
        if (!advertised.contains(name) || !cocoaTranslated.contains(name)) {
            ADD_FAILURE() << name.toStdString() << " is not an action a macOS client can send";
            return;
        }
        actions->doAction(name);
    };
    // The low handle: down one step.
    const double stepped = value->currentValue().toDouble();
    act(QAccessibleActionInterface::decreaseAction());
    EXPECT_LT(value->currentValue().toDouble(), stepped);
    EXPECT_DOUBLE_EQ(model.liquidityRange().low(), value->currentValue().toDouble());
    const double low = model.liquidityRange().low();
    // Press: the high handle, then down one step; the low handle stays.
    act(QAccessibleActionInterface::pressAction());
    EXPECT_EQ(slider->text(QAccessible::Name), "Liquidity range, high handle (press for the low handle)");
    ASSERT_DOUBLE_EQ(value->currentValue().toDouble(), model.liquidityRange().high());
    const double high = model.liquidityRange().high();
    act(QAccessibleActionInterface::decreaseAction());
    EXPECT_LT(model.liquidityRange().high(), high) << "the high handle moved through advertised actions";
    EXPECT_DOUBLE_EQ(value->currentValue().toDouble(), model.liquidityRange().high());
    EXPECT_DOUBLE_EQ(model.liquidityRange().low(), low);
    // Press again: back to the low handle, which rises.
    act(QAccessibleActionInterface::pressAction());
    EXPECT_EQ(slider->text(QAccessible::Name), "Liquidity range, low handle (press for the high handle)");
    act(QAccessibleActionInterface::increaseAction());
    EXPECT_GT(model.liquidityRange().low(), low);
    act(QAccessibleActionInterface::pressAction());
    ASSERT_EQ(slider->text(QAccessible::Name), "Liquidity range, high handle (press for the low handle)");
    value->setCurrentValue(20.0);
    EXPECT_NEAR(model.liquidityRange().high(), 20.0, 0.1);
    ASSERT_FALSE(edits.isEmpty());
    EXPECT_TRUE(edits.last()[2].toBool()) << "a set value is a final edit";
}

// A mouse drag owns the liquidity range until it ends: the accessible press (and the other
// accessible edits) wait, as the keys do. A handle switch mid-drag would announce the high
// handle while the drag still moves and commits the low one. After the release, or after
// Escape ends the drag, press switches again.
TEST(ChartHeader, TheLiquidityPressActionWaitsForAMouseDrag) {
    const auto restore = qScopeGuard([] { closeMenus(); });
    HeaderStripModel model;
    model.setLiquidityRange(0.01, 100, 0.05, 50);
    model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    model.openMenu("heatmap", nullptr);
    QMenu *menu = model.heatmapMenu();
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, kHangMs));
    auto *slider = menu->findChild<LiquidityRangeSlider *>("liquidityRangeSlider");
    ASSERT_TRUE(slider);
    QAccessibleInterface *item = QAccessible::queryAccessibleInterface(slider);
    ASSERT_TRUE(item);
    QAccessibleActionInterface *actions = item->actionInterface();
    QAccessibleValueInterface *value = item->valueInterface();
    ASSERT_TRUE(actions && value);
    ASSERT_TRUE(actions->actionNames().contains(QAccessibleActionInterface::pressAction()));
    const QString lowName = "Liquidity range, low handle (press for the high handle)";
    const QString highName = "Liquidity range, high handle (press for the low handle)";
    auto pressLow = [&] { // a mouse press on the low handle
        const QPoint at(int(std::lround(slider->xOf(model.liqLow()))), slider->height() / 2);
        QTest::mousePress(slider, Qt::LeftButton, {}, at);
        return at;
    };
    auto moveTo = [&](QPoint to) {
        QMouseEvent move(QEvent::MouseMove, QPointF(to), slider->mapToGlobal(QPointF(to)), Qt::NoButton, Qt::LeftButton, {});
        QApplication::sendEvent(slider, &move);
    };
    auto expectLow = [&](const char *when) {
        EXPECT_EQ(slider->focusedHandle(), 0) << when;
        EXPECT_EQ(item->text(QAccessible::Name), lowName) << when;
        EXPECT_DOUBLE_EQ(value->currentValue().toDouble(), model.liquidityRange().low()) << when;
    };
    // A drag, then release.
    const double high = model.liquidityRange().high();
    const QPoint at = pressLow();
    ASSERT_TRUE(slider->dragging());
    actions->doAction(QAccessibleActionInterface::pressAction());
    expectLow("press during the drag");
    const double dragged = model.liquidityRange().low();
    actions->doAction(QAccessibleActionInterface::increaseAction());
    value->setCurrentValue(20.0);
    EXPECT_TRUE(slider->dragging()) << "an accessible edit does not end the drag";
    EXPECT_DOUBLE_EQ(model.liquidityRange().low(), dragged) << "no accessible edit during the drag";
    EXPECT_DOUBLE_EQ(model.liquidityRange().high(), high);
    moveTo(at + QPoint(25, 0));
    expectLow("a move after the press");
    QTest::mouseRelease(slider, Qt::LeftButton, {}, at + QPoint(25, 0));
    ASSERT_FALSE(slider->dragging());
    EXPECT_GT(model.liquidityRange().low(), 0.05) << "the drag committed the low handle";
    EXPECT_DOUBLE_EQ(model.liquidityRange().high(), high);
    expectLow("after the release");
    actions->doAction(QAccessibleActionInterface::pressAction());
    EXPECT_EQ(slider->focusedHandle(), 1) << "press works again after the release";
    EXPECT_EQ(item->text(QAccessible::Name), highName);
    // A drag, then Escape (the drag ends unchanged).
    const QPoint again = pressLow();
    ASSERT_TRUE(slider->dragging());
    expectLow("the mouse picked the low handle");
    moveTo(again + QPoint(25, 0));
    actions->doAction(QAccessibleActionInterface::pressAction());
    expectLow("press during the second drag");
    QTest::keyClick(slider, Qt::Key_Escape);
    ASSERT_FALSE(slider->dragging());
    expectLow("after Escape");
    actions->doAction(QAccessibleActionInterface::pressAction());
    EXPECT_EQ(slider->focusedHandle(), 1) << "press works again after Escape";
    EXPECT_EQ(item->text(QAccessible::Name), highName);
    QTest::mouseRelease(slider, Qt::LeftButton, {}, again + QPoint(25, 0));
}

// The Tick submenu is shared by the Heatmap, Footprint and complete menus: it lists the presets
// of the moment each time it opens (not only when a parent opened), and its entry's state
// follows the tick at once.
TEST(ChartHeader, TheSharedTickMenuRefreshesWhenItOpens) {
    HeaderStripModel model;
    QMenu *tick = model.tickMenu();
    model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    emit model.heatmapMenu()->aboutToShow();
    EXPECT_EQ(menuEntries(tick), (QStringList{"$0.1", "$0.2"}));
    // More data loaded while the Heatmap menu stays open.
    model.setTickSelectorState({true, {}, 10, 10, {10, 20, 50}, 100, {}});
    emit tick->aboutToShow();
    EXPECT_EQ(menuEntries(tick), (QStringList{"$0.1", "$0.2", "$0.5"}));
    QSignalSpy picks(&model, &HeaderStripModel::tickPresetRequested);
    menuAction(tick, "controlsTickPreset", 2)->trigger();
    ASSERT_EQ(picks.size(), 1);
    EXPECT_EQ(picks[0][0].toLongLong(), 50) << "the units of the moment";
    model.setTickSelectorState({false, "No chart is attached", 0, 0, {}, 100, {}});
    EXPECT_FALSE(tick->menuAction()->isEnabled()) << "the entry follows the tick at once";
    EXPECT_EQ(tick->menuAction()->toolTip(), "No chart is attached");
}

// The chartmenu screenshot target grabs only a menu of the header's graph.
TEST(ChartHeader, TheHeaderKnowsItsMenuGraph) {
    HeaderStripModel model;
    for (QMenu *menu : {model.chartMenu(), model.controlsMenu(), model.candlesMenu(), model.heatmapMenu(),
                        model.footprintMenu(), model.profileMenu(), model.tickMenu(),
                        model.heatmapMenu()->findChild<QMenu *>("heatmapMenuPalette"),
                        model.footprintMenu()->findChild<QMenu *>("footprintMenuDust")}) {
        ASSERT_TRUE(menu);
        EXPECT_TRUE(model.isHeaderMenu(menu)) << menu->objectName().toStdString();
    }
    QMenu other;
    other.addMenu("Sub");
    EXPECT_FALSE(model.isHeaderMenu(&other));
    EXPECT_FALSE(model.isHeaderMenu(nullptr));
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

TEST(ChartShell, DrawingPickerOwnsPointerAndTabOnlyForFocusedDraft) {
    QQuickView view;
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    view.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    view.resize(960,640);
    view.setSource(QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_EQ(view.status(),QQuickView::Ready) << view.errors().value(0).toString().toStdString();
    new QuickTabChain(&view);
    auto* canvas=view.rootObject()->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    auto* panel=view.rootObject()->findChild<QQuickItem*>("drawingPicker");
    ASSERT_TRUE(canvas && panel);
    auto* editor=qobject_cast<chart::DrawingEditor*>(canvas->view()->drawings());
    ASSERT_TRUE(editor);
    canvas->setHeatmapService(&lab::LabData::instance().service());
    canvas->setActiveSymbol("BTC-USD");
    canvas->view()->setTimeframe(int(minute));
    canvas->view()->setViewport(epoch+kHourMs,epoch+2*kHourMs,99900,100300);
    // A normal offscreen platform window can take focus but has no Metal
    // swapchain. Submit the real shell through render control before exercising
    // the focus chain and pointer input in its activatable window.
    lab::OffscreenQuick scene;
    if (QQuickWindow::sceneGraphBackend()!=QStringLiteral("software")) {
        QString error;
        ASSERT_TRUE(scene.create(view.size(),&error)) << error.toStdString();
        auto* shell=view.rootObject();
        shell->setParentItem(scene.window()->contentItem());
        shell->setSize(view.size());
        QCoreApplication::processEvents();
        ASSERT_TRUE(scene.renderFrameOnly(&error)) << error.toStdString();
        shell->setParentItem(view.contentItem());
        ASSERT_TRUE(scene.renderFrameOnly(&error)) << error.toStdString();
    }
    view.show();
    view.requestActivate();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&view,kHangMs));
    ASSERT_TRUE(QTest::qWaitFor([&]{return canvas->currentTimeAxisMapping().valid;},kHangMs));
    auto send=[&](QEvent::Type type,QPointF at,quint64 t) {
        QMouseEvent e(type,at,at,type==QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                      type==QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton,Qt::NoModifier);
        e.setTimestamp(t);
        QCoreApplication::sendEvent(canvas,&e);
    };
    send(QEvent::MouseButtonPress,{140,105},1000);
    send(QEvent::MouseMove,{220,160},1320);
    send(QEvent::MouseButtonRelease,{335,260},1360);
    ASSERT_TRUE(QTest::qWaitFor([&]{return panel->isVisible();},kHangMs));
    EXPECT_TRUE(canvas->hasActiveFocus());
    EXPECT_EQ(panel->size(),QSizeF(300,136));
    const auto original=editor->state();
    send(QEvent::MouseButtonPress,{140,105},1400);
    send(QEvent::MouseMove,{160,125},1430);
    ASSERT_FALSE(panel->isVisible());
    EXPECT_TRUE(canvas->property("drawingDraftActive").toBool());
    QTest::keyClick(&view,Qt::Key_Tab);
    EXPECT_TRUE(canvas->hasActiveFocus());
    QTest::keyClick(&view,Qt::Key_Escape);
    EXPECT_EQ(editor->state(),original);
    send(QEvent::MouseButtonRelease,{160,125},1450);
    ASSERT_TRUE(panel->isVisible());
    const auto position=panel->position();
    auto click=[&](QPointF at){QTest::mouseClick(&view,Qt::LeftButton,{},panel->mapToScene(at).toPoint());};
    EXPECT_FALSE(panel->findChild<QQuickItem*>("drawing-magnet")) << "the header's magnet serves every point";
    auto* overlay=view.rootObject()->findChild<CandlestickOverlayItem*>();
    ASSERT_TRUE(overlay);
    CandleSeriesBuffer bars;
    canvas->setCandleBuffer(&bars);
    overlay->setCandleBuffer(&bars);
    overlay->setCandleStyle(1);
    EXPECT_EQ(editor->property("candleSymbol").toString(),"BTC-USD");
    view.rootObject()->setProperty("showCandles",false);
    EXPECT_TRUE(editor->property("candleSymbol").toString().isEmpty());
    view.rootObject()->setProperty("showCandles",true);
    overlay->setCandleStyle(2);
    EXPECT_TRUE(editor->property("candleSymbol").toString().isEmpty());
    overlay->setCandleBuffer(nullptr);
    canvas->setCandleBuffer(nullptr);
    click({85,110});
    EXPECT_EQ(editor->state()["color"].toInt(),3);
    EXPECT_TRUE(canvas->hasActiveFocus());
    const auto tool=editor->state()["tool"].toInt();
    QTest::keyClick(&view,Qt::Key_Tab);
    EXPECT_NE(editor->state()["tool"].toInt(),tool);
    EXPECT_EQ(panel->position(),position);
    EXPECT_TRUE(canvas->hasActiveFocus());
    QTest::keyClick(&view,Qt::Key_Backtab);
    EXPECT_EQ(editor->state()["tool"].toInt(),tool);
    QTest::mouseMove(&view,panel->mapToScene({90,60}).toPoint());
    QCoreApplication::processEvents();
    const auto remaining=editor->remaining();
    QTest::qWait(100);
    EXPECT_DOUBLE_EQ(editor->remaining(),remaining);
    QTest::mouseMove(&view,canvas->mapToScene({25,25}).toPoint());
    ASSERT_TRUE(QTest::qWaitFor([&]{return editor->remaining()<remaining;},kHangMs));
    ASSERT_TRUE(panel->isVisible());
    view.hide();
    const auto hidden=editor->remaining();
    QTest::qWait(120);
    EXPECT_DOUBLE_EQ(editor->remaining(),hidden);
    view.show();
    view.requestActivate();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&view,kHangMs));
    ASSERT_TRUE(QTest::qWaitFor([&]{return editor->remaining()<hidden;},kHangMs));
    QQuickWindow other;
    other.resize(100,80);
    other.show();
    other.requestActivate();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&other,kHangMs));
    const auto inactive=editor->remaining();
    QTest::qWait(150);
    EXPECT_DOUBLE_EQ(editor->remaining(),inactive);
    other.hide();
    view.requestActivate();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&view,kHangMs));
    QTest::mouseMove(&view,canvas->mapToScene({30,25}).toPoint());
    ASSERT_TRUE(QTest::qWaitFor([&]{return !panel->isVisible();},2*kHangMs));
    send(QEvent::MouseButtonPress,{140,105},8000);
    send(QEvent::MouseButtonRelease,{140,105},8050);
    ASSERT_TRUE(panel->isVisible());
    ASSERT_TRUE(editor->state()["editing"].toBool());
    EXPECT_EQ(editor->remaining(),-1.);
    editor->advanceTime(12000);
    EXPECT_TRUE(panel->isVisible());
    editor->invoke("accept");
    send(QEvent::MouseButtonPress,{110,360},8100);
    send(QEvent::MouseButtonRelease,{360,360},8500);
    editor->invoke("weight");
    send(QEvent::MouseButtonPress,{110,360},8600);
    send(QEvent::MouseButtonRelease,{125,360},8700);
    send(QEvent::MouseButtonPress,{140,105},8800);
    send(QEvent::MouseButtonRelease,{140,105},8850);
    ASSERT_TRUE(panel->isVisible());
    ASSERT_TRUE(editor->state()["editing"].toBool());
    EXPECT_FALSE(editor->state()["heavy"].toBool()) << "the first drawing, not the heavy one";
    click({250,22});
    send(QEvent::MouseButtonPress,{250,110},9000);
    send(QEvent::MouseMove,{100,110},9400);
    send(QEvent::MouseMove,{100,300},9450);
    send(QEvent::MouseButtonRelease,{250,300},9500);
    ASSERT_EQ(editor->state()["options"].toList().size(),10);
    const auto placement=panel->position();
    click({181,22});
    ASSERT_EQ(panel->property("page").toInt(),1);
    click({54,22});
    ASSERT_EQ(editor->state()["tool"].toInt(),int(chart::DrawingTool::Long));
    EXPECT_EQ(editor->state()["ratio"].toString(),"2.00");
    EXPECT_EQ(panel->position(),placement);
    QTest::keyClick(&view,Qt::Key_Tab);
    EXPECT_EQ(editor->state()["tool"].toInt(),int(chart::DrawingTool::Short));
    EXPECT_EQ(panel->property("page").toInt(),1);
    click({248,110}); // Favorite Short, moving the active tool to the first page.
    EXPECT_EQ(panel->property("page").toInt(),0);
    QTest::keyClick(&view,Qt::Key_Backtab);
    EXPECT_EQ(editor->state()["tool"].toInt(),int(chart::DrawingTool::Profile));
    EXPECT_EQ(panel->property("page").toInt(),1);
    EXPECT_TRUE(editor->state()["study"].toBool());
    EXPECT_EQ(editor->state()["interval"].toString(),"1m");
    EXPECT_EQ(editor->state()["result"].toString(),"Flow unavailable");
    click({118,22});
    EXPECT_EQ(editor->state()["tool"].toInt(),int(chart::DrawingTool::Vwap));
    click({250,22});
    EXPECT_FALSE(panel->isVisible());
    EXPECT_TRUE(canvas->hasActiveFocus());
    QTest::keyClick(&view,Qt::Key_Tab);
    EXPECT_FALSE(canvas->hasActiveFocus());
    canvas->setHeatmapService(nullptr);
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
    ASSERT_TRUE(QTest::qWaitFor([&] { return !component.isLoading(); }, 3000))
        << "shared QML tooltip component to finish loading";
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
    ASSERT_TRUE(QTest::qWaitFor([&] { return !component.isLoading(); }, 3000))
        << "themed QML tooltip component to finish loading";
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

// The book ladder reserves no strip: the plot reaches the price axis with the ladder on or
// off and at any ladder width (the bars draw over the plot's right edge), and the axis
// keeps its place and its controls.
TEST(ChartShell, TheLadderReservesNoStripThePlotReachesThePriceAxis) {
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
    auto *axis = shell->findChild<QQuickItem *>("priceAxisControl");
    ASSERT_TRUE(renderer && axis);
    EXPECT_FALSE(shell->findChild<QQuickItem *>("ladderStrip")) << "no strip item";
    const double width = renderer->width(), axisX = axis->x(), axisWidth = axis->width();
    EXPECT_DOUBLE_EQ(renderer->x() + width, axisX);
    renderer->layers()->setLadderEnabled(true);
    QCoreApplication::processEvents();
    ASSERT_GT(renderer->layers()->ladderWidthPx(), 0);
    EXPECT_DOUBLE_EQ(renderer->width(), width) << "the ladder takes no width from the plot";
    EXPECT_DOUBLE_EQ(renderer->x() + renderer->width(), axisX) << "the plot still reaches the axis";
    EXPECT_DOUBLE_EQ(axis->x(), axisX) << "the price axis keeps its place";
    EXPECT_DOUBLE_EQ(axis->width(), axisWidth);
    // The price-axis control still owns the axis area and still zooms price.
    renderer->view()->setViewport(1'000'000, 1'000'000 + 600'000, 100, 200);
    renderer->view()->setAutoPriceScale(true);
    QKeyEvent up(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
    QCoreApplication::sendEvent(axis, &up);
    EXPECT_FALSE(renderer->view()->autoPriceScale()) << "an axis zoom takes the price scale";
    // Resize and the width setting keep the plot at the axis.
    shell->setProperty("width", 1200);
    QCoreApplication::processEvents();
    EXPECT_DOUBLE_EQ(renderer->width(), 1200 - axis->width());
    EXPECT_DOUBLE_EQ(axis->x() + axis->width(), 1200);
    renderer->layers()->setLadderWidthPx(200);
    QCoreApplication::processEvents();
    EXPECT_EQ(renderer->layers()->ladderWidthPx(), 200);
    EXPECT_DOUBLE_EQ(renderer->width(), 1200 - axis->width());
    renderer->layers()->setLadderEnabled(false);
    QCoreApplication::processEvents();
    EXPECT_DOUBLE_EQ(renderer->width(), 1200 - axis->width());
}

// Rendered shell: bars only inside the ladder zone at the plot's right edge, on the chart's
// rows, price labels still in the axis, at DPR 1 and after a change to DPR 2; a symbol
// switch drops them.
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

// The header strip on the GPU at 1x and 2x, with each candle style: every layer icon is
// rasterised at device pixels and lands 1:1 on the frame (each opaque icon pixel equals the
// SVG rendered at that pixel size, so nothing was scaled). SENTINEL_HEADER_SHOT_DIR saves
// each frame as header-<candle style>-dpr<n>.png.
TEST(ChartHeaderGpu, LayerIconsDrawAtDevicePixelsAt1xAnd2x) {
    if (const QString why = lab::gpuUnavailableReason(); !why.isEmpty())
        GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
    lab::OffscreenQuick scene;
    QString error;
    const QSize logical(1280, 44);
    ASSERT_TRUE(scene.create(logical, &error)) << error.toStdString();
    scene.window()->setColor(QColor("#0F1114"));
    HeaderStripModel model;
    model.setModeState({true, false, true});
    model.setProfileState(true, "time");
    QQmlEngine engine;
    engine.addImportPath("qrc:/qt/qml");
    QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/header/ChartHeader.qml"));
    ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
    std::unique_ptr<QQuickItem> header(qobject_cast<QQuickItem *>(component.create()));
    ASSERT_TRUE(header);
    header->setParentItem(scene.window()->contentItem());
    header->setWidth(logical.width());
    header->setProperty("model", QVariant::fromValue<QObject *>(&model));
    const QString shots = qEnvironmentVariable("SENTINEL_HEADER_SHOT_DIR");
    const auto render = [&] {
        QImage image;
        for (int i = 0; i < 4; ++i) {
            QCoreApplication::processEvents();
            image = scene.renderFrame(&error);
        }
        return image;
    };
    for (const double dpr : {1.0, 2.0}) {
        ASSERT_TRUE(scene.setDevicePixelRatio(dpr, &error)) << error.toStdString();
        emit scene.window()->screenChanged(scene.window()->screen());
        for (const int style : {0, 1, 2}) {
            SCOPED_TRACE(::testing::Message() << "candle style " << style << " dpr " << dpr);
            model.setCandleStyle(style);
            const QImage frame = render();
            ASSERT_FALSE(frame.isNull()) << error.toStdString();
            ASSERT_EQ(frame.width(), int(logical.width() * dpr));
            if (!shots.isEmpty())
                frame.save(QDir(shots).filePath(QString("header-%1-dpr%2.png").arg(model.candlesIcon()).arg(int(dpr))));
            for (const char *name : {"headerCandles", "headerHeatmap", "headerFootprint", "headerProfiles"}) {
                SCOPED_TRACE(name);
                auto *button = model.control(name);
                ASSERT_TRUE(button);
                auto *icon = button->findChild<QQuickItem *>("layerIcon");
                ASSERT_TRUE(icon);
                const int px = int(20 * dpr);
                ASSERT_EQ(icon->property("rasterSize").toSize(), QSize(px, px)) << "rasterised at device pixels";
                const QPointF at = icon->mapToScene(QPointF(0, 0)) * dpr;
                ASSERT_EQ(at, QPointF(std::round(at.x()), std::round(at.y()))) << "on whole device pixels";
                const QImage want = HeaderSvgIcon::rasterize(icon->property("source").toString(), QSize(px, px));
                ASSERT_FALSE(want.isNull());
                int opaque = 0, off = 0;
                for (int y = 0; y < px; ++y)
                    for (int x = 0; x < px; ++x) {
                        const QRgb w = want.pixel(x, y);
                        if (qAlpha(w) != 255) continue;
                        ++opaque;
                        const QRgb g = frame.pixel(int(at.x()) + x, int(at.y()) + y);
                        const double o = icon->opacity();
                        const QColor bg("#0D0F12");
                        const auto near = [&](int got, int src, int back) {
                            return std::abs(got - int(std::lround(src * o + back * (1 - o)))) <= 2;
                        };
                        if (!near(qRed(g), qRed(w), bg.red()) || !near(qGreen(g), qGreen(w), bg.green()) ||
                            !near(qBlue(g), qBlue(w), bg.blue()))
                            ++off;
                    }
                EXPECT_GE(opaque, 3 * dpr * dpr) << "the icon has solid pixels (the line icon has few)";
                EXPECT_EQ(off, 0) << "every solid icon pixel is the SVG's own at device size (no scaling)";
            }
        }
    }
    header.reset();
    scene.renderFrame(&error);
}

// The production shell on Metal with the ladder on: $1 rows of a dark heatmap (every
// fixture cell under the colour floor, no labels), so any bar colour outside the ladder
// zone is a leak.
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
            for (int y = 0; y < image.height(); y += 2) // just inside the plot's right edge
                if (barColour(image.pixel(int(std::lround((ugr->width() - 2) * image.width() / 960.0)), y))) return true;
        }
        return false;
    }
};

TEST_F(LadderShellGpu, BarsDrawInTheZoneAtThePlotEdgeOnTheChartRows) {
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
        // The zone: the rightmost ladderWidthPx of the plot, ending at the price axis.
        const int zoneHi = int(std::lround(ugr->width() * dpr));
        const int zoneLo = int(std::lround((ugr->width() - chart::LayerVisibility::kLadderWidthPx) * dpr));
        const int height = int(std::lround(ugr->height() * dpr));
        int bars = 0, outside = 0, labelsInZone = 0, labelsInAxis = 0, firstLabelX = image.width();
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < image.width(); ++x) {
                const QRgb c = image.pixel(x, y);
                const bool inZone = x >= zoneLo && x < zoneHi;
                if (barColour(c)) (inZone ? bars : outside) += 1;
                if (labelColour(c) && inZone) ++labelsInZone;
                if (labelColour(c) && x >= zoneHi) ++labelsInAxis, firstLabelX = std::min(firstLabelX, x);
            }
        EXPECT_LT(firstLabelX, zoneHi + int(16 * dpr)) << "the price labels start at the plot's edge (no gutter)";
        EXPECT_GT(bars, 0) << "bars in the zone";
        EXPECT_EQ(outside, 0) << "no bar outside the zone's clip";
        EXPECT_EQ(labelsInZone, 0) << "the price labels do not cover the ladder";
        EXPECT_GT(labelsInAxis, 0) << "the price labels are drawn in the axis";
        // Both sides are the largest drawn size (3): full-length bars from the axis edge.
        // The bid bar of bin $100,003 spans exactly that heatmap row, both at the zone's
        // left end and its right end (the axis edge).
        const auto bid = [](QRgb c) { return barColour(c) && qRed(c) <= 24; };
        for (const int column : {zoneLo + 1, zoneHi - 1}) {
            SCOPED_TRACE(column);
            int top = -1, bottom = -1;
            for (int y = 0; y < height; ++y)
                if (bid(image.pixel(column, y))) {
                    if (top < 0) top = y;
                    bottom = y + 1;
                }
            EXPECT_EQ(top, int(std::lround(cam.yDev(100'004))));
            EXPECT_EQ(bottom, int(std::lround(cam.yDev(100'003))));
        }
        for (int y = 0; y < height; ++y) EXPECT_FALSE(barColour(image.pixel(zoneLo - 1, y))) << "y " << y;
    };
    // A whole-row view of the $1 tick at this device pixel ratio (rows on pixel edges).
    const auto wholeRows = [&] {
        const auto cam = ugr->currentFrameContext().raster;
        ASSERT_TRUE(cam.valid);
        const double rows = std::max(1.0, std::round(cam.heightDev / 16.0));
        auto *view = ugr->getViewState();
        ugr->view()->setViewport(view->getVisibleTimeStart(), view->getVisibleTimeEnd(), 100'000,
                                 100'000 + cam.heightDev / rows);
        render(4);
        ASSERT_FALSE(ugr->currentFrameContext().raster.free);
    };
    ugr->setLiveBook(book);
    ASSERT_TRUE(waitForBars()) << "the ladder never drew " << error.toStdString();
    wholeRows();
    check(1.0);
    ASSERT_TRUE(scene->setDevicePixelRatio(2.0, &error)) << error.toStdString();
    emit scene->window()->screenChanged(scene->window()->screen());
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 3000 && ugr->currentFrameContext().raster.dpr != 2.0) render(1);
    render(6);
    wholeRows();
    check(2.0);
    ugr->setActiveSymbol("ETH-USD"); // no ETH book ever arrives
    render(2);
    EXPECT_EQ(barPixels(), 0) << "no BTC rows survive the symbol switch";
}

// With the heatmap and the footprint off (candles or the market profile only) and the ladder on,
// the frame still chooses the drawn tick (the ladder bins on it): a pinch out on 15m keeps
// the strip and the rest camera follows the stored view. With the tick kept from the
// close zoom ($1 rows) the pinch drew more rows than a ladder snapshot holds and the
// strip vanished, and the rest camera could not show more than 610 one-pixel rows.
TEST_F(LadderShellGpu, NoGridLayerAtFifteenMinutesZoomedOutKeepsTheStrip) {
    heatmap::HeatmapChartSettings settings;
    settings.showLabels = false;
    settings.sensitivityMin = 1000;
    settings.sensitivityMax = 2000;
    ugr->setHeatmapChartSettings(settings, true); // Manual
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
    ugr->layers()->setHeatmapEnabled(false);
    ugr->layers()->setFootprintEnabled(false);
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
        // Time may rest on fractional columns; only the strip's price axis must settle.
        return (!rest || !cam.step().freePrice) && std::abs(cam.drawnMaxPrice - cam.drawnMinPrice - now) <= 0.02 * now &&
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
// neither the drawn tick, the vertical span nor the plot width (it used to choose the tick
// at that moment and jump the chart).
TEST_F(LadderShellGpu, WithEveryGridLayerOffAZoomOutRestsOnTheStoredSpan) {
    heatmap::HeatmapChartSettings settings;
    settings.showLabels = false;
    ugr->setHeatmapChartSettings(settings, true); // Manual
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
        return cam.valid && !ugr->zoomGliding() && cam.tick == ugr->gpuHeatmapLayer()->tickPrice() &&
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
    ugr->layers()->setHeatmapEnabled(false); // candles and the market profile only
    ugr->layers()->setFootprintEnabled(false);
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
    render(4);
    EXPECT_TRUE(until(restOnView)) << "after the ladder toggle: " << describe();
    const auto after = ugr->currentFrameContext().raster;
    EXPECT_EQ(after.widthDev, before.widthDev) << "the ladder takes no width from the plot";
    EXPECT_DOUBLE_EQ(after.tick, before.tick) << "the ladder toggle keeps the drawn tick";
    EXPECT_NEAR(after.drawnMaxPrice - after.drawnMinPrice, before.drawnMaxPrice - before.drawnMinPrice,
                0.01 * (before.drawnMaxPrice - before.drawnMinPrice))
        << "the ladder toggle keeps the vertical span";
}

// Short prices take a narrower column than the corner's buttons. The buttons keep their size and
// cover the end of the time row only, and the renderer and the shell agree on the plot's edge.
TEST_F(LadderShellGpu, ANarrowPriceColumnLeavesTheCornerButtonsTheirRoom) {
    heatmap::HeatmapChartSettings settings;
    settings.showLabels = false;
    ugr->setHeatmapChartSettings(settings, true); // Manual floor: a wide span is allowed
    const int64_t viewLo = epoch + 2 * kHourMs;
    ugr->view()->setViewport(viewLo, viewLo + 10 * minute, 60'000, 140'000);
    const auto item = [&](const char* name) { return shell->findChild<QQuickItem *>(name); };
    auto *buttons = item("axisCornerButtons"), *corner = item("axisCorner"), *axis = item("priceAxisControl");
    auto *time = item("timeAxisControl"), *timeText = item("timeAxisText");
    ASSERT_TRUE(buttons && corner && axis && time && timeText);
    const double row = buttons->implicitWidth() + 6;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 5000 && ugr->priceAxisWidthPx() >= row) render(1);
    ASSERT_LT(ugr->priceAxisWidthPx(), row);
    render(1);
    const auto place = [&](QQuickItem *it) { return it->mapRectToItem(shell.get(), {0, 0, it->width(), it->height()}); };
    const QRectF column = place(axis);
    EXPECT_EQ(column.width(), ugr->priceAxisWidthPx());
    EXPECT_DOUBLE_EQ(column.right(), shell->width());
    EXPECT_DOUBLE_EQ(ugr->x() + ugr->width(), column.left()) << "the plot takes the rest";
    EXPECT_DOUBLE_EQ(place(corner).width(), row);
    EXPECT_DOUBLE_EQ(place(buttons).left(), place(corner).left() + 3);
    EXPECT_DOUBLE_EQ(place(buttons).right(), shell->width() - 3);
    EXPECT_DOUBLE_EQ(place(time).right(), place(corner).left()) << "the time axis ends at the corner";
    EXPECT_DOUBLE_EQ(timeText->width(), ugr->width()) << "its text keeps the plot's mapping";
    EXPECT_DOUBLE_EQ(timeText->property("gutterWidth").toDouble(), row - column.width());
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
    std::unique_ptr<UnifiedGridRenderer> chart = std::make_unique<UnifiedGridRenderer>(); // attached: the strip is live
    std::unique_ptr<StripView> strip = std::make_unique<StripView>(2400);
    HeaderStripModel *header = &strip->model;
    void SetUp() override {
        model->selectSymbol("BTC-USD");
        controls->setHeader(header);
        chart->setActiveSymbol("BTC-USD");
        controls->setRenderer(chart.get());
        settleViews();
    }
    void TearDown() override {
        controls.reset(); // before the header it holds
        strip.reset();
    }
    // The Heatmap menu's liquidity slider, the menu open under its chevron.
    LiquidityRangeSlider *openSlider() {
        strip->click("headerHeatmapMenu");
        EXPECT_TRUE(QTest::qWaitFor([&] { return header->heatmapMenu()->isVisible(); }, kHangMs));
        return header->heatmapMenu()->findChild<LiquidityRangeSlider *>("liquidityRangeSlider");
    }
    // The slider's point (its own coordinates) of a 0..1 track position.
    static QPoint sliderPoint(LiquidityRangeSlider *slider, double position) {
        return QPoint(int(std::lround(slider->xOf(position))), slider->height() / 2);
    }
    static void moveTo(LiquidityRangeSlider *slider, QPoint at) {
        QMouseEvent move(QEvent::MouseMove, QPointF(at), slider->mapToGlobal(QPointF(at)), Qt::NoButton, Qt::LeftButton, {});
        QApplication::sendEvent(slider, &move);
    }
};

// Order flow has two separate parts: which panes are on, and how the footer looks. Choosing a
// style never opens a pane.
TEST_F(ChartControls, OrderFlowActionsShareVisibilityAndPersistPanePreferences) {
    auto *menu = header->controlsMenu();
    emit menu->aboutToShow();
    auto *flow = header->chartMenu()->findChild<QMenu *>("chartMenuOrderFlow");
    ASSERT_TRUE(flow);
    EXPECT_EQ(menu->actions().count(flow->menuAction()), 1);
    auto *footer = menuAction(menu, "chartMenuFlowFooter");
    auto *cvd = menuAction(menu, "chartMenuCvd");
    auto *rsi = menuAction(menu, "chartMenuRsi");
    auto *cells = menuAction(menu, "chartMenuFlowCells");
    auto *adaptive = menuAction(menu, "chartMenuFlowAdaptive");
    ASSERT_TRUE(footer && cvd && rsi && cells && adaptive);
    EXPECT_EQ(menuEntries(flow), (QStringList{"Panes", "Flow footer", "CVD", "RSI 14", "|", "Footer style", "Colored cells",
                                              "Adaptive text", "|", "Order flow settings…"}));
    EXPECT_EQ(headerMenuValue(flow->menuAction()), "Off");
    EXPECT_FALSE(footer->actionGroup() || cvd->actionGroup() || rsi->actionGroup()) << "panes are independent switches";
    ASSERT_TRUE(cells->actionGroup() && cells->actionGroup() == adaptive->actionGroup()) << "one style of two";
    for (auto *entry : {footer, cvd, rsi, cells, adaptive}) EXPECT_TRUE(entry->isCheckable());
    EXPECT_TRUE(cells->isChecked());
    for (auto *entry : {footer, cvd, rsi, adaptive}) EXPECT_FALSE(entry->isChecked());

    auto *layers = chart->layers();
    adaptive->trigger();
    EXPECT_EQ(layers->footerMode(), "adaptive");
    EXPECT_FALSE(layers->flowFooter()) << "a style does not open the footer";
    EXPECT_FALSE(t.reload().flowFooter);
    emit menu->aboutToShow();
    EXPECT_EQ(headerMenuValue(menuAction(menu, "chartMenuFlowStyle")), "Footer off") << "why the choice shows nothing yet";
    cells->trigger();
    EXPECT_EQ(layers->footerMode(), "exact");
    rsi->trigger();
    EXPECT_EQ(layers->rsiStripPx(), 120);
    layers->setRsiStripPx(104);
    rsi->trigger();
    EXPECT_EQ(layers->rsiStripPx(), 0);
    rsi->trigger();
    EXPECT_EQ(layers->rsiStripPx(), 104);
    EXPECT_EQ(heatmap::settingsJson(t.reload())["rsiStripPx"], 104);

    footer->trigger();
    cvd->trigger();
    controls->syncNow();
    emit menu->aboutToShow();
    EXPECT_EQ(headerMenuValue(flow->menuAction()), "Footer, CVD, RSI") << "the parent row names the panes that are on";
    EXPECT_TRUE(headerMenuValue(menuAction(menu, "chartMenuFlowStyle")).isEmpty());
    EXPECT_TRUE(t.reload().flowFooter);
    EXPECT_EQ(t.reload().cvdStripPx, 130);
    const auto enabled = t.settings.allKeys();
    adaptive->trigger();
    EXPECT_EQ(layers->footerMode(), "adaptive");
    EXPECT_EQ(heatmap::settingsJson(t.reload())["footerMode"], "adaptive");
    EXPECT_EQ(t.settings.allKeys(), enabled);
    ASSERT_TRUE(model->apply({{"cvdStripPx", 143}, {"flowFooter", false}}).isEmpty());
    controls->syncNow();
    emit menu->aboutToShow();
    EXPECT_FALSE(footer->isChecked());
    EXPECT_TRUE(cvd->isChecked());
    EXPECT_TRUE(adaptive->isChecked());
    EXPECT_FALSE(cells->isChecked());
    cvd->trigger();
    EXPECT_EQ(t.reload().cvdStripPx, 0);
    cvd->trigger();
    EXPECT_EQ(t.reload().cvdStripPx, 143);
    cells->trigger();
    controls->syncNow();
    EXPECT_FALSE(t.reload().flowFooter) << "still hidden: only its switch shows the footer";
    EXPECT_EQ(layers->footerMode(), "exact");
    footer->trigger();
    EXPECT_TRUE(t.reload().flowFooter);

    // The chart switch can happen with a menu open. A stale item cannot change the saved preference.
    layers->setCandlesOnly(true);
    emit menu->aboutToShow();
    EXPECT_FALSE(flow->menuAction()->isVisible());
    footer->trigger();
    EXPECT_TRUE(t.reload().flowFooter);
    EXPECT_FALSE(layers->flowFooter());
    EXPECT_EQ(layers->rsiStripPx(), 0);
    layers->setCandlesOnly(false);
    header->setSymbolText("TICK:BTC-USD");
    emit menu->aboutToShow();
    EXPECT_FALSE(flow->menuAction()->isVisible());
    header->setSymbolText("BTC-USD");
    header->setChartAttached(false);
    emit menu->aboutToShow();
    EXPECT_FALSE(flow->menuAction()->isVisible());
    header->setChartAttached(true);
    controls->setMenuHooks({});
    emit menu->aboutToShow();
    flow = header->chartMenu()->findChild<QMenu *>("chartMenuOrderFlow");
    ASSERT_TRUE(flow);
    EXPECT_TRUE(flow->menuAction()->isVisible());
    EXPECT_EQ(menu->actions().count(flow->menuAction()), 1);
    EXPECT_TRUE(menuAction(menu, "chartMenuFlowFooter")->isChecked());
    EXPECT_TRUE(menuAction(menu, "chartMenuRsi")->isChecked());
    EXPECT_EQ(layers->rsiStripPx(), 104);
    EXPECT_EQ(layers->cvdStripPx(), 143);
    UnifiedGridRenderer fresh;
    controls->setRenderer(&fresh);
    EXPECT_EQ(fresh.layers()->cvdStripPx(), 143);
    EXPECT_TRUE(fresh.layers()->flowFooter());
    EXPECT_EQ(fresh.layers()->rsiStripPx(), 104);
    EXPECT_EQ(fresh.layers()->footerMode(), "exact");
    controls->setRenderer(nullptr);
}

TEST_F(ChartControls, TheHeaderPauseCueFollowsDensityAndHeatmapVisibility) {
    // Give the chart a valid time window so the startup timer won't replace the layer's wide view.
    chart->view()->setViewport(1'000'000, 1'010'000, 100, 110);
    auto *layer = chart->gpuHeatmapLayer();
    ASSERT_TRUE(layer);
    layer->setTimeframeMs(60'000);
    layer->setSurface(640, 320, 1);
    const heatmap::gpu::ViewWindow narrow{0, 10 * 60'000, 100, 110};
    auto wide = narrow;
    wide.timeHiMs = 8192 * 60'000.0;
    layer->setView(wide, true);
    ASSERT_TRUE(layer->densitySuspended());
    const QString cue = QStringLiteral("Heatmap paused at this zoom. Zoom in to resume.");
    ASSERT_TRUE(QTest::qWaitFor([&] { return header->tickWarning() == cue; }, kHangMs));
    chart->layers()->setHeatmapEnabled(false);
    ASSERT_TRUE(QTest::qWaitFor([&] { return header->tickWarning().isEmpty(); }, kHangMs));
    ASSERT_TRUE(layer->densitySuspended());
    chart->layers()->setHeatmapEnabled(true);
    ASSERT_TRUE(QTest::qWaitFor([&] { return header->tickWarning() == cue; }, kHangMs));
    layer->setView(narrow, true);
    ASSERT_FALSE(layer->densitySuspended());
    EXPECT_TRUE(QTest::qWaitFor([&] { return header->tickWarning().isEmpty(); }, kHangMs));
}

TEST(ChartHealth, DensityPauseDoesNotClaimPartialHistory) {
    auto &configStore = GuiConfigStore::instance();
    const auto previousConfig = configStore.clientConfig();
    auto restoreConfig = qScopeGuard([&] { configStore.setClientConfig(previousConfig); });
    auto config = previousConfig;
    config.server.host = "127.0.0.1";
    config.server.port = "1";
    config.gui.apiPort = 0;
    configStore.setClientConfig(config);
    MainWindowGPU window;
    auto *dock = window.findChild<ChartDock *>();
    ASSERT_TRUE(dock && dock->qquickView() && dock->qquickView()->rootObject());
    auto *root = dock->qquickView()->rootObject();
    auto *renderer = root->findChild<UnifiedGridRenderer *>();
    auto *source = dynamic_cast<RemoteGridDataSource *>(ServiceLocator::dataSource());
    ASSERT_TRUE(renderer && source);
    auto *layer = renderer->gpuHeatmapLayer();
    ASSERT_TRUE(layer && layer->controller());
    auto *health = source->marketHealth();
    health->setActiveSymbol("BTC-USD");

    constexpr int64_t tf = 60'000, t0 = 1'800'000'000'000;
    layer->setSymbol("BTC-USD");
    layer->setTimeframeMs(tf);
    // Lay the chart out as its dock would. The first tick narrows the price column, and that
    // resize hands the layer the chart's own size.
    root->setSize({800, 480});
    ASSERT_GE(renderer->width(), 480);
    ASSERT_GE(renderer->height(), 240);
    layer->setSurface(renderer->width(), renderer->height(), 1);
    auto settings = layer->settings();
    settings.manualTick = 100;
    layer->setSettings(settings, true);
    heatmap::SparseColumns columns{"BTC-USD", "health", tf, t0, t0 + 2 * tf, {}, {}};
    columns.scannedRanges = {{t0, t0 + 2 * tf}};
    for (int64_t t = t0; t < t0 + 2 * tf; t += tf) {
        heatmap::NativeColumn native;
        native.grid = {1, 100, 100};
        native.observedMs = uint64_t(tf);
        native.coverage[0] = {{99'000, 101'000 - 1, uint64_t(tf)}};
        native.coverage[1] = native.coverage[0];
        columns.columns.push_back({t, uint64_t(tf), 0, {native}});
    }
    auto history = std::make_shared<heatmap::SpanSet>();
    history->symbol = "BTC-USD";
    history->tfMs = tf;
    history->priceScale = 100;
    history->priceScaleKnown = true;
    history->resolution = heatmap::summarizeResolution(columns, "health", tf, t0, t0 + 2 * tf);
    const heatmap::gpu::ViewWindow narrow{double(t0), double(t0 + 3 * tf), 99'500, 100'500};
    layer->chooseTickForTest(history, std::make_shared<heatmap::ResolutionSummary>(history->resolution), narrow);
    ASSERT_FALSE(layer->densitySuspended());
    ASSERT_TRUE(layer->resolutionIndicator().contains("rows are too thin"));
    health->refreshChartState();
    EXPECT_EQ(health->snapshot().partial, true);

    auto wide = narrow;
    wide.timeHiMs = wide.timeLoMs + 8192 * tf;
    layer->setView(wide, true);
    ASSERT_TRUE(layer->densitySuspended());
    ASSERT_EQ(layer->resolutionIndicator(), QStringLiteral("Heatmap paused at this zoom. Zoom in to resume."));
    health->refreshChartState();
    EXPECT_FALSE(health->snapshot().partial.value_or(false));
    EXPECT_FALSE(health->snapshot().reason.contains("Heatmap paused"));
}

// A drag on the strip's range slider applies process-only while it moves and persists on
// release; the model drives the handles otherwise.
// The header's resolution notice follows the chooser's decision even when the tick does
// not change: Manual $1 drawing $5 over $1,000 on 400 px; a live column holding only a
// narrow $1 band arrives, the tick stays $5, and the header adds that $1 data veils.
TEST_F(ChartControls, TheHeaderNoticeRefreshesWhenOnlyTheVeilChanges) {
    constexpr int64_t tf = 60'000, t0 = 1'800'000'000'000, t1 = t0 + 3 * tf;
    auto columns = [](int64_t lo, int64_t end, int64_t from, int64_t to) {
        heatmap::SparseColumns out{"BTC-USD", "test", tf, from, to, {}, {}};
        out.scannedRanges = {{from, to}};
        for (int64_t t = from; t < to; t += tf) {
            heatmap::NativeColumn n;
            n.grid = {1, 100, 100};
            n.observedMs = uint64_t(tf);
            n.coverage[0] = {{lo / 100, end / 100 - 1, uint64_t(tf)}};
            n.coverage[1] = n.coverage[0];
            out.columns.push_back({t, uint64_t(tf), 0, {n}});
        }
        return out;
    };
    auto *layer = chart->gpuHeatmapLayer();
    ASSERT_TRUE(layer);
    layer->setSymbol("BTC-USD");
    layer->setTimeframeMs(tf);
    layer->setSurface(1500, 400, 1);
    auto settings = layer->settings();

    settings.manualTick = 100;
    layer->setSettings(settings, true);
    auto history = std::make_shared<heatmap::SpanSet>();
    history->symbol = "BTC-USD";
    history->tfMs = tf;
    history->priceScale = 100;
    history->priceScaleKnown = true;
    history->resolution = heatmap::summarizeResolution(columns(9'900'000, 10'100'000, t0, t1 - tf), "h", tf, t0, t1 - tf);
    const heatmap::gpu::ViewWindow view{double(t0), double(t1), 99'500, 100'500};
    auto waitFor = [&](const char *text, bool present) {
        for (int i = 0; i < 100 && header->tickWarning().contains(text) != present; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(5);
        }
        return header->tickWarning().contains(text) == present;
    };
    layer->chooseTickForTest(history, std::make_shared<heatmap::ResolutionSummary>(history->resolution), view);
    ASSERT_EQ(layer->tickUnits(), 500);
    ASSERT_TRUE(waitFor("rows are too thin", true)) << header->tickWarning().toStdString();
    EXPECT_FALSE(header->tickWarning().contains("veiled at"));
    auto merged = std::make_shared<heatmap::ResolutionSummary>(history->resolution);
    heatmap::mergeResolution(*merged, heatmap::summarizeResolution(columns(9'999'600, 10'000'400, t1 - tf, t1), "l",
                                                                   tf, t1 - tf, t1));
    layer->chooseTickForTest(history, merged, view);
    EXPECT_EQ(layer->tickUnits(), 500) << "the tick stays";
    EXPECT_TRUE(waitFor("veiled at", true)) << header->tickWarning().toStdString();
}

// A drag on the Heatmap menu's range slider applies process-only while it moves and
// persists on release, through the strip slider's calls; the model drives the handles
// otherwise, and the menu stays open (a QWidgetAction row takes the drag).
TEST_F(ChartControls, RangeSliderDragAppliesLiveAndPersistsOnRelease) {
    auto *slider = openSlider();
    ASSERT_TRUE(slider);
    const double before = model->settings().sensitivityMin;
    const QPoint low = sliderPoint(slider, header->liqLow());
    QTest::mousePress(slider, Qt::LeftButton, {}, low);
    ASSERT_TRUE(header->liquidityRange().dragging()) << "the strip's press";
    moveTo(slider, low + QPoint(15, 0));
    moveTo(slider, low + QPoint(30, 0));
    EXPECT_GT(model->settings().sensitivityMin, before) << "applied while dragging";
    EXPECT_FALSE(t.reloadSensitivity("BTC-USD")) << "not persisted while dragging";
    QTest::mouseRelease(slider, Qt::LeftButton, {}, low + QPoint(30, 0));
    EXPECT_FALSE(header->liquidityRange().dragging());
    EXPECT_TRUE(header->heatmapMenu()->isVisible()) << "the menu stays open for another edit";
    const double after = model->settings().sensitivityMin;
    EXPECT_GT(after, before);
    ASSERT_TRUE(t.reloadSensitivity("BTC-USD"));
    EXPECT_EQ(t.reloadSensitivity("BTC-USD")->min, after) << "persisted on release";
    EXPECT_FALSE(t.settings.contains("heatmap/main/sensitivityMin"));
    EXPECT_FALSE(t.settings.contains("heatmap/main/sensitivityMax"));
    EXPECT_LT(model->settings().sensitivityMin, model->settings().sensitivityMax);
    // The model (API, dialog) moves the handles and the value text.
    ASSERT_TRUE(model->apply({{"sensitivityMin", 0.2}, {"sensitivityMax", 20.0}}).isEmpty());
    EXPECT_DOUBLE_EQ(header->liquidityRange().low(), 0.2);
    EXPECT_DOUBLE_EQ(header->liquidityRange().high(), 20.0);
    EXPECT_TRUE(header->liqText().contains(QStringLiteral("0.2 – 20")));
    EXPECT_EQ(header->heatmapMenu()->findChild<QLabel *>("heatmapMenuRangeText")->text(), header->liqText());
    closeMenus();
}

// A drag the menu closes under (the slider hides) commits the value shown so far as the final,
// persisted edit and ends the drag: later chart syncs and keys reach the range again.
TEST_F(ChartControls, ACancelledRangeDragCommitsWhatItShowsAndEndsTheDrag) {
    auto *slider = openSlider();
    ASSERT_TRUE(slider);
    QSignalSpy edits(header, &HeaderStripModel::liquidityRangeEdited);
    const QPoint low = sliderPoint(slider, header->liqLow());
    QTest::mousePress(slider, Qt::LeftButton, {}, low);
    moveTo(slider, low + QPoint(15, 0));
    moveTo(slider, low + QPoint(30, 0));
    ASSERT_TRUE(header->liquidityRange().dragging());
    const double shown = header->liquidityRange().low();
    EXPECT_FALSE(t.reloadSensitivity("BTC-USD")) << "not persisted while dragging";
    header->heatmapMenu()->hide();
    EXPECT_FALSE(header->liquidityRange().dragging()) << "the cancelled drag ended";
    ASSERT_FALSE(edits.isEmpty());
    EXPECT_TRUE(edits.last()[2].toBool()) << "committed as final";
    EXPECT_DOUBLE_EQ(edits.last()[0].toDouble(), shown);
    ASSERT_TRUE(t.reloadSensitivity("BTC-USD"));
    EXPECT_DOUBLE_EQ(t.reloadSensitivity("BTC-USD")->min, shown) << "persisted";
    // The range follows the chart again, and a key edit goes through.
    header->setLiquidityRange(0.01, 100, 0.2, 20);
    EXPECT_DOUBLE_EQ(header->liquidityRange().low(), 0.2);
    const int before = edits.size();
    header->liquidityStep(0, 1, false);
    EXPECT_EQ(edits.size(), before + 1);
}

// The chart detaching mid-drag (owner decision): the drag is ignored, the range snaps back to
// its value at the press, nothing is committed or persisted, the slider is blocked, a late
// release does nothing, and a sync after reattaching is accepted.
TEST_F(ChartControls, ADetachMidDragRestoresTheRangeAndPersistsNothing) {
    ASSERT_TRUE(model->apply({{"sensitivityMin", 0.1}, {"sensitivityMax", 10.0}}).isEmpty());
    auto *slider = openSlider();
    ASSERT_TRUE(slider);
    QSignalSpy ranges(header, &HeaderStripModel::liquidityRangeEdited);
    const double startLow = header->liquidityRange().low(), startHigh = header->liquidityRange().high();
    const auto stored = t.reloadSensitivity("BTC-USD");
    ASSERT_TRUE(stored);
    const QPoint from = sliderPoint(slider, header->liqLow());
    QTest::mousePress(slider, Qt::LeftButton, {}, from);
    moveTo(slider, from + QPoint(20, 0));
    ASSERT_TRUE(header->liquidityRange().dragging());
    ASSERT_NE(header->liquidityRange().low(), startLow);
    const int beforeDetach = ranges.size();
    controls->setRenderer(nullptr);
    EXPECT_FALSE(header->liquidityRange().dragging());
    EXPECT_FALSE(slider->dragging());
    EXPECT_FALSE(slider->isEnabled()) << "blocked while detached";
    EXPECT_DOUBLE_EQ(header->liquidityRange().low(), startLow);
    EXPECT_DOUBLE_EQ(header->liquidityRange().high(), startHigh);
    EXPECT_DOUBLE_EQ(model->settings().sensitivityMin, startLow) << "the chart's range is back too";
    for (int i = beforeDetach; i < ranges.size(); ++i) EXPECT_FALSE(ranges[i][2].toBool()) << "no final edit";
    EXPECT_DOUBLE_EQ(t.reloadSensitivity("BTC-USD")->min, stored->min) << "nothing persisted";
    const int afterDetach = ranges.size();
    QTest::mouseRelease(slider, Qt::LeftButton, {}, from + QPoint(20, 0));
    EXPECT_EQ(ranges.size(), afterDetach) << "the late release is ignored";
    controls->setRenderer(chart.get());
    header->setLiquidityRange(0.01, 100, 0.25, 25);
    EXPECT_DOUBLE_EQ(header->liquidityRange().low(), 0.25) << "a chart sync is accepted after reattaching";
    closeMenus();
}

TEST_F(ChartControls, RangeSliderKeepsLowBelowHigh) {
    header->setLiquidityRange(0.01, 100, 0.05, 50);
    header->liquidityPress(0, header->liqLow());
    header->liquidityRelease(1.0);
    EXPECT_LT(model->settings().sensitivityMin, model->settings().sensitivityMax);
    EXPECT_GE(model->settings().sensitivityMax / model->settings().sensitivityMin, LiquidityRangeScale::kMinRatio * 0.999);
    ASSERT_TRUE(model->apply({{"sensitivityMin", 1e-6}, {"sensitivityMax", 1e6}}).isEmpty());
    EXPECT_LE(header->liquidityRange().endLo(), 1e-6);
    EXPECT_GE(header->liquidityRange().endHi(), 1e6);
}

// A drag belongs to the symbol it started on: switching the chart's symbol mid-drag ends the drag
// unchanged (the old symbol's range at the press, process-only); the release, or the menu
// closing, that follows saves nothing, and the dragged values never land on the new symbol.
TEST_F(ChartControls, ASymbolSwitchMidDragSavesNothingUnderTheNewSymbol) {
    for (const bool closeMenu : {false, true}) {
        SCOPED_TRACE(closeMenu ? "the menu closes" : "the pointer releases");
        chart->setActiveSymbol("BTC-USD");
        settleViews();
        ASSERT_EQ(model->activeSymbol(), "BTC-USD");
        ASSERT_TRUE(model->apply({{"sensitivityMin", 0.1}, {"sensitivityMax", 10.0}}).isEmpty());
        const auto btc = t.reloadSensitivity("BTC-USD");
        ASSERT_TRUE(btc);
        auto *slider = openSlider();
        ASSERT_TRUE(slider);
        QSignalSpy edits(header, &HeaderStripModel::liquidityRangeEdited);
        const QPoint from = sliderPoint(slider, header->liqLow());
        QTest::mousePress(slider, Qt::LeftButton, {}, from);
        moveTo(slider, from + QPoint(25, 0));
        ASSERT_TRUE(header->liquidityRange().dragging());
        const double dragged = header->liquidityRange().low();
        ASSERT_NE(dragged, btc->min);
        chart->setActiveSymbol("ETH-USD");
        ASSERT_EQ(model->activeSymbol(), "ETH-USD");
        EXPECT_FALSE(header->liquidityRange().dragging()) << "the switch ends the drag";
        EXPECT_FALSE(slider->dragging()) << "the slider dropped its press";
        if (closeMenu) header->heatmapMenu()->hide();
        else QTest::mouseRelease(slider, Qt::LeftButton, {}, from + QPoint(25, 0));
        QCoreApplication::processEvents();
        for (const auto &edit : edits) EXPECT_FALSE(edit[2].toBool()) << "no final edit";
        const auto eth = t.reloadSensitivity("ETH-USD");
        EXPECT_TRUE(!eth || eth->min != dragged) << "BTC's drag is not saved under ETH";
        EXPECT_NE(model->settings().sensitivityMin, dragged) << "nor applied to ETH";
        EXPECT_DOUBLE_EQ(t.reloadSensitivity("BTC-USD")->min, btc->min) << "BTC keeps its saved range";
        closeMenus();
    }
}

// The Heatmap menu's slider: Home/End pick a handle, Left/Right step it in base-asset values
// and persist each step; the value text and tooltips name the base asset.
TEST_F(ChartControls, RangeSliderKeyboardEditsBaseAssetValuesAndPersists) {
    header->setBaseAssetSymbol("ETH-USD");
    EXPECT_TRUE(header->liqToolTip().contains("ETH per cell"));
    EXPECT_TRUE(header->liqText().endsWith(" ETH"));
    auto *slider = openSlider();
    ASSERT_TRUE(slider);
    EXPECT_TRUE(slider->toolTip().contains("ETH per cell"));
    EXPECT_TRUE(header->heatmapMenu()->findChild<QLabel *>("heatmapMenuRangeText")->text().endsWith(" ETH"));
    QSignalSpy edits(header, &HeaderStripModel::liquidityRangeEdited);
    const double before = header->liquidityRange().low();
    header->heatmapMenu()->setActiveAction(menuAction(header->heatmapMenu(), "heatmapMenuLiquidityRange"));
    slider->setFocus();
    QTest::keyClick(slider, Qt::Key_Home);
    QTest::keyClick(slider, Qt::Key_Right);
    ASSERT_EQ(edits.size(), 1);
    EXPECT_GT(header->liquidityRange().low(), before);
    EXPECT_TRUE(edits.at(0).at(2).toBool());
    ASSERT_TRUE(t.reloadSensitivity("BTC-USD"));
    EXPECT_EQ(t.reloadSensitivity("BTC-USD")->min, header->liquidityRange().low());
    const double highBefore = header->liquidityRange().high();
    QTest::keyClick(slider, Qt::Key_End);
    QTest::keyClick(slider, Qt::Key_Left);
    EXPECT_LT(header->liquidityRange().high(), highBefore);
    EXPECT_GE(header->liquidityRange().high() / header->liquidityRange().low(), LiquidityRangeScale::kMinRatio);
    closeMenus();
}

TEST_F(ChartControls, RangeSliderKeepsItsDragDomainWhileDataChanges) {
    header->setLiquidityRange(0.01, 100, 0.05, 50);
    const double lo = header->liquidityRange().endLo(), hi = header->liquidityRange().endHi();
    header->liquidityPress(0, header->liqLow());
    header->setLiquidityRange(1e-6, 1e6, 0.05, 50);
    EXPECT_DOUBLE_EQ(header->liquidityRange().endLo(), lo);
    EXPECT_DOUBLE_EQ(header->liquidityRange().endHi(), hi);
    header->liquidityRelease(header->liqLow() + 0.05);
    header->setLiquidityRange(1e-6, 1e6, model->settings().sensitivityMin, model->settings().sensitivityMax);
    EXPECT_LE(header->liquidityRange().endLo(), 1e-6);
    EXPECT_GE(header->liquidityRange().endHi(), 1e6);
}

TEST_F(ChartControls, ExplicitProfileSessionSuggestsOneServedChartIntervalOnlyOnce) {
    QSignalSpy selected(header, &HeaderStripModel::timeframeSelected);
    header->toggleLayer("profiles", true);
    controls->syncNow();
    auto *menu = header->controlsMenu()->findChild<QMenu *>("controlsProfileSession");
    ASSERT_TRUE(menu);
    menu->actions()[1]->trigger(); // Week
    EXPECT_EQ(header->timeframeMs(), 14400000);
    EXPECT_EQ(selected.size(), 1);
    header->selectTimeframe(300000);
    controls->syncNow();
    EXPECT_EQ(header->timeframeMs(), 300000);
    EXPECT_EQ(selected.size(), 2);
    ASSERT_TRUE(model->apply({{"profileSession", "day"}}).isEmpty());
    EXPECT_EQ(header->timeframeMs(), 300000) << "settings changes preserve manual intervals";
    menu->actions()[0]->trigger(); // Day
    EXPECT_EQ(header->timeframeMs(), 900000);
    EXPECT_EQ(selected.size(), 3);
    menu->actions()[2]->trigger(); // Month
    menu->actions()[3]->trigger(); // Sessions
    header->setAvailableTimeframes({900000});
    menu->actions()[1]->trigger(); // Week without 4h
    EXPECT_EQ(header->timeframeMs(), 900000);
    EXPECT_EQ(model->settings().profileSquares, "15m");
    EXPECT_EQ(model->settings().profileSession, "week");
    EXPECT_EQ(selected.size(), 3);
}

// The header's MP Squares and Session reach the chart through the saved chart settings:
// 30-minute squares fold the cached 15-minute periods (the feed's sessions stay), a week
// session is a new calendar selection, and both survive a restart.
TEST_F(ChartControls, ProfileSquaresAndSessionReachTheChartAndPersist) {
    auto &profiles = chart->candles()->profiles;
    EXPECT_EQ(profiles.periodMinutes(), 15) << "fresh profile: 15-minute squares";
    EXPECT_EQ(profiles.session(), "day") << "fresh profile: day sessions";
    EXPECT_FALSE(chart->layers()->profilesEnabled()) << "fresh profile: MP is off";
    header->toggleLayer("profiles", true);
    settleViews();
    emit header->controlsMenu()->aboutToShow();
    header->controlsMenu()->findChild<QMenu *>("controlsProfileSquares")->actions()[1]->trigger(); // 30 min
    EXPECT_EQ(model->settings().profileSquares, "30m");
    EXPECT_EQ(profiles.periodMinutes(), 30);
    EXPECT_EQ(chart->agentPort().profileLook()["profileSquares"].toString(), "30m");
    header->controlsMenu()->findChild<QMenu *>("controlsProfileSession")->actions()[1]->trigger(); // Week
    EXPECT_EQ(model->settings().profileSession, "week");
    EXPECT_EQ(profiles.session(), "week");
    EXPECT_EQ(profiles.unit(), SessionCalendar::Unit::Week);
    controls->syncNow();
    EXPECT_EQ(header->profileSquares(), "30m");
    EXPECT_EQ(header->profileSessionText(), "Week");

    const auto saved = t.reload();
    EXPECT_EQ(saved.profileSquares, "30m");
    EXPECT_EQ(saved.profileSession, "week");
    // A restart: a new model on the same store and a new chart get the saved choices.
    controls.reset();
    model = std::make_unique<HeatmapSettingsModel>(t.store, "main", t.config);
    controls = std::make_unique<HeatmapChartControls>(model.get());
    UnifiedGridRenderer restarted;
    controls->setHeader(header);
    controls->setRenderer(&restarted);
    EXPECT_EQ(restarted.candles()->profiles.periodMinutes(), 30);
    EXPECT_EQ(restarted.candles()->profiles.session(), "week");
    EXPECT_EQ(header->profileSquares(), "30m");
    controls->setRenderer(nullptr);
}

// Naked levels are a saved chart setting: off on a fresh profile, chosen in the header menu,
// they reach the chart, the Agent API and the header, and survive a restart.
TEST_F(ChartControls, NakedLevelsReachTheChartAndApiAndPersist) {
    auto &profiles = chart->candles()->profiles;
    EXPECT_EQ(profiles.naked(), "off") << "fresh profile: no naked levels";
    EXPECT_EQ(chart->agentPort().profileLook()["profileNaked"].toString(), "off");
    header->toggleLayer("profiles", true);
    settleViews();
    emit header->controlsMenu()->aboutToShow();
    auto *menu = header->controlsMenu()->findChild<QMenu *>("controlsProfileNaked");
    ASSERT_TRUE(menu);
    menu->actions()[1]->trigger(); // POC
    EXPECT_EQ(model->settings().profileNaked, "poc");
    EXPECT_EQ(profiles.naked(), "poc");
    EXPECT_EQ(chart->agentPort().profileLook()["profileNaked"].toString(), "poc");
    controls->syncNow();
    EXPECT_EQ(header->profileNakedText(), "nPOC");
    EXPECT_EQ(t.reload().profileNaked, "poc");
    controls.reset();
    model = std::make_unique<HeatmapSettingsModel>(t.store, "main", t.config);
    controls = std::make_unique<HeatmapChartControls>(model.get());
    UnifiedGridRenderer restarted;
    controls->setHeader(header);
    controls->setRenderer(&restarted);
    EXPECT_EQ(restarted.candles()->profiles.naked(), "poc");
    EXPECT_EQ(header->profileNakedText(), "nPOC");
    controls->setRenderer(nullptr);
}

// "Sessions" (Asia, London, New York back to back) is a fourth Session choice: it reaches the
// profile feed, the CVD Session reset, the Agent API and the header, and survives a restart.
TEST_F(ChartControls, SessionsSplitReachesTheChartCvdAndApiAndPersists) {
    auto &profiles = chart->candles()->profiles;
    header->toggleLayer("profiles", true);
    settleViews();
    emit header->controlsMenu()->aboutToShow();
    auto *menu = header->controlsMenu()->findChild<QMenu *>("controlsProfileSession");
    ASSERT_TRUE(menu);
    ASSERT_EQ(menu->actions().size(), 4);
    EXPECT_EQ(menu->actions()[3]->text(), "Sessions");
    menu->actions()[3]->trigger();
    EXPECT_EQ(model->settings().profileSession, "sessions");
    EXPECT_EQ(profiles.session(), "sessions");
    EXPECT_EQ(profiles.unit(), SessionCalendar::Unit::Sessions);
    EXPECT_EQ(chart->agentPort().profileLook()["profileSession"].toString(), "sessions");
    controls->syncNow();
    EXPECT_EQ(header->profileSessionText(), "Sessions");
    emit header->controlsMenu()->aboutToShow();
    EXPECT_TRUE(menu->actions()[3]->isChecked());
    // The CVD Session reset starts at the containing trading session, whatever the chart zone.
    ASSERT_TRUE(model->apply({{"cvdReset", "session"}, {"flowFooter", true}}).isEmpty());
    controls->syncNow();
    const auto at = QDateTime(QDate(2026, 3, 10), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch();
    const auto londonOpen = QDateTime(QDate(2026, 3, 10), QTime(8, 0), QTimeZone::UTC).toMSecsSinceEpoch();
    EXPECT_EQ(chart->agentPort().cvdHistoryAnchor(at, 60000), londonOpen);

    EXPECT_EQ(t.reload().profileSession, "sessions");
    controls.reset();
    model = std::make_unique<HeatmapSettingsModel>(t.store, "main", t.config);
    controls = std::make_unique<HeatmapChartControls>(model.get());
    UnifiedGridRenderer restarted;
    controls->setHeader(header);
    controls->setRenderer(&restarted);
    EXPECT_EQ(restarted.candles()->profiles.session(), "sessions");
    EXPECT_EQ(restarted.candles()->profiles.unit(), SessionCalendar::Unit::Sessions);
    EXPECT_EQ(header->profileSessionText(), "Sessions");
    controls->setRenderer(nullptr);
}

TEST(ChartHeader, DepthScaleUsesDrawnTickAndActualCellUnitsWithoutMovingSavedHandles) {
    HeaderStripModel header;
    header.setBaseAssetSymbol("ETH-USD");
    header.setLiquidityRange(0.01, 100, 0.05, 25);
    chartheader::TickSelectorState tick;
    tick.drawnUnits = 500;
    tick.manualUnits = 200;
    header.setTickSelectorState(tick);
    HeaderStripModel::DepthScale display;
    display.factor = 2;
    display.fitted = true;
    display.bid = QColor("#5AD5EF");
    display.ask = QColor("#FFAE78");
    header.setDepthScale(display);
    EXPECT_EQ(header.liquidityStatus(), "0.1–50 ETH · Auto fit · Log · Drawn $5/row");
    EXPECT_EQ(header.tickButtonText(), "$2");
    EXPECT_EQ(header.liqText(), "0.05 – 25 ETH");
    EXPECT_EQ(header.bidTint(), display.bid);
    EXPECT_EQ(header.askTint(), display.ask);
    display.manual = true;
    header.setDepthScale(display);
    EXPECT_TRUE(header.liquidityStatus().contains("Fixed"));
    display.notice = "Zoom in to see liquidity";
    header.setDepthScale(display);
    EXPECT_EQ(header.liquidityStatus(), display.notice);
    EXPECT_FALSE(header.showDepthScale());
}

TEST(FootprintKnobs, EffectiveIntervalExplainsRowModeAndUnavailableStates) {
    HeaderStripModel header;
    HeaderStripModel::TickSelectorState tick;
    tick.manualUnits = 200;
    tick.drawnUnits = 500; // A hidden heatmap can retain its previous draw.
    header.setTickSelectorState(tick);
    chart::FootprintGrouping rows;
    rows.step = {18, 1};
    header.setFootprintRows(rows, "18", {}, false);
    const auto status = [&] { return header.property("footprintStatus").toString(); };
    EXPECT_FALSE(status().contains("Tick $2")) << status().toStdString();
    EXPECT_FALSE(status().contains("Tick $5"));
    EXPECT_TRUE(status().contains("$18/row")) << status().toStdString();
    EXPECT_TRUE(status().contains("Adaptive"));
    EXPECT_TRUE(status().contains("2,500"));
    header.setFootprintOptions("both", "view", "spine", 0, true);
    rows.fixed = true;
    header.setFootprintRows(rows, "18", {}, false);
    EXPECT_TRUE(status().contains("Manual"));
    EXPECT_FALSE(status().contains("2,500"));
    EXPECT_TRUE(status().contains("0.01 BTC")) << status().toStdString();
    tick.manualUnits = 100;
    header.setTickSelectorState(tick);
    EXPECT_FALSE(status().contains("Tick $1"));
    EXPECT_TRUE(status().contains("$18/row"));
    header.setBaseAssetSymbol("ETH-USD");
    EXPECT_TRUE(status().contains("0.01 ETH"));
    rows.fixed = false;
    rows.issue = chart::FootprintRowIssue::Mixed;
    header.setFootprintRows(rows, "18", "Different intervals", false);
    EXPECT_FALSE(status().contains("$18/row"));
    EXPECT_TRUE(status().contains("Mixed"));
    rows.issue = chart::FootprintRowIssue::Loading;
    header.setFootprintRows(rows, {}, "Awaiting rows", false);
    EXPECT_TRUE(status().contains("Loading"));
    rows.issue = chart::FootprintRowIssue::Unavailable;
    header.setFootprintRows(rows, {}, "Depth unavailable", false);
    EXPECT_TRUE(status().contains("Unavailable"));
    EXPECT_FALSE(status().contains("No trades"));
    EXPECT_FALSE(status().contains("Dust"));
}

TEST(FootprintKnobs, RowFeedbackFitsTheStyledMenuAt400LogicalPixels) {
    using Issue = chart::FootprintRowIssue;
    HeaderStripModel header;
    header.setChartAttached(true);
    auto *menu = header.footprintMenu();
    auto *lock = menuAction(menu, "footprintMenuRows");
    ASSERT_TRUE(lock);
    const auto dir = qEnvironmentVariable("SENTINEL_HEADER_SHOT_DIR");
    chart::FootprintSelection selection;
    QString shownPrice;
    QObject::connect(&header, &HeaderStripModel::footprintRowsOpening, &header, [&] {
        header.setFootprintRows(selection.rows, shownPrice, selection.reason(), true);
    });
    const auto check = [&](const QString &name, bool fixed, const QString &price, Issue issue) {
        SCOPED_TRACE(name.toStdString());
        selection.rows.fixed = fixed;
        selection.rows.step = price.isEmpty() ? chart::FootprintStep{} : chart::FootprintStep{1, 8};
        selection.rows.issue = issue;
        shownPrice = price;
        header.openMenu("footprint", nullptr);
        ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs));
        if (lock->isEnabled()) menu->setActiveAction(lock);
        const auto pixels = menu->grab().toImage();
        const auto row = menu->actionGeometry(lock);
        const auto screen = menu->screen()->availableGeometry();
        ASSERT_FALSE(pixels.isNull());
        EXPECT_EQ(headerMenuLabel(lock), "Tick size");
        const QString value = headerMenuValue(lock);
        const QString step = price.contains(" x") ? price : "$" + price; // the row's price unit
        if (!price.isEmpty()) EXPECT_TRUE(value.contains(step)) << value.toStdString();
        if (issue == Issue::None && !fixed) EXPECT_EQ(value, "Adaptive · " + step);
        ASSERT_TRUE(lock->menu());
        EXPECT_FALSE(lock->isCheckable());
        auto *adaptive = menuAction(lock->menu(), "footprintMenuAdaptive");
        ASSERT_TRUE(adaptive);
        EXPECT_EQ(adaptive->isChecked(), !fixed);
        if (fixed) {
            auto *saved = menuAction(lock->menu(), "footprintMenuSaved");
            ASSERT_TRUE(saved);
            EXPECT_TRUE(saved->isChecked());
            EXPECT_EQ(headerMenuLabel(saved), step);
            EXPECT_TRUE(adaptive->isEnabled());
        }
        EXPECT_EQ(lock->isEnabled(), fixed || issue == Issue::None);
        if (issue != Issue::None) {
            EXPECT_TRUE(lock->toolTip().contains(selection.reason()));
            EXPECT_TRUE(header.footprintMenuTip().contains(selection.reason()));
            if (name != "large") EXPECT_EQ(value.contains(" · "), !price.isEmpty()) << value.toStdString();
        }
        if (price == "1" || price.isEmpty()) EXPECT_LE(menu->sizeHint().width(), 400);
        EXPECT_LE(menu->sizeHint().width(), screen.width());
        if (issue == Issue::Capacity && price == "1") EXPECT_TRUE(lock->text().endsWith("Too many rows"));
        if (issue == Issue::Hidden) EXPECT_TRUE(lock->text().endsWith("Hidden"));
        if (issue == Issue::Capacity && price == "0.01 x1M")
            EXPECT_TRUE(lock->text().endsWith("Too many rows") || lock->text().endsWith("Paused"));
        EXPECT_TRUE(screen.contains(menu->geometry()));
        EXPECT_TRUE(menu->rect().contains(row));
        const int y = qRound(row.center().y() * pixels.devicePixelRatio());
        // At fractional scale the last device pixel can have only partial
        // coverage. Sample inside the 1 logical pixel border.
        const int border = qCeil((menu->width() - 1) * pixels.devicePixelRatio());
        EXPECT_EQ(pixels.pixelColor(border, y), headertokens::popupLine());
        if (!dir.isEmpty()) {
            qInfo() << "Footprint menu" << name << screen.size() << menu->sizeHint() << menu->size() << row;
            EXPECT_TRUE(pixels.save(QDir(dir).filePath(name + ".png")));
        }
        menu->hide();
    };
    check("release-menu", true, "1", Issue::Capacity);
    check("hidden-release", true, "1", Issue::Hidden);
    check("hidden-auto", false, {}, Issue::Hidden);
    check("incompatible", true, "5", Issue::Incompatible);
    check("invalid", true, "0.125", Issue::Invalid);
    check("waiting", true, "0.01 x1M", Issue::Loading);
    check("scaled", true, "0.01 x1M", Issue::Capacity);
    check("unsupported", true, "0.125", Issue::Unsupported);
    check("large", true, "9007199254740993", Issue::Unsupported);
    check("unavailable", true, "0.125", Issue::Unavailable);
    check("incomplete", true, "0.125", Issue::Incomplete);
    check("empty", true, "0.125", Issue::Empty);
    check("outside", true, "0.125", Issue::Outside);
    check("mixed", false, {}, Issue::Mixed);
    check("ready", false, "0.125", Issue::None);
}

TEST_F(ChartControls, FootprintRowLockExplainsWhyHiddenRowsCannotBeCaptured) {
    chart->layers()->setFootprintEnabled(false);
    auto *menu = header->footprintMenu();
    emit menu->aboutToShow();
    auto *lock = menuAction(menu, "footprintMenuRows");
    ASSERT_TRUE(lock);
    EXPECT_FALSE(lock->isCheckable());
    EXPECT_FALSE(lock->isEnabled());
    EXPECT_FALSE(lock->isChecked());
    EXPECT_EQ(headerMenuLabel(lock), "Tick size");
    EXPECT_EQ(headerMenuValue(lock), "Hidden");
    EXPECT_FALSE(header->tickMenu()->actions().contains(lock));
    const auto port = chart->agentPort();
    const auto state = port.footprintSettings();
    EXPECT_EQ(state["footprintRowMode"], "auto");
    EXPECT_TRUE(state["footprintRowStep"].isNull());
    EXPECT_EQ(state["footprintRowReason"], "Footprint is hidden");
    EXPECT_FALSE(port.applyFootprintPatch(*model, {{"footprintRowMode", "fixed"}, {"footprintNumbers", false}}).isEmpty());
    EXPECT_TRUE(model->settings().footprintNumbers);
    EXPECT_TRUE(t.reload().footprintNumbers);
}

TEST_F(ChartControls, FineDailyAuctionRowsAndAdaptiveMinutesStayIndependent) {
    constexpr int day = 86400000, minute = 60000;
    controls->setRenderer(nullptr);
    const chart::FootprintStep dollar{1, 1};
    ASSERT_TRUE(t.store.saveFootprintRows("main", "BTC-USD", day, dollar));
    chart->view()->setTimeframe(day);
    controls->setRenderer(chart.get());
    const auto port = chart->agentPort();
    const auto daily = port.footprintRows();
    ASSERT_TRUE(daily.rows.fixed);
    EXPECT_EQ(daily.rows.step, dollar);
    chart->view()->setTimeframe(minute);
    EXPECT_FALSE(port.footprintRows().rows.fixed);
    EXPECT_EQ(port.footprintSettings()["footprintRowMode"], "auto");
    EXPECT_FALSE(port.selectFootprintStep(*model, daily, {}).isEmpty());
    chart->view()->setTimeframe(day);
    const auto restored = port.footprintRows();
    EXPECT_EQ(restored.rows.step, dollar);
    EXPECT_EQ(port.footprintSettings()["footprintRowMode"], "fixed");
    EXPECT_FALSE(port.selectFootprintStep(*model, daily, {}).isEmpty()) << "old daily menu is stale after round trip";
    ASSERT_TRUE(port.selectFootprintStep(*model, restored, {}).isEmpty());
    EXPECT_EQ(port.footprintSettings()["footprintRowMode"], "auto");
    EXPECT_FALSE(t.store.loadFootprintRows("main", "BTC-USD", day).units);
    EXPECT_FALSE(t.store.loadFootprintRows("main", "BTC-USD", minute).units);
}

TEST_F(ChartControls, FootprintRowSwitchesKeepTheSameStepIndependentAndRejectAStaleMenu) {
    const chart::FootprintStep step{1, 8};
    controls->setRenderer(nullptr);
    for (const auto& symbol : {"BTC-USD", "ETH-USD"})
        for (int tf : {1000, 60000}) ASSERT_TRUE(t.store.saveFootprintRows("main", symbol, tf, step));
    chart->layers()->setFootprintEnabled(false);
    chart->view()->setTimeframe(1000);
    controls->setRenderer(chart.get());
    auto* menu = header->footprintMenu();
    auto* lock = menuAction(menu, "footprintMenuRows");
    const auto port = chart->agentPort();
    emit menu->aboutToShow();
    ASSERT_TRUE(lock->menu() && lock->isEnabled());
    EXPECT_TRUE(menuAction(lock->menu(), "footprintMenuSaved")->isChecked());
    EXPECT_TRUE(lock->text().contains("0.125"));
    const auto shown = port.footprintRows();
    EXPECT_TRUE(shown.rows.fixed);
    chart->setActiveSymbol("ETH-USD");
    EXPECT_FALSE(port.footprintRows().matches(shown));
    EXPECT_EQ(port.footprintRows().rows.step, step);
    chart->setActiveSymbol("BTC-USD");
    EXPECT_FALSE(port.footprintRows().matches(shown));
    menuAction(lock->menu(), "footprintMenuAdaptive")->trigger();
    EXPECT_TRUE(port.footprintRows().rows.fixed);
    emit menu->aboutToShow();
    chart->view()->setTimeframe(60000);
    menuAction(lock->menu(), "footprintMenuAdaptive")->trigger();
    EXPECT_EQ(port.footprintRows().rows.step, step);
    EXPECT_TRUE(port.footprintRows().rows.fixed);
    header->openMenu("footprint", nullptr);
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs));
    menu->setActiveAction(menu->actions().first());
    QTest::keyClick(menu, Qt::Key_Down);
    ASSERT_EQ(menu->activeAction(), lock);
    QTest::keyClick(menu, Qt::Key_Right);
    ASSERT_TRUE(QTest::qWaitFor([&] { return lock->menu()->isVisible(); }, kHangMs));
    ASSERT_EQ(lock->menu()->activeAction(), menuAction(lock->menu(), "footprintMenuAdaptive"));
    QTest::keyClick(lock->menu(), Qt::Key_Return);
    EXPECT_FALSE(port.footprintRows().rows.fixed) << "unlock while hidden";
    EXPECT_FALSE(t.store.loadFootprintRows("main", "BTC-USD", 60000).units);
    EXPECT_EQ(t.store.loadFootprintRows("main", "ETH-USD", 60000), step);
    chart->view()->setTimeframe(1000);
    EXPECT_EQ(port.footprintRows().rows.step, step);
    EXPECT_EQ(port.footprintSettings()["footprintRowMode"], "fixed");
    EXPECT_EQ(port.footprintSettings()["footprintRowStep"], .125);
    EXPECT_TRUE(port.applyFootprintPatch(*model, {{"footprintRowMode", "auto"}}).isEmpty());
    EXPECT_FALSE(t.store.loadFootprintRows("main", "BTC-USD", 1000).units);
    EXPECT_EQ(t.store.loadFootprintRows("main", "ETH-USD", 1000), step);
    constexpr chart::FootprintStep large{9007199254740993LL, 1};
    ASSERT_TRUE(t.store.saveFootprintRows("main", "BTC-USD", 100, large));
    chart->view()->setTimeframe(100);
    chart->layers()->setFootprintEnabled(true);
    emit menu->aboutToShow();
    ASSERT_TRUE(lock->menu() && lock->isEnabled());
    EXPECT_TRUE(menuAction(lock->menu(), "footprintMenuSaved")->isChecked());
    EXPECT_EQ(port.footprintRows().rows.issue, chart::FootprintRowIssue::Unsupported);
    EXPECT_TRUE(lock->text().contains(QString::number(large.units)));
    EXPECT_EQ(port.footprintSettings()["footprintRowStep"].toInteger(), large.units);
    menuAction(lock->menu(), "footprintMenuAdaptive")->trigger();
    EXPECT_FALSE(port.footprintRows().rows.fixed);
    EXPECT_FALSE(t.store.loadFootprintRows("main", "BTC-USD", 100).units);
    EXPECT_FALSE(port.applyFootprintPatch(*model, {{"footprintRowMode", "fixed"}}).isEmpty());
}

TEST(FootprintKnobs, ExactScopedPriceSurvivesRestartWithoutChangingManualOrNamedLayouts) {
    TempStore t;
    const chart::FootprintStep exact{9007199254740993LL, 100000000};
    ASSERT_TRUE(t.store.saveManualTick("A/B", 1000, 50));
    const auto manual = t.store.loadManualTicks();
    t.store.saveLayout("before", "a/b", t.config);
    ASSERT_TRUE(t.store.saveFootprintRows("a/b", "A/B", 1000, exact));
    ASSERT_TRUE(t.store.saveFootprintRows("a%2Fb", "A/B", 1000, {1, 4}));
    ASSERT_TRUE(t.store.saveFootprintRows("a/b", "A%2FB", 1000, {1, 2}));
    ASSERT_TRUE(t.store.saveFootprintRows("a/b", "A/B", 60000, {250, 100}));
    EXPECT_FALSE(t.store.saveFootprintRows("a/b", "A/B", 1000, {1, 0}));
    EXPECT_FALSE(t.store.saveFootprintRows("a/b", "", 1000, exact));
    EXPECT_FALSE(t.store.saveFootprintRows("a/b", "A/B", 0, exact));
    t.settings.sync();
    QSettings again(t.path, QSettings::IniFormat);
    HeatmapSettingsStore store(again);
    HeatmapSettingsModel model(store, "a/b", t.config);
    model.restoreLayout("before");
    EXPECT_EQ(store.loadFootprintRows("a/b", "A/B", 1000), exact);
    EXPECT_EQ(store.loadFootprintRows("a%2Fb", "A/B", 1000), (chart::FootprintStep{1, 4}));
    EXPECT_EQ(store.loadFootprintRows("a/b", "A%2FB", 1000), (chart::FootprintStep{1, 2}));
    EXPECT_EQ(store.loadFootprintRows("a/b", "A/B", 60000), (chart::FootprintStep{5, 2}));
    EXPECT_EQ(store.loadFootprintRows("a/b", "A/B", 900000), chart::FootprintStep{});
    EXPECT_EQ(model.manualTicks().entries(), manual.entries());
    for (const auto* bad : {"5", "0/1", "-5/1", "2/0", "2/3/4", "2/9223372036854775808"}) {
        again.setValue("heatmap/main/footprintRows/BTC-USD/1000", bad);
        EXPECT_EQ(store.loadFootprintRows("main", "BTC-USD", 1000), chart::FootprintStep{}) << bad;
    }
}

// The Footprint menu stays live while the layer is off and follows changes from elsewhere.
TEST_F(ChartControls, FootprintMenuOptionsReachTheChartAndPersist) {
    chart->layers()->setFootprintEnabled(false);
    QMenu *menu = header->footprintMenu();
    strip->click("headerFootprintMenu");
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs));
    EXPECT_EQ(menuEntries(menu), (QStringList{"Numbers", "Tick size", "|", "Fill", "Brightness scale", "Candle",
                                             "Dust threshold", "|", "Footprint settings…"}));
    const auto values = [&] {
        emit menu->aboutToShow();
        QStringList shown;
        for (const char *name : {"footprintMenuFill", "footprintMenuIntensity", "footprintMenuCandle", "footprintMenuDust"})
            shown << menuValue(menu, name);
        return shown;
    };
    EXPECT_EQ(values(), (QStringList{"Brightness", "Per candle", "Spine", "2,500 USD"})) << "each row shows its choice";
    auto *fill = menu->findChild<QMenu *>("footprintMenuFill");
    ASSERT_TRUE(fill);
    ASSERT_EQ(menuEntries(fill), (QStringList{"Brightness", "Profile (length)", "Both"}));
    EXPECT_TRUE(fill->menuAction()->isEnabled());
    EXPECT_TRUE(fill->actions().first()->isChecked());
    EXPECT_FALSE(menu->actions().contains(header->tickMenu()->menuAction()));
    QAction *numbers = menuAction(menu, "footprintMenuNumbers");
    EXPECT_TRUE(numbers->isChecked()) << "numbers on by default";
    EXPECT_TRUE(numbers->isEnabled()) << "live while the footprint is off";
    QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(numbers).center());
    EXPECT_FALSE(model->settings().footprintNumbers);
    EXPECT_FALSE(t.reload().footprintNumbers) << "saved";
    EXPECT_FALSE(chart->layers()->footprintNumbers()) << "reaches the chart";
    const auto pick = [&](const char *submenu, const QString &value) {
        auto *sub = menu->findChild<QMenu *>(submenu);
        ASSERT_TRUE(sub) << submenu;
        emit menu->aboutToShow();
        for (auto *a : sub->actions())
            if (a->data().toString() == value) return a->trigger();
        ADD_FAILURE() << submenu << " has no " << value.toStdString();
    };
    pick("footprintMenuFill", "both");
    pick("footprintMenuIntensity", "window");
    pick("footprintMenuCandle", "full");
    pick("footprintMenuDust", "10000");
    EXPECT_EQ(model->settings().footprintFill, "both");
    EXPECT_EQ(model->settings().footprintIntensity, "window");
    EXPECT_EQ(model->settings().footprintCandle, "full");
    EXPECT_EQ(model->settings().footprintDustNotional, 10000);
    const auto saved = t.reload();
    EXPECT_EQ(saved.footprintFill, "both");
    EXPECT_EQ(saved.footprintIntensity, "window");
    EXPECT_EQ(saved.footprintCandle, "full");
    EXPECT_EQ(saved.footprintDustNotional, 10000);
    EXPECT_FALSE(chart->layers()->footprintEnabled());
    EXPECT_EQ(chart->layers()->footprintFill(), "both");
    EXPECT_TRUE(fill->actions().last()->isChecked());
    EXPECT_TRUE(header->footprintMenuTip().contains("brightness and length"));
    EXPECT_EQ(values(), (QStringList{"Both", "Visible window", "Full candle", "10,000 USD"}));
    EXPECT_EQ(chart->layers()->footprintIntensity(), "window");
    EXPECT_EQ(chart->layers()->footprintCandle(), "full");
    EXPECT_EQ(chart->layers()->footprintDustNotional(), 10000);
    // A value no preset names (the dialog takes any): shown checked, not a choice.
    ASSERT_TRUE(model->apply({{"footprintFill", "length"}, {"footprintDustNotional", 1234.0}, {"footprintNumbers", true}}).isEmpty());
    emit menu->aboutToShow();
    EXPECT_TRUE(fill->actions()[1]->isChecked());
    EXPECT_FALSE(fill->actions().last()->isChecked());
    EXPECT_TRUE(numbers->isChecked());
    QAction *other = menuAction(menu, "footprintMenuDustOther");
    EXPECT_TRUE(other->isVisible() && other->isChecked() && !other->isEnabled());
    EXPECT_EQ(other->text(), LiquidityRangeScale::amountText(1234) + " USD (current)");
    QStringList dust;
    for (auto *a : menu->findChild<QMenu *>("footprintMenuDust")->actions()) if (a->isVisible()) dust << a->text();
    EXPECT_EQ(dust, (QStringList{"Off", "500 USD", "1,000 USD", "1,234 USD (current)", "2,500 USD", "10,000 USD", "50,000 USD"}));

    EXPECT_EQ(menuValue(menu, "footprintMenuDust"), "1,234 USD");
    EXPECT_EQ(other->actionGroup(), menu->findChild<QMenu *>("footprintMenuDust")->actions().first()->actionGroup());
    ASSERT_TRUE(model->apply({{"footprintDustNotional", 2500.0}}).isEmpty());
    emit menu->aboutToShow();
    EXPECT_FALSE(other->isVisible());
    EXPECT_TRUE(header->footprintMenuTip().contains("dust 2,500"));
    closeMenus();
}

// The Heatmap menu's Palette moved from the gear: a pick is saved and drawn; the model's
// palette shows as the check.
TEST_F(ChartControls, HeatmapMenuPaletteIsSavedAndLeftTheGear) {
    controls->setMenuHooks({});
    emit header->chartMenu()->aboutToShow();
    EXPECT_FALSE(header->chartMenu()->findChild<QMenu *>("chartMenuPalettes")) << "not in the gear";
    EXPECT_FALSE(menuEntries(header->chartMenu()).contains("Heatmap palette"));
    QMenu *menu = header->heatmapMenu();
    emit menu->aboutToShow();
    QMenu *palettes = menu->findChild<QMenu *>("heatmapMenuPalette");
    ASSERT_TRUE(palettes);
    EXPECT_EQ(menuEntries(palettes), (QStringList{"Tide", "Electric", "Fire", "Ocean", "Monochrome", "Matrix", "Custom"}));
    EXPECT_TRUE(menuAction(palettes, "heatmapMenuPalettePreset", 0)->isChecked()) << "Tide by default";
    strip->click("headerHeatmapMenu");
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs));
    clickSubmenuEntry(menu, palettes, menuAction(palettes, "heatmapMenuPalettePreset", 2));
    closeMenus();
    EXPECT_EQ(model->settings().palettePreset, "Fire");
    EXPECT_EQ(t.reload().palettePreset, "Fire");
    EXPECT_EQ(chart->gpuHeatmapLayer()->settings().palettePreset, "Fire") << "drawn";
    ASSERT_TRUE(model->apply({{"palettePreset", "Ocean"}}).isEmpty());
    emit menu->aboutToShow();
    EXPECT_TRUE(menuAction(palettes, "heatmapMenuPalettePreset", 3)->isChecked());
    EXPECT_FALSE(menuAction(palettes, "heatmapMenuPalettePreset", 2)->isChecked());
    EXPECT_EQ(headerMenuValue(palettes->menuAction()), "Ocean");
    EXPECT_TRUE(header->heatmapMenuTip().contains("Ocean palette"));
}

// The Heatmap menu reaches the same settings the strip's Extend, Tick and LIQ controls did,
// by keyboard: the chevron takes Return, arrows walk the entries, Return picks.
TEST_F(ChartControls, EveryLayerMenuWorksFromTheKeyboard) {
    strip->activate();
    const auto press = [](Qt::Key key) {
        auto *target = QApplication::focusWidget();
        ASSERT_TRUE(target);
        QTest::keyClick(target, key);
        QTest::qWait(10);
    };
    const auto open = [&](const char *chevron, QMenu *menu) {
        strip->control(chevron)->forceActiveFocus();
        QTest::keyClick(&strip->view, Qt::Key_Return);
        ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible() && menu->hasFocus(); }, kHangMs)) << chevron;
        ASSERT_TRUE(menu->activeAction()) << "the first entry is current";
    };
    // Candles: Down, Return picks Hollow.
    open("headerCandlesMenu", header->candlesMenu());
    EXPECT_EQ(header->candlesMenu()->activeAction()->text(), "Candle");
    press(Qt::Key_Down);
    press(Qt::Key_Return);
    EXPECT_EQ(model->settings().candleStyle, "hollow");
    EXPECT_EQ(chart->candles()->candleStyle(), 1);
    // Heatmap: Return on Extend.
    open("headerHeatmapMenu", header->heatmapMenu());
    EXPECT_EQ(header->heatmapMenu()->activeAction()->objectName(), "heatmapMenuExtend");
    press(Qt::Key_Return);
    EXPECT_TRUE(model->settings().extendHeatmap);
    // Heatmap > Tick: Down, Right opens it, Return picks the current entry.
    header->setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    open("headerHeatmapMenu", header->heatmapMenu());
    press(Qt::Key_Down);
    ASSERT_EQ(header->heatmapMenu()->activeAction(), header->tickMenu()->menuAction());
    press(Qt::Key_Right);
    ASSERT_TRUE(QTest::qWaitFor([&] { return header->tickMenu()->isVisible() && header->tickMenu()->hasFocus(); }, kHangMs));
    QSignalSpy ticks(header, &HeaderStripModel::tickPresetRequested);
    press(Qt::Key_Down);
    press(Qt::Key_Return);
    ASSERT_EQ(ticks.size(), 1);
    EXPECT_EQ(ticks[0][0].toLongLong(), 20);
    EXPECT_EQ(model->settings().manualTick, 20);
    // Heatmap > Palette: three Downs (Tick, the range row, Palette), Right, Down, Return.
    open("headerHeatmapMenu", header->heatmapMenu());
    for (int i = 0; i < 3; ++i) press(Qt::Key_Down);
    auto *palettes = header->heatmapMenu()->findChild<QMenu *>("heatmapMenuPalette");
    ASSERT_EQ(header->heatmapMenu()->activeAction(), palettes->menuAction());
    press(Qt::Key_Right);
    ASSERT_TRUE(QTest::qWaitFor([&] { return palettes->isVisible() && palettes->hasFocus(); }, kHangMs));
    press(Qt::Key_Down);
    press(Qt::Key_Return);
    EXPECT_EQ(model->settings().palettePreset, "Electric");
    // Footprint: Return on Numbers.
    open("headerFootprintMenu", header->footprintMenu());
    EXPECT_EQ(header->footprintMenu()->activeAction()->text(), "Numbers");
    press(Qt::Key_Return);
    EXPECT_FALSE(model->settings().footprintNumbers);
    // MP: Down, Return picks Volume.
    QSignalSpy measure(header, &HeaderStripModel::profileMeasureSelected);
    open("headerProfileMenu", header->profileMenu());
    press(Qt::Key_Down);
    press(Qt::Key_Return);
    ASSERT_EQ(measure.size(), 1);
    EXPECT_EQ(measure[0][0].toString(), "volume");
    // The gear: the keys that open it go on in it. Down and S walk, Right opens a submenu, Return picks.
    HeatmapChartControls::MenuHooks hooks;
    hooks.openSettings = [](const QString &) {};
    controls->setMenuHooks(hooks);
    QMenu *gear = header->chartMenu();
    open("headerSettings", gear);
    ASSERT_TRUE(gear->activeAction());
    EXPECT_EQ(gear->activeAction()->objectName(), "chartMenuSettings");
    press(Qt::Key_Down);
    EXPECT_EQ(gear->activeAction(), gear->findChild<QMenu *>("chartMenuSettingsSections")->menuAction());
    press(Qt::Key_Down);
    EXPECT_EQ(gear->activeAction(), gear->findChild<QMenu *>("chartMenuOrderFlow")->menuAction());
    press(Qt::Key_S);
    EXPECT_EQ(gear->activeAction()->objectName(), "chartMenuTrades");
    press(Qt::Key_S);
    QMenu *sizes = gear->findChild<QMenu *>("chartMenuTradeSize");
    ASSERT_EQ(gear->activeAction(), sizes->menuAction());
    press(Qt::Key_D);
    ASSERT_TRUE(QTest::qWaitFor([&] { return sizes->isVisible() && sizes->hasFocus(); }, kHangMs));
    press(Qt::Key_Down);
    press(Qt::Key_Return);
    EXPECT_EQ(model->settings().tradeMinNotional, -1) << "Auto";
    // A click on the gear moves no focus: the keyboard stays where it was.
    strip->control("headerSymbol")->forceActiveFocus();
    strip->click("headerSettings");
    ASSERT_TRUE(gear->isVisible());
    QTest::qWait(20);
    EXPECT_FALSE(gear->activeAction());
    closeMenus();
}

// A menu a key opened shows where the keys are at once; one a click opened waits for a key.
TEST_F(ChartControls, KeyboardOpenedMenusShowTheFocusRing) {
    strip->activate();
    QMenu *menu = header->footprintMenu();
    const auto ring = [&] {
        const QImage pixels = menu->grab().toImage();
        const QRect row = menu->activeAction() ? menu->actionGeometry(menu->activeAction()) : QRect();
        int n = 0;
        for (int x = row.left() + 8; x < row.right() - 8; ++x)
            n += pixels.pixelColor(QPoint(x, row.top()) * pixels.devicePixelRatio()) == headertokens::accent();
        return !row.isEmpty() && n > row.width() / 2;
    };
    const auto shown = [&] { return menu->isVisible() && menu->hasFocus() && menu->activeAction(); };
    strip->click("headerFootprintMenu");
    ASSERT_TRUE(QTest::qWaitFor(shown, kHangMs));
    EXPECT_FALSE(ring());
    closeMenus();
    strip->control("headerFootprintMenu")->forceActiveFocus();
    QTest::keyClick(&strip->view, Qt::Key_Return);
    ASSERT_TRUE(QTest::qWaitFor(shown, kHangMs));
    EXPECT_TRUE(ring());
    closeMenus();
}

TEST_F(ChartControls, GearMovedCommandsSurviveHostRebuildWithoutVisibleDuplicates) {
    HeatmapChartControls::MenuHooks hooks;
    int saves = 0;
    hooks.saveLayout = [&] { ++saves; };
    hooks.restoreLayout = [] {};
    hooks.screenshot = [] {};
    for (int pass = 0; pass < 2; ++pass) {
        controls->setMenuHooks(hooks);
        emit header->chartMenu()->aboutToShow();
        const auto entries = menuEntries(header->chartMenu());
        EXPECT_EQ(entries.count("Layouts"), 1);
        auto *utilities = header->chartMenu()->findChild<QMenu *>("chartMenuUtilities");
        ASSERT_TRUE(utilities);
        EXPECT_EQ(menuEntries(utilities), (QStringList{"Quick Search", "Screenshot", "Keyboard Shortcuts…", "|", "Font…"}));
        for (const char *moved : {"Quick Search", "Screenshot", "Keyboard Shortcuts…", "Font…", "Save chart screenshot"})
            EXPECT_FALSE(entries.contains(moved)) << moved << " is a utility, not a chart control";
        auto *layouts = menuAction(header->chartMenu(), "chartLayoutsAction");
        ASSERT_TRUE(layouts);
        ASSERT_TRUE(layouts->menu());
        EXPECT_TRUE(menuAction(layouts->menu(), "chartMenuSaveLayout")->isEnabled());
        strip->click("headerSettings");
        auto *menu = header->chartMenu();
        ASSERT_TRUE(menu->isVisible());
        menu->setActiveAction(layouts);
        QTest::keyClick(menu, Qt::Key_Right);
        ASSERT_TRUE(layouts->menu()->isVisible());
        layouts->menu()->setActiveAction(menuAction(layouts->menu(), "chartMenuSaveLayout"));
        QTest::keyClick(layouts->menu(), Qt::Key_Return);
        closeMenus();
        EXPECT_EQ(saves, pass + 1);
        QSignalSpy shots(header, &HeaderStripModel::screenshotRequested);
        strip->click("headerSettings");
        auto *shot = menuAction(menu, "chartScreenshotAction");
        ASSERT_TRUE(shot);
        clickSubmenuEntry(menu, utilities, shot);
        closeMenus();
        EXPECT_EQ(shots.size(), 1);
    }
}

TEST_F(ChartControls, CompleteKeyboardMenuSharesPersistedLabelsAndRebuiltLayoutHooks) {
    UnifiedGridRenderer renderer;
    controls->setRenderer(&renderer);
    strip->resize(480);
    int saved = 0, restored = 0;
    auto useCompleteMenu = [&](const std::function<void(QMenu *)> &inspect) {
        header->showControlsMenu();
        QCoreApplication::processEvents();
        ASSERT_TRUE(header->controlsMenu()->isVisible());
        inspect(header->controlsMenu());
        closeMenus();
    };
    for (int pass = 0; pass < 2; ++pass) {
        HeatmapChartControls::MenuHooks hooks;
        hooks.saveLayout = [&] { ++saved; };
        hooks.restoreLayout = [&] { ++restored; };
        controls->setMenuHooks(hooks); // destroys/rebuilds the gear's owned actions
        useCompleteMenu([&](QMenu *menu) {
            auto *layouts = menu->findChild<QMenu *>("controlsLayouts");
            auto *save = menuAction(menu, "chartMenuSaveLayout");
            EXPECT_EQ(save, menuAction(header->chartMenu(), "chartMenuSaveLayout"));
            clickSubmenuEntry(menu, layouts, save);
        });
        EXPECT_EQ(saved, pass + 1);
        useCompleteMenu([&](QMenu *menu) {
            auto *layouts = menu->findChild<QMenu *>("controlsLayouts");
            clickSubmenuEntry(menu, layouts, menuAction(menu, "chartMenuRestoreLayout"));
        });
        EXPECT_EQ(restored, pass + 1);
        const bool before = model->settings().showLabels;
        useCompleteMenu([&](QMenu *menu) {
            auto *labels = menu->findChild<QMenu *>("controlsLabels");
            auto *toggle = menuAction(menu, "chartMenuLabels");
            EXPECT_EQ(toggle, menuAction(header->chartMenu(), "chartMenuLabels"));
            EXPECT_EQ(toggle->isChecked(), before);
            clickSubmenuEntry(menu, labels, toggle);
        });
        EXPECT_EQ(model->settings().showLabels, !before);
        EXPECT_EQ(t.reload().showLabels, !before);
        useCompleteMenu([&](QMenu *menu) {
            auto *labels = menu->findChild<QMenu *>("controlsLabels");
            menu->setActiveAction(labels->menuAction());
            QTest::keyClick(menu, Qt::Key_Right);
            auto *currency = header->chartMenu()->findChild<QMenu *>("chartMenuCurrency");
            clickSubmenuEntry(labels, currency, menuAction(menu, pass ? "chartMenuCurrencyAsset" : "chartMenuCurrencyUsd"));
        });
        EXPECT_EQ(model->settings().labelCurrency, pass ? "asset" : "usd");
        EXPECT_EQ(t.reload().labelCurrency, model->settings().labelCurrency);
        useCompleteMenu([&](QMenu *menu) {
            auto *labels = menu->findChild<QMenu *>("controlsLabels");
            menu->setActiveAction(labels->menuAction());
            QTest::keyClick(menu, Qt::Key_Right);
            auto *sizes = header->chartMenu()->findChild<QMenu *>("chartMenuLabelSize");
            clickSubmenuEntry(labels, sizes, sizes->actions().last());
        });
        EXPECT_EQ(t.reload().textMinPx, model->settings().textMinPx);
        EXPECT_EQ(t.reload().textMaxPx, model->settings().textMaxPx);
    }
}

// The candle style follows the chart both ways: the Candles menu reaches the renderer, a style
// set on the chart shows in the menu and on the icon (no user choice echoed); without a chart
// the menu's entries are off.
TEST_F(ChartControls, CandleStyleMenuReachesTheExistingRenderer) {
    UnifiedGridRenderer renderer;
    controls->setRenderer(&renderer);
    QSignalSpy styles(header, &HeaderStripModel::candleStyleSelected);
    strip->click("headerCandlesMenu");
    QMenu *menu = header->candlesMenu();
    ASSERT_TRUE(menu->isVisible()) << "the chevron opens the candle styles";
    menu->actions().at(1)->trigger();
    closeMenus();
    EXPECT_EQ(renderer.candles()->candleStyle(), 1);
    EXPECT_EQ(header->candleStyle(), 1);
    menu->actions().at(2)->trigger();
    EXPECT_EQ(renderer.candles()->candleStyle(), 2);
    EXPECT_EQ(styles.size(), 2);
    renderer.candles()->setCandleStyle(0);
    QCoreApplication::processEvents();
    controls->syncNow();
    EXPECT_EQ(header->candleStyle(), 0);
    emit menu->aboutToShow();
    EXPECT_TRUE(menu->actions()[0]->isChecked());
    EXPECT_EQ(styles.size(), 2) << "chart synchronization must not emit user choices";
    controls->setRenderer(nullptr);
    emit menu->aboutToShow();
    for (auto *a : menu->actions().first(3)) EXPECT_FALSE(a->isEnabled()) << "no chart";
}

TEST_F(ChartControls, GearLayoutActionsUseHostHooks) {
    int saves = 0, restores = 0, resets = 0;
    QString openedTab;
    HeatmapChartControls::MenuHooks hooks;
    hooks.saveLayout = [&] { ++saves; };
    hooks.restoreLayout = [&] { ++restores; };
    hooks.resetLayout = [&] { ++resets; };
    hooks.openSettings = [&](const QString &tab) { openedTab = tab; };
    controls->setMenuHooks(hooks);
    auto *gear = header->chartMenu();
    EXPECT_EQ(gear->findChildren<QMenu *>("chartMenuLayouts").size(), 1) << "rebuilt menus discard old submenus";
    menuAction(gear, "chartMenuSaveLayout")->trigger();
    menuAction(gear, "chartMenuRestoreLayout")->trigger();
    menuAction(gear, "chartMenuResetLayout")->trigger();
    EXPECT_EQ(saves, 1);
    EXPECT_EQ(restores, 1);
    EXPECT_EQ(resets, 1);
    menuAction(gear, "chartMenuDebugSettings")->trigger();
    EXPECT_EQ(openedTab, "Advanced");
    // The gear keeps everything but the palette, candle style and header icons (owner 2026-12-09).
    emit gear->aboutToShow();
    for (const char *gone : {"chartMenuPalettes", "chartMenuCandleStyle", "chartMenuHeaderIcons"})
        EXPECT_FALSE(gear->findChild<QMenu *>(gone)) << gone;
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
    QMenu *menu = header->chartMenu();
    ASSERT_TRUE(menu);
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

    // The other way: an API-style patch shows in the menu.
    ASSERT_TRUE(model->apply({{"showLabels", true}, {"labelCurrency", "usd"}, {"textMinPx", 13.0}, {"textMaxPx", 18.0}})
                    .isEmpty());
    emit menu->aboutToShow();
    EXPECT_TRUE(menuAction(menu, "chartMenuLabels")->isChecked());
    EXPECT_TRUE(menuAction(menu, "chartMenuCurrencyUsd")->isChecked());
    EXPECT_FALSE(menuAction(menu, "chartMenuCurrencyAsset")->isChecked());
    EXPECT_TRUE(menuAction(menu, "chartMenuLabelSizePreset", 1)->isChecked());
    // Appearance edits live in the gear, reachable at narrow widths.
    menuAction(menu, "chartMenuLabels")->trigger();
    EXPECT_FALSE(model->settings().showLabels);
    menuAction(menu, "chartMenuCurrencyAsset")->trigger();
    EXPECT_EQ(model->settings().labelCurrency, "asset");
}

// Every menu opens the settings at its own feature, by the section names the dialog knows.
TEST_F(ChartControls, EverySettingsEntryOpensItsOwnSection) {
    QStringList opened;
    HeatmapChartControls::MenuHooks hooks;
    hooks.openSettings = [&](const QString &section) { opened << section; };
    controls->setMenuHooks(hooks);
    QMenu *gear = header->chartMenu();
    emit gear->aboutToShow();
    EXPECT_EQ(menuEntries(gear).first(), "Chart settings…");
    const std::vector<std::tuple<QMenu *, const char *, const char *>> entries{
        {gear, "chartMenuSettings", "Chart"},
        {gear, "chartMenuSettingsCandles", "Candles"},
        {gear, "chartMenuSettingsVolume", "Volume"},
        {gear, "chartMenuSettingsHeatmap", "Heatmap"},
        {gear, "chartMenuSettingsFootprint", "Footprint"},
        {gear, "chartMenuSettingsOrderFlow", "Order Flow"},
        {gear, "chartMenuSettingsTrades", "Trades"},
        {gear, "chartMenuSettingsTpo", "TPO"},
        {gear, "chartMenuSettingsTick", "Tick"},
        {gear, "chartMenuSettingsAdvanced", "Advanced"},
        {gear, "chartMenuFlowSettings", "Order Flow"},
        {gear, "chartMenuDebugSettings", "Advanced"},
        {header->candlesMenu(), "candlesMenuSettings", "Candles"},
        {header->candlesMenu(), "volumeMenuSettings", "Volume"},
        {header->heatmapMenu(), "heatmapMenuSettings", "Heatmap"},
        {header->footprintMenu(), "footprintMenuSettings", "Footprint"},
        {header->profileMenu(), "profileMenuSettings", "TPO"}};
    for (const auto &[menu, name, section] : entries) {
        SCOPED_TRACE(name);
        opened.clear();
        auto *entry = menuAction(menu, name);
        ASSERT_TRUE(entry);
        EXPECT_TRUE(entry->isEnabled());
        EXPECT_TRUE(entry->text().endsWith("…")) << "it opens a dialog";
        entry->trigger();
        EXPECT_EQ(opened, QStringList{section});
    }
    for (QMenu *menu : {header->candlesMenu(), header->heatmapMenu(), header->footprintMenu(), header->profileMenu(),
                        gear->findChild<QMenu *>("chartMenuOrderFlow")})
        EXPECT_TRUE(menuEntries(menu).last().endsWith("settings…")) << "always the last entry";
    controls->setMenuHooks({});
    EXPECT_FALSE(menuAction(gear, "chartMenuSettings")->isEnabled()) << "no dialog to open";
}

// The gear, top to bottom: settings, order flow, each overlay switch with its parameters, then
// everything that is not about reading the chart.
TEST_F(ChartControls, GearGroupsEachOverlaySwitchWithItsParameters) {
    controls->setMenuHooks({});
    emit header->chartMenu()->aboutToShow();
    EXPECT_EQ(menuEntries(header->chartMenu()),
              (QStringList{"Chart settings…", "More settings", "|",
                           "Order flow", "|",
                           "Trade bubbles", "Minimum trade value", "|",
                           "Order book ladder", "Ladder width", "Wall radar", "Wall threshold", "|",
                           "Liquidity labels", "Label currency", "Cell text size", "|",
                           "Layouts", "Utilities", "Diagnostics"}));
}

// A parameter's row shows its value and unit, whoever changed it, without opening it. A value
// that is no preset stays visible as a marked row that is not a choice.
TEST_F(ChartControls, GearRowsShowCurrentValuesWithUnits) {
    QMenu *gear = header->chartMenu();
    const auto values = [&] {
        emit gear->aboutToShow();
        QStringList shown;
        for (const char *name : {"chartMenuTradeSize", "chartMenuLadderWidth", "chartMenuWallMultiple", "chartMenuCurrency",
                                 "chartMenuLabelSize"})
            shown << menuValue(gear, name);
        return shown;
    };
    const auto marked = [&](const char *name) {
        QStringList on;
        for (auto *action : gear->findChild<QMenu *>(name)->actions()) {
            EXPECT_TRUE(action->actionGroup() && action->actionGroup()->isExclusive()) << name << " is one choice of several";
            if (action->isChecked()) on << action->text() + (action->isEnabled() ? "" : " [shown only]");
        }
        return on;
    };
    EXPECT_EQ(values(), (QStringList{"All trades", "64 px", "4× side median", "USD", "13–18 px"}));
    EXPECT_EQ(marked("chartMenuLadderWidth"), QStringList{"64 px (current) [shown only]"}) << "the default is no preset";
    EXPECT_EQ(menuEntries(gear->findChild<QMenu *>("chartMenuLadderWidth")),
              (QStringList{"60 px", "64 px (current)", "90 px", "120 px", "180 px", "240 px"})) << "in its place";
    ASSERT_TRUE(model->apply({{"tradeMinNotional", 10000.0}, {"ladderWidthPx", 180}, {"wallMultiple", 2.5},
                              {"labelCurrency", "asset"}, {"textMinPx", 13.0}, {"textMaxPx", 20.0}}).isEmpty());
    EXPECT_EQ(values(), (QStringList{"10,000 USD", "180 px", "2.5× side median", "BTC", "13–20 px"}));
    EXPECT_EQ(marked("chartMenuTradeSize"), QStringList{"10,000 USD"});
    EXPECT_EQ(marked("chartMenuLadderWidth"), QStringList{"180 px"}) << "a preset again: the extra row is gone";
    EXPECT_EQ(gear->findChild<QMenu *>("chartMenuLadderWidth")->actions().size(), 5);
    EXPECT_EQ(marked("chartMenuWallMultiple"), QStringList{"2.5× side median (current) [shown only]"});
    EXPECT_EQ(marked("chartMenuCurrency"), QStringList{"BTC (12.5)"});
    EXPECT_EQ(marked("chartMenuLabelSize"), QStringList{"13–20 px (current) [shown only]"});
    // The units are the chart's.
    header->setSymbolText("ETH-EUR");
    header->setBaseAssetSymbol("ETH-EUR");
    ASSERT_TRUE(model->apply({{"tradeMinNotional", -1.0}}).isEmpty());
    EXPECT_EQ(values().mid(0, 1) + values().mid(3, 1), (QStringList{"Auto", "ETH"}));
    EXPECT_EQ(gear->findChild<QMenu *>("chartMenuTradeSize")->actions()[3]->text(), "1,000 EUR");
    // A longer value since the last opening widens the menu: it still ends under the gear.
    strip->resize(700); // inside the offscreen screen
    ASSERT_TRUE(model->apply({{"tradeMinNotional", 123456789012.0}}).isEmpty());
    strip->click("headerSettings");
    ASSERT_TRUE(gear->isVisible());
    EXPECT_EQ(gear->geometry().right(), strip->globalRect(strip->control("headerSettings")).right());
    closeMenus();
}

// A switch that needs another one says so: the radar draws on the ladder, the labels on the heatmap.
TEST_F(ChartControls, GearSwitchesNameTheLayerTheyNeed) {
    QMenu *gear = header->chartMenu();
    const auto value = [&](const char *name) {
        emit gear->aboutToShow();
        return headerMenuValue(menuAction(gear, name));
    };
    menuAction(gear, "chartMenuWallRadar")->trigger();
    EXPECT_TRUE(value("chartMenuWallRadar").isEmpty());
    EXPECT_TRUE(menuAction(gear, "chartMenuLadder")->isChecked());
    menuAction(gear, "chartMenuLadder")->trigger();
    EXPECT_EQ(value("chartMenuWallRadar"), "Ladder off");
    EXPECT_TRUE(menuAction(gear, "chartMenuWallRadar")->isChecked()) << "still on, waiting for the ladder";
    EXPECT_TRUE(value("chartMenuLabels").isEmpty());
    chart->layers()->setHeatmapEnabled(false);
    EXPECT_EQ(value("chartMenuLabels"), "Heatmap off");
}

// Shift+F10 reaches every menu of the header, so nothing is only a mouse away.
TEST_F(ChartControls, TheCompleteMenuReachesEveryChartControl) {
    QMenu *menu = header->controlsMenu();
    emit menu->aboutToShow();
    EXPECT_EQ(menuEntries(menu),
              (QStringList{"Candles", "Heatmap", "Footprint", "Market profile", "|",
                           "Timeframe", "Candle style", "Heatmap options", "Footprint options", "Profile measure",
                           "Profile squares", "Profile session", "Naked levels", "|",
                           "Tick size", "Liquidity range…", "Order flow", "Overlays", "Liquidity labels", "|",
                           "Layouts", "Quick Search", "Fullscreen", "Screenshot", "Keyboard Shortcuts…"}));
    std::function<bool(const QMenu *, const QAction *)> reaches = [&](const QMenu *from, const QAction *entry) {
        for (const auto *action : from->actions())
            if (action == entry || (action->menu() && reaches(action->menu(), entry))) return true;
        return false;
    };
    const QStringList elsewhere{"chartMenuSettingsSections", "chartMenuUtilities", "chartMenuDiagnostics"}; // the gear's own
    for (QMenu *source : {header->candlesMenu(), header->heatmapMenu(), header->footprintMenu(), header->profileMenu(),
                          header->chartMenu()})
        for (auto *entry : source->actions()) {
            if (entry->isSeparator() || !entry->isVisible() || (entry->menu() && elsewhere.contains(entry->menu()->objectName())) ||
                entry->objectName().endsWith("Settings") || entry->objectName() == "headerProfileMenuSection")
                continue;
            if (entry->menu() && entry->menu()->objectName() == "chartMenuLayouts") entry = entry->menu()->actions().first();
            EXPECT_TRUE(reaches(menu, entry)) << entry->text().toStdString();
        }
    EXPECT_EQ(menuValue(menu, "controlsTimeframes"), "1s");
    EXPECT_EQ(menuValue(menu, "controlsCandleStyles"), "Candle");
    EXPECT_EQ(menuValue(menu, "controlsProfileSession"), "Day");
    EXPECT_EQ(menuValue(menu, "controlsLabels"), "On");
    // A switch from its Overlays submenu is the gear's own entry.
    auto *overlays = menu->findChild<QMenu *>("controlsOverlays");
    header->showControlsMenu();
    ASSERT_TRUE(menu->isVisible());
    clickSubmenuEntry(menu, overlays, menuAction(overlays, "chartMenuTrades"));
    closeMenus();
    EXPECT_TRUE(model->settings().showTrades);
    controls->setMenuHooks({}); // the host rebuilds the gear: no stale entry stays behind
    emit menu->aboutToShow();
    EXPECT_EQ(menuEntries(overlays), (QStringList{"Trade bubbles", "Minimum trade value", "Order book ladder", "Ladder width",
                                                  "Wall radar", "Wall threshold"}));
    auto *trades = menuAction(overlays, "chartMenuTrades");
    ASSERT_TRUE(trades);
    EXPECT_TRUE(trades->isChecked());
}

// Choices of several are radio groups in every header menu, switches never are.
TEST_F(ChartControls, RadioGroupsAreExactlyTheOneOfSeveralChoices) {
    header->setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    emit header->controlsMenu()->aboutToShow();
    emit header->heatmapMenu()->aboutToShow();
    const QStringList switches{"controlsCandles", "controlsHeatmap", "controlsFootprint", "controlsProfiles", "heatmapMenuExtend",
                               "footprintMenuNumbers", "chartMenuFlowFooter", "chartMenuCvd", "chartMenuRsi",
                               "chartMenuTrades", "chartMenuLadder", "chartMenuWallRadar", "chartMenuLabels", "chartMenuTelemetry",
                               "chartFullscreenAction"};
    int choices = 0;
    std::function<void(QMenu *)> visit = [&](QMenu *menu) {
        for (auto *action : menu->actions()) {
            if (action->menu()) visit(action->menu());
            if (!action->isCheckable()) continue;
            const bool one = action->actionGroup() && action->actionGroup()->isExclusive();
            EXPECT_EQ(one, !switches.contains(action->objectName())) << menu->objectName().toStdString() << ": " << action->text().toStdString();
            choices += one;
        }
    };
    for (QMenu *menu : {header->chartMenu(), header->controlsMenu(), header->profileMenu()}) visit(menu);
    EXPECT_GT(choices, 40);
}

// The strip shows which of its menus is open, on the control that opened it.
TEST_F(ChartControls, TheChevronShowsItsOpenMenu) {
    const auto icon = [&](const char *name) {
        return strip->control(name)->findChild<QQuickItem *>("chevron")->property("name").toString();
    };
    const auto open = [&](const char *name) { return strip->control(name)->property("open").toBool(); };
    for (const auto &[control, name] : {std::pair{"headerHeatmapMenu", "heatmap"}, std::pair{"headerFootprintMenu", "footprint"},
                                        std::pair{"headerSettings", "chart"}, std::pair{"headerLayouts", "layouts"}}) {
        SCOPED_TRACE(control);
        EXPECT_FALSE(open(control));
        strip->click(control);
        EXPECT_EQ(header->openMenuName(), name);
        EXPECT_TRUE(open(control));
        EXPECT_FALSE(open("headerCandlesMenu")) << "only the one that opened it";
        if (strip->control(control)->property("chevron").toBool()) EXPECT_EQ(icon(control), "chevronUp");
        closeMenus();
        settleViews();
        EXPECT_TRUE(header->openMenuName().isEmpty());
        EXPECT_FALSE(open(control));
        EXPECT_EQ(icon("headerHeatmapMenu"), "chevron");
    }
}

// One renderer, so the Labels toggle is always in the gear menu (it was
// hidden in other chart modes), and the currency stays an appearance entry.
TEST_F(ChartControls, LabelsToggleAndCurrencyAreAlwaysInTheAppearanceMenu) {
    controls->syncNow();
    EXPECT_FALSE(header->shownControls().liquidity) << "currency is secondary appearance, not strip chrome";
    emit header->chartMenu()->aboutToShow();
    auto* labels = menuAction(header->chartMenu(), "chartMenuLabels");
    ASSERT_TRUE(labels);
    EXPECT_TRUE(labels->isVisible());
    auto* currency = header->chartMenu()->findChild<QMenu*>("chartMenuCurrency");
    ASSERT_TRUE(currency);
    EXPECT_TRUE(currency->menuAction()->isVisible());
    EXPECT_TRUE(currency->menuAction()->isEnabled());
    auto* asset = menuAction(currency, "chartMenuCurrencyAsset");
    auto* usd = menuAction(currency, "chartMenuCurrencyUsd");
    ASSERT_TRUE(asset && usd);
    asset->trigger();
    EXPECT_EQ(model->settings().labelCurrency, "asset");
    emit header->chartMenu()->aboutToShow();
    EXPECT_TRUE(asset->isChecked());
    EXPECT_FALSE(usd->isChecked());
    usd->trigger();
    EXPECT_EQ(model->settings().labelCurrency, "usd");
    emit header->chartMenu()->aboutToShow();
    EXPECT_TRUE(usd->isChecked());
    EXPECT_FALSE(asset->isChecked());
}

// Chart text and Heatmap labels follow the same model with separate resets.
TEST_F(ChartControls, DialogChartAndHeatmapRoundTrip) {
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
    // The padding edits its own key; the three sit in the Chart text group.
    auto *padPx = dialog.findChild<QSpinBox *>("textPadPx");
    ASSERT_TRUE(padPx);
    padPx->setValue(4);
    EXPECT_EQ(model->settings().textPadPx, 4);
    auto *advanced = dialog.findChild<QGroupBox *>("textRuleGroup");
    ASSERT_TRUE(advanced);
    EXPECT_EQ(advanced->title(), "Chart text");
    for (QWidget *w : {static_cast<QWidget *>(minPx), static_cast<QWidget *>(maxPx), static_cast<QWidget *>(padPx)})
        EXPECT_TRUE(advanced->isAncestorOf(w));
    // Reset Chart restores the defaults.
    dialog.findChild<QPushButton *>("resetChart")->click();
    EXPECT_EQ(model->settings().textMinPx, 13);
    EXPECT_EQ(model->settings().textMaxPx, 18);
    EXPECT_EQ(model->settings().textPadPx, 2);
    EXPECT_EQ(model->settings().labelCurrency, "asset");
    dialog.findChild<QPushButton *>("resetHeatmap")->click();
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
    std::unique_ptr<HeaderStripModel> header;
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
                                  {"sensitivityMax", 1.0}, {"manualTick", 100},
                                  {"crossfadeMs", 0}}, false)
                        .isEmpty());
        controls = std::make_unique<HeatmapChartControls>(model.get());
        header = std::make_unique<HeaderStripModel>();
        controls->setHeader(header.get());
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
    // The slider's ends follow the window's liquidity, at the reference tick (tick
    // brightness: the fixture's ~$100,000 price makes it $10, so these $1 cells, at most
    // 0.6 each, read as 0.6 / (0.1^k) there).
    pump(400, [] { return false; });
    const double factor = heatmap::gpu::tickSizeFactor(labels->grid.tick, layer().drawStyle().tick);
    ASSERT_GT(factor, 0.0);
    const auto range = layer().liquidityRange();
    ASSERT_TRUE(range.valid);
    EXPECT_GT(range.lo, 0.0);
    EXPECT_LE(range.hi, 0.6 / factor);
    EXPECT_DOUBLE_EQ(header->liquidityRange().endHi(), std::max(range.hi, 1.0 * 1.25));
    // The low handle above every cell hides every label with the colour.
    ASSERT_TRUE(model->apply({{"sensitivityMin", 0.9 / factor}, {"sensitivityMax", 2.0 / factor}}, false).isEmpty());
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
    ASSERT_TRUE(model->apply({{"manualTick", 200}}, false).isEmpty());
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

// The header follows the chart's layers (no heatmap hides the heatmap-only controls),
// and the appearance menu drives the model's label currency.
TEST_F(ChartLabels, HeaderFollowsTheChartsLayers) {
    pump(300, [] { return false; });
    EXPECT_TRUE(header->shownControls().rangeSlider);
    EXPECT_TRUE(header->shownControls().tickSelector);
    ugr->layers()->setHeatmapEnabled(false);
    ugr->layers()->setFootprintEnabled(false);
    pump(300, [] { return false; });
    auto shown = header->shownControls();
    EXPECT_TRUE(shown.tickSelector) << "a fixed slot (TB-3)";
    EXPECT_FALSE(header->modeState().tickLayerOn());
    emit header->heatmapMenu()->aboutToShow();
    EXPECT_TRUE(header->tickMenu()->menuAction()->isEnabled()) << "the tick is set while its layers are off";
    EXPECT_FALSE(shown.rangeSlider);
    EXPECT_FALSE(shown.palette);
    EXPECT_FALSE(shown.liquidity);
    ugr->layers()->setHeatmapEnabled(true);
    pump(300, [] { return false; });
    shown = header->shownControls();
    EXPECT_TRUE(shown.tickSelector);
    EXPECT_TRUE(shown.rangeSlider);
    emit header->chartMenu()->aboutToShow();
    EXPECT_TRUE(menuAction(header->chartMenu(), "chartMenuLabels")->isVisible()) << "the Labels toggle is always shown";
    EXPECT_FALSE(shown.liquidity) << "appearance stays in the gear menu";
    auto *currency = header->chartMenu()->findChild<QMenu *>("chartMenuCurrency");
    ASSERT_TRUE(currency);
    EXPECT_TRUE(currency->menuAction()->isVisible());
    EXPECT_TRUE(currency->menuAction()->isEnabled());
    auto *asset = menuAction(currency, "chartMenuCurrencyAsset");
    ASSERT_TRUE(asset && asset->isVisible() && asset->isEnabled());
    asset->trigger();
    EXPECT_EQ(model->settings().labelCurrency, "asset");
    EXPECT_EQ(layer().settings().labelCurrency, "asset") << "the GPU labels follow the model";
    emit header->chartMenu()->aboutToShow();
    EXPECT_TRUE(asset->isChecked());
    ASSERT_TRUE(model->apply({{"labelCurrency", "usd"}}, false).isEmpty());
    EXPECT_EQ(layer().settings().labelCurrency, "usd");
    emit header->chartMenu()->aboutToShow();
    EXPECT_TRUE(menuAction(currency, "chartMenuCurrencyUsd")->isChecked());
    EXPECT_FALSE(asset->isChecked());
}

// Renderer state changed elsewhere (Agent API, another surface) shows in the
// header and the dialog through normal event processing (no explicit sync),
// without echoing back to the renderer.
TEST_F(ChartLabels, RendererBackedControlsFollowTheRendererThroughEvents) {
    HeatmapSettingsDialog dialog(model.get(), ugr);
    controls->setDialog(&dialog);
    pump(100, [] { return false; });
    QSignalSpy styleSignals(ugr->candles(), &chart::ChartLookSettings::candleStyleChanged);
    ugr->candles()->setCandleStyle(2);
    ugr->tpo()->setTpoTheme("sage");
    pump(200, [] { return false; });
    EXPECT_EQ(dialog.findChild<QComboBox *>("candleStyle")->currentIndex(), 2);
    EXPECT_EQ(header->candleStyle(), 2);
    EXPECT_EQ(dialog.findChild<QComboBox *>("tpoTheme")->currentData().toString(), "sage");
    EXPECT_EQ(styleSignals.count(), 1) << "no echo from the controls back to the renderer";
    ugr->candles()->setCandleStyle(0);
    pump(200, [] { return false; });
    EXPECT_EQ(dialog.findChild<QComboBox *>("candleStyle")->currentIndex(), 0);
    EXPECT_EQ(header->candleStyle(), 0);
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
    ASSERT_TRUE(model->apply({{"manualTick", 200}}, false).isEmpty());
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

// Lifecycle: the settings dialog, the chart menu and the header stay usable when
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
    emit header->controlsMenu()->aboutToShow();
    EXPECT_FALSE(header->candlesMenu()->actions()[1]->isEnabled()) << "no chart";
    header->controlsMenu()->findChild<QMenu *>("controlsCandleStyles")->actions()[2]->trigger(); // the header's style, no chart
    menuAction(header->chartMenu(), "chartMenuCurrencyAsset")->trigger();
    EXPECT_EQ(model->settings().labelCurrency, "asset");
    header->controlsMenu()->findChild<QMenu *>("controlsProfileMeasure")->actions()[1]->trigger();
    emit header->liquidityRangeEdited(0.01, 2.0, true);
    EXPECT_DOUBLE_EQ(model->settings().sensitivityMax, 2.0);
    dialog.refreshFromRenderer();
    dialog.close();
}

// Every icon in resources/svg is drawn somewhere (as ":/svg/<name>" in GUI code or
// QML), and every .qrc under resources/ is built by CMake. A file nobody loads is
// dead weight that reads like a live icon set.
// MSVC (the windows-msvc-vs preset) has no 128-bit integer extension: product code must not
// use it. The name is split here so this test does not match itself.
TEST(PortableSource, NoCompilerSpecific128BitIntegers) {
    const QString root = testpaths::qsource();
    const QString banned = QStringLiteral("__int") + QStringLiteral("128");
    QStringList hits;
    for (const char* dir : {"libs", "apps", "tests"}) {
        QDirIterator it(root + "/" + dir, {"*.cpp", "*.hpp", "*.h"}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            QFile file(it.next());
            if (file.open(QIODevice::ReadOnly) && QString::fromUtf8(file.readAll()).contains(banned))
                hits << file.fileName().mid(root.size() + 1);
        }
    }
    EXPECT_TRUE(hits.isEmpty()) << hits.join(", ").toStdString();
}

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
    registerSentinelChartsTypes();
    // Focus/header tests need a real QQuickWindow but no GPU. Honor the
    // explicit software request in sandboxed focused runs before Qt fixes it.
    if (qEnvironmentVariable("QT_QUICK_BACKEND") == "software")
        QQuickWindow::setSceneGraphBackend(QStringLiteral("software"));
    else
        lab::selectQuickSceneGraph();
    Q_INIT_RESOURCE(sentinel_ui_fonts);
    Q_INIT_RESOURCE(sentinel_svg_resources);
    ThemeManager::instance().initializeDefaults();
    ThemeManager::instance().applyTheme("dark", &app);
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
    EXPECT_FLOAT_EQ(b[2].x - b[0].x, 8);
    EXPECT_FLOAT_EQ(b[0].x, 1);
    EXPECT_FLOAT_EQ(b[6].x, 101);
    // Square ends: every vertex of a spine body lies on the one rectangle
    // (x+1..x+9, bodyY0..bodyY1); a cap fan would reach outside it.
    for (int bar = 0; bar < 2; ++bar) {
        const auto* v = b + bar * 6;
        float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
        for (int i = 1; i < 6; ++i) {
            x0 = std::min(x0, v[i].x); x1 = std::max(x1, v[i].x);
            y0 = std::min(y0, v[i].y); y1 = std::max(y1, v[i].y);
        }
        EXPECT_FLOAT_EQ(x0, bar * 100 + 1);
        EXPECT_FLOAT_EQ(x1, bar * 100 + 9);
        for (int i = 0; i < 6; ++i) {
            EXPECT_TRUE(v[i].x == x0 || v[i].x == x1) << bar << ' ' << i;
            EXPECT_TRUE(v[i].y == y0 || v[i].y == y1) << bar << ' ' << i;
        }
        EXPECT_GT(y1, y0);
    }
    const auto* w = wick->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(w[2].x - w[0].x, 3);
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

TEST(FootprintKnobs, ChartShellForwardsEffectiveCandleVisibilityWithoutChangingSpinePreference) {
    QQmlEngine engine;
    engine.addImportPath("qrc:/qt/qml");
    engine.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    engine.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    std::unique_ptr<QObject> shell(component.create());
    ASSERT_TRUE(shell) << component.errorString().toStdString();
    auto* renderer = shell->findChild<UnifiedGridRenderer *>("unifiedGridRenderer");
    ASSERT_TRUE(renderer);
    renderer->layers()->setFootprintEnabled(true);
    auto* look = renderer->footprintPresentation();
    ASSERT_TRUE(look);
    ASSERT_TRUE(look->spineCandles);
    ASSERT_TRUE(shell->setProperty("candlesEnabled", false));
    EXPECT_FALSE(look->spineCandles);
    EXPECT_EQ(renderer->layers()->footprintCandle(), "spine");
    ASSERT_TRUE(shell->setProperty("symbol", "EQ:AAPL"));
    EXPECT_TRUE(renderer->layers()->candlesVisible());
    ASSERT_TRUE(shell->setProperty("symbol", "BTC-USD"));
    EXPECT_FALSE(look->spineCandles);
    renderer->layers()->setFootprintCandle("full");
    ASSERT_TRUE(shell->setProperty("candlesEnabled", true));
    EXPECT_FALSE(look->spineCandles);
    renderer->layers()->setFootprintCandle("spine");
    EXPECT_TRUE(look->spineCandles);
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

TEST(FootprintKnobs, FillSwitchesWithoutACameraChangeAndSurvivesHiddenLayers) {
    using Fill = chart::FootprintFill;
    UnifiedGridRenderer renderer;
    auto* layers = renderer.layers();
    auto port = renderer.agentPort();
    const auto* look = renderer.footprintPresentation();
    ASSERT_TRUE(look);
    const auto version = renderer.getViewState()->getViewportVersion();
    EXPECT_EQ(port.footprintSettings()["footprintFill"], "brightness");
    layers->setFootprintEnabled(false);
    port.applyFootprintSettings({{"footprintFill", "length"}});
    EXPECT_FALSE(look->enabled);
    layers->setFootprintEnabled(true);
    EXPECT_TRUE(look->enabled);
    EXPECT_EQ(look->fill, Fill::Length);
    EXPECT_TRUE(look->spineCandles);
    layers->setCandlesVisible(false);
    EXPECT_FALSE(look->spineCandles);
    EXPECT_EQ(look->fill, Fill::Length);
    port.applyFootprintSettings({{"footprintFill", "both"}});
    EXPECT_EQ(look->fill, Fill::Both);
    EXPECT_FALSE(look->spineCandles);
    port.applyFootprintSettings({{"footprintCandle", "full"}});
    layers->setCandlesVisible(true);
    EXPECT_FALSE(look->spineCandles);
    EXPECT_EQ(look->fill, Fill::Both);
    port.applyFootprintSettings({{"footprintFill", "brightness"}});
    EXPECT_EQ(look->fill, Fill::Intensity);
    EXPECT_EQ(renderer.getViewState()->getViewportVersion(), version);
}

TEST(FootprintFlowFeed, CandleToggleRebinsAcrossNumbersThresholdWithoutAPan) {
    UnifiedGridRenderer renderer;
    chart::PublishedFrame published;
    chart::FootprintCellsLayer layer;
    chart::FlowFeed feed(layer.mailbox());
    feed.bind(renderer.view()->controller(), published, *renderer.layers(), layer.presentation());
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    auto& cam = frame.raster;
    cam.valid = true; cam.tick = 1; cam.tfMs = 1000; cam.dpr = 1;
    cam.colPxF = 90; cam.rowPxF = 12; cam.widthDev = 90; cam.heightDev = 120;
    cam.drawnStartMs = 0; cam.drawnEndMs = 1000; cam.drawnMinPrice = 95; cam.drawnMaxPrice = 105;
    feed.setPorts({[&] { return frame; }, [] { return QString("BTC-USD"); }, [] {}});
    renderer.layers()->setFootprintEnabled(true);
    auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol = "BTC-USD"; batch->timeframeMs = 1000;
    auto& bar = batch->bars.emplace_back().bar;
    bar.startMs = 0; bar.timeframeMs = 1000; bar.nativeTick = 1; bar.baseScale = 100; bar.lowRow = 100;
    bar.rows = {{0, 100, 200}}; bar.sellVol = 100; bar.buyVol = 200; bar.delta = 100;
    feed.receive(batch);
    auto snapshot = std::make_unique<chart::FlowSnapshot>();
    for (bool visible : {true, false, true}) {
        renderer.layers()->setCandlesVisible(visible);
        ASSERT_TRUE(feed.pending());
        ASSERT_TRUE(QTest::qWaitFor([&] { return !feed.pending(); }, 3000));
        ASSERT_TRUE(layer.mailbox().take(snapshot));
        ASSERT_TRUE(snapshot->valid);
        EXPECT_EQ(layer.presentation().stage(cam), visible ? chart::FootprintStage::Cells : chart::FootprintStage::Numbers);
        EXPECT_EQ(snapshot->bandRows, visible ? 1 : 2);
    }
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

// A symbol switch withdraws the old symbol's footprint and CVD snapshots at once,
// before any frame, timer or viewport change (no drag, auto price scale off).
TEST(FootprintFlowFeed, ASymbolSwitchWithdrawsTheOldSymbolsSnapshotsAtOnce) {
    UnifiedGridRenderer renderer;
    renderer.setActiveSymbol("BTC-USD");
    renderer.view()->setAutoPriceScale(false);
    auto& controller = renderer.view()->controller();
    chart::PublishedFrame published;
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    frame.raster.valid = true; frame.raster.tick = 1;
    frame.raster.dpr = 1; frame.raster.tfMs = 1000; frame.raster.colPxF = 56; frame.raster.rowPxF = 12;
    frame.raster.widthDev = 56; frame.raster.heightDev = 120;
    frame.raster.drawnStartMs = 0; frame.raster.drawnEndMs = 1000;
    frame.raster.drawnMinPrice = 95; frame.raster.drawnMaxPrice = 105;
    const auto symbol = [&controller] { return controller.session().symbol; };
    chart::FootprintCellsLayer flowLayer;
    chart::FlowFeed flow(flowLayer.mailbox());
    flow.bind(controller, published, *renderer.layers(), flowLayer.presentation());
    flow.setPorts({[&] { return frame; }, symbol, [] {}});
    chart::CvdLayer cvdLayer;
    chart::CvdFeed cvd(cvdLayer.mailbox(), cvdLayer.presentation());
    cvd.bind(controller, published, *renderer.layers(), renderer.candles()->profiles);
    cvd.setPorts({[&] { return frame; }, symbol, [] { return SessionCalendar::Unit::Day; }, [] {}});
    renderer.layers()->setFootprintEnabled(true);
    auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol = "BTC-USD"; batch->timeframeMs = 1000;
    auto& record = batch->bars.emplace_back();
    record.bar.startMs = 0; record.bar.timeframeMs = 1000;
    record.bar.nativeTick = 1; record.bar.baseScale = 100; record.bar.lowRow = 100;
    record.bar.rows = {{0, 100, 200}};
    record.bar.sellVol = 100; record.bar.buyVol = 200; record.bar.delta = 100;
    flow.receive(batch);
    cvd.receive(batch);
    flow.publishRows(); // the armed publication, now
    auto footprint = std::make_unique<chart::FlowSnapshot>();
    ASSERT_TRUE(flowLayer.mailbox().take(footprint));
    ASSERT_TRUE(footprint->valid) << "BTC-USD footprint shown";
    const auto btcScope = footprint->scopeGeneration;
    auto series = std::make_unique<chart::CvdSnapshot>();
    while (cvdLayer.mailbox().take(series)) {}
    renderer.setActiveSymbol("ETH-USD");
    const bool footprintPosted = flowLayer.mailbox().take(footprint);
    EXPECT_TRUE(footprintPosted) << "the footprint feed withdrew BTC-USD";
    if (footprintPosted) {
        EXPECT_FALSE(footprint->valid);
        EXPECT_NE(footprint->scopeGeneration, btcScope);
    }
    const bool cvdPosted = cvdLayer.mailbox().take(series);
    EXPECT_TRUE(cvdPosted) << "the CVD feed withdrew BTC-USD";
    if (cvdPosted) EXPECT_EQ(series->series.count, 0);
}

// The CVD route on its own: the strip on, the footprint off (no coverage change from
// another feed), no flow data and no camera change after the switch.
TEST(FootprintFlowFeed, ASymbolSwitchWithdrawsTheOldSymbolsCvdOnItsOwn) {
    UnifiedGridRenderer renderer;
    renderer.setActiveSymbol("BTC-USD");
    renderer.view()->setAutoPriceScale(false);
    auto& controller = renderer.view()->controller();
    chart::PublishedFrame published;
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    frame.raster.valid = true; frame.raster.tick = 1;
    frame.raster.dpr = 1; frame.raster.tfMs = 1000; frame.raster.colPxF = 56; frame.raster.rowPxF = 12;
    frame.raster.widthDev = 56; frame.raster.heightDev = 120;
    frame.raster.drawnStartMs = 0; frame.raster.drawnEndMs = 2000;
    frame.raster.drawnMinPrice = 95; frame.raster.drawnMaxPrice = 105;
    chart::CvdLayer cvdLayer;
    chart::CvdFeed cvd(cvdLayer.mailbox(), cvdLayer.presentation());
    cvd.bind(controller, published, *renderer.layers(), renderer.candles()->profiles);
    cvd.setPorts({[&] { return frame; }, [&controller] { return controller.session().symbol; }, [] { return SessionCalendar::Unit::Day; }, [] {}});
    ASSERT_FALSE(renderer.layers()->footprintEnabled());
    renderer.layers()->setCvdStripPx(96);
    ASSERT_EQ(cvdLayer.presentation().stripPx, 96);
    auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol = "BTC-USD"; batch->timeframeMs = 1000;
    for (int64_t start : {0, 1000}) {
        auto& record = batch->bars.emplace_back();
        record.bar.startMs = start; record.bar.timeframeMs = 1000;
        record.bar.nativeTick = 1; record.bar.baseScale = 100; record.bar.lowRow = 100;
        record.bar.rows = {{0, 100, 200}};
        record.bar.sellVol = 100; record.bar.buyVol = 200; record.bar.delta = 100;
    }
    cvd.receive(batch);
    cvd.publish(); // the armed publication, now
    auto series = std::make_unique<chart::CvdSnapshot>();
    std::unique_ptr<chart::CvdSnapshot> latest;
    while (cvdLayer.mailbox().take(series)) latest = std::make_unique<chart::CvdSnapshot>(*series);
    ASSERT_TRUE(latest);
    ASSERT_GT(latest->series.count, 0) << "BTC-USD CVD shown";
    renderer.setActiveSymbol("ETH-USD");
    ASSERT_TRUE(cvdLayer.mailbox().take(series)) << "the CVD feed withdrew BTC-USD";
    EXPECT_EQ(series->series.count, 0);
    EXPECT_FALSE(cvdLayer.mailbox().take(series)) << "one withdrawal, nothing else posted";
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
    EXPECT_FLOAT_EQ(wicks[2].x - wicks[0].x, 3) << "the spine respects the selected wick width";
    EXPECT_FLOAT_EQ(wicks[8].x - wicks[6].x, 3) << "missing bar keeps its full wick";
    baseline.setMappingProvider(nullptr); candidate.setMappingProvider(nullptr);
}

TEST(FootprintKnobs, BothApiRoutesPersistFillAndBrightnessScaleIndependently) {
    TempStore store;
    HeatmapSettingsModel model(store.store, "main", store.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model);
    controls.setRenderer(&renderer);
    for (const char* path : {"/api/v1/layers", "/api/v1/heatmap/settings"}) {
        for (const char* body : {R"({"footprintIntensity":"window"})", R"({"footprintFill":"length"})",
                                 R"({"footprintFill":"both"})", R"({"footprintIntensity":"bar"})",
                                 R"({"footprintFill":"brightness"})"}) {
            const auto validated = AgentApi::validateControl({"POST", path, {}, body}, std::nullopt);
            ASSERT_EQ(validated.status, 200);
            const auto patch = validated.body.layers.isEmpty() ? validated.body.heatmapSettings
                : ChartAgentPort::footprintPatch(validated.body.layers);
            ASSERT_TRUE(model.apply(patch).isEmpty());
            controls.syncNow();
            ASSERT_EQ(patch.size(), 1);
            const auto key = patch.begin().key();
            EXPECT_EQ(renderer.agentPort().footprintSettings()[key], patch[key]);
            EXPECT_EQ(heatmap::settingsJson(store.reload())[key], patch[key]);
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
    static void clearSilently(RemoteGridDataSource& source) { source.m_flow.m_flowBuffer.clear(); }
    static void deliver(RemoteGridDataSource& source, SentinelStreamClient::FlowBatchPtr batch) {
        source.m_flow.m_flowBuffer.apply(*batch, 0);
        emit source.flowBarsReceived(batch);
    }
};
TEST(ChartShell, StudyRefreshWithdrawsSilentClearsAndDoesNotDropOlderDrawings) {
    RemoteGridDataSource source("127.0.0.1","1");
    UnifiedGridRenderer renderer;
    renderer.setActiveSymbol("BTC-USD");
    renderer.view()->setTimeframe(60000);
    auto& view=renderer.view()->controller();
    view.flags().reseedPrice=false;
    chart::DrawingMailbox box;
    box.select("BTC-USD");
    box.camera.valid=true;
    box.camera.appendMs=60000;
    box.camera.viewEndMs=box.now=180000;
    chart::DrawingStudyFeed feed(nullptr,box,view,[]{});
    feed.bind(source);
    for (int id=1;id<=40;++id) {
        auto& d=box.book->marks.emplace_back();
        d.id=id;
        d.tool=chart::DrawingTool::Vwap;
        d.a={120050,0};
    }
    feed.reconcile();
    auto batch=std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol="BTC-USD"; batch->timeframeMs=60000;
    auto& record=batch->bars.emplace_back();
    record.complete=true;
    auto& b=record.bar;
    b.startMs=120000; b.timeframeMs=60000; b.count=1;
    b.quoteScale=b.priceScale=b.baseScale=b.baseVolume=1;
    b.quoteVolume=102;
    FlowDataSourceTest::deliver(source,batch);
    ASSERT_TRUE(QTest::qWaitFor([&]{return box.studies.size()==40 && !box.studies.at(40).curve.empty();},kHangMs));
    EXPECT_EQ(box.studies.at(1).curve.back().y(),102);
    FlowDataSourceTest::clearSilently(source);
    ASSERT_TRUE(QTest::qWaitFor([&]{return box.studies.at(1).curve.empty();},kHangMs));
    EXPECT_TRUE(box.studies.at(40).curve.empty());
    FlowDataSourceTest::deliver(source,batch);
    feed.reconcile();
    ASSERT_FALSE(box.studies.at(1).curve.empty());
    box.edit(1);
    ASSERT_TRUE(box.remove());
    feed.reconcile();
    EXPECT_FALSE(box.studies.contains(1));
    ASSERT_TRUE(box.undo());
    feed.reconcile();
    EXPECT_FALSE(box.studies.at(1).curve.empty());
    renderer.view()->setTimeframe(300000);
    EXPECT_TRUE(box.studies.empty());
}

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
#include "models/PriceUnits.hpp"
TEST_F(ChartControls, FootprintRowLabelUsesTheSymbolsDisplayUnitWhileTheApiKeepsTheRawPrice) {
    const auto symbol = QStringLiteral("ROWTEST-USD");
    PriceUnits::instance().observe(symbol, .00000504);
    ASSERT_TRUE(t.store.saveFootprintRows("main", symbol, 1000, {1, 100000000}));
    chart->view()->setTimeframe(1000);
    chart->setActiveSymbol(symbol);
    auto *menu = header->footprintMenu();
    emit menu->aboutToShow();
    auto *lock = menuAction(menu, "footprintMenuRows");
    ASSERT_TRUE(lock && lock->menu());
    EXPECT_TRUE(menuAction(lock->menu(), "footprintMenuSaved")->isChecked());
    EXPECT_TRUE(lock->text().contains("0.01 x1M"));
    EXPECT_EQ(chart->agentPort().footprintSettings()["footprintRowStep"], 1e-8);
}

#include "mainwindow/AgentApiFacade.hpp"
#include "mainwindow/SymbolSwitchController.hpp"
TEST(FootprintKnobs, KeyboardLockAndApiShareTheDrawnIntervalAcrossRestartAndPause) {
    struct FootprintChart final : UnifiedGridRenderer {
        std::unique_ptr<QSGNode> root;
        void sync() { root.reset(updatePaintNode(root.release(), nullptr)); }
    };
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    RemoteGridDataSource source("127.0.0.1", "1");
    QQuickWindow window;
    QQuickWindow original;
    FootprintChart renderer;
    renderer.setParentItem(original.contentItem());
    HeaderStripModel header;
    HeatmapChartControls controls(&model);
    controls.setHeader(&header);
    controls.setRenderer(&renderer);
    renderer.setSize({224, 400});
    renderer.setActiveSymbol("BTC-USD");
    renderer.view()->setTimeframe(1000);
    renderer.view()->setAutoPriceScale(false);
    renderer.view()->setViewport(100000, 102000, 90, 110);
    renderer.layers()->setFootprintEnabled(true);
    renderer.layers()->setHeatmapEnabled(false);
    const auto port = renderer.agentPort();
    port.bindFlowSource(source);
    const auto send = [&](uint32_t revision, int native) {
        auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
        batch->symbol = "BTC-USD"; batch->timeframeMs = 1000;
        auto& record = batch->bars.emplace_back();
        record.revision = revision;
        auto& bar = record.bar;
        bar.startMs = 100000; bar.timeframeMs = 1000; bar.count = 1;
        bar.baseScale = bar.priceScale = bar.quoteScale = 1;
        bar.lowRow = 100 / native; bar.nativeTick = native;
        bar.buyVol = bar.baseVolume = bar.delta = bar.maxRowVol = 30;
        bar.rows = {{0, 0, 30}};
        FlowDataSourceTest::deliver(source, batch);
    };
    renderer.sync();
    send(1, 5);
    controls.syncNow();
    ASSERT_TRUE(header.footprintMenuTip().contains("Waiting"));
    // The first sync may happen in a different window after reparenting.
    renderer.setParentItem(window.contentItem());
    // The GUI can read a pending publication before the render thread has
    // taken it. A quiet chart may have no more trades or camera changes.
    const auto draw = [&] {
        renderer.sync();
        emit window.afterSynchronizing();
        QCoreApplication::sendPostedEvents(&controls, QEvent::MetaCall);
    };
    const auto syncAfterControls = [&] { controls.syncNow(); draw(); };
    // Move price without changing the row interval or candle coverage. The
    // header reads before the feed timer fires, then the window draws twice.
    // No trade, menu open or second controls sync should be needed.
    const auto movePrice = [&](double low) {
        const auto revision = renderer.footprintPresentation()->coverage.revision;
        const auto previous = header.footprintStatus();
        renderer.view()->setViewport(100000, 102000, low, low + 20);
        draw();
        controls.syncNow();
        ASSERT_TRUE(port.footprintRows().reason().contains("Waiting"));
        EXPECT_EQ(header.footprintStatus(), previous) << "Panning should not flash Loading in the key";
        draw();
        draw();
        ASSERT_TRUE(QTest::qWaitFor([&] { draw(); return port.footprintRows().reason().isEmpty(); }, kHangMs));
        EXPECT_EQ(renderer.footprintPresentation()->coverage.revision, revision);
        EXPECT_FALSE(header.footprintMenuTip().contains("Waiting"));
    };
    ASSERT_TRUE(QTest::qWaitFor([&] { syncAfterControls(); return port.footprintRows().rows.canLock(); }, kHangMs))
        << qPrintable(port.footprintRows().reason());
    EXPECT_FALSE(header.footprintMenuTip().contains("Waiting"));
    ASSERT_NO_FATAL_FAILURE(movePrice(91));
    const auto shown = port.footprintRows();
    ASSERT_EQ(shown.rows.step, (chart::FootprintStep{5, 1}));
    const auto version = renderer.getViewState()->getViewportVersion();
    const auto before = renderer.currentFrameContext().raster;
    const auto lock = QJsonObject{{"footprintRowMode", "fixed"}};
    SymbolSwitchController symbols{SymbolSwitchController::Sink{}};
    QString active = "BTC-USD";
    AgentApiFacade::Context context;
    context.renderer = [&] { return &renderer; };
    context.currentSymbol = [&] { return active; };
    context.connected = context.serverConfigReady = [] { return false; };
    context.symbolSwitch = [&] { return &symbols; };
    context.heatmapSettings = [&] { return &model; };
    context.heatmapDock = [] { return nullptr; };
    context.candlesEnabled = [] { return std::optional<bool>{}; };
    context.setLayerEnabled = [&](const QString& key, bool enabled) {
        EXPECT_NE(key, "footprintRowMode");
        renderer.layers()->setLayerEnabled(key.toStdString(), enabled);
    };
    AgentApiFacade api(std::move(context));
    const auto post = [&](const char* body) {
        const auto request = AgentApi::validateControl({"POST", "/api/v1/layers", {}, body}, std::nullopt);
        EXPECT_EQ(request.status, 200);
        return api.agentApiApplyControl("layers", request.body);
    };
    active = "ETH-USD"; // the selected symbol and rendered chart disagree during a switch
    EXPECT_EQ(post(R"({"footprintRowMode":"fixed","footprint":false,"footprintNumbers":false})").status, 422);
    EXPECT_TRUE(renderer.layers()->footprintEnabled());
    active = "BTC-USD";
    EXPECT_FALSE(port.applyFootprintPatch(model, {{"footprintRowMode", "fixed"}, {"footprintNumbers", 0}}).isEmpty());
    EXPECT_FALSE(port.footprintRows().rows.fixed);
    EXPECT_EQ(t.store.loadFootprintRows("main", "BTC-USD", 1000), chart::FootprintStep{});
    EXPECT_TRUE(t.reload().footprintNumbers);
    EXPECT_EQ(post(R"({"footprintNumbers":true})").status, 200);
    header.openMenu("footprint", nullptr);
    auto* menu = header.footprintMenu();
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs));
    auto* action = menuAction(menu, "footprintMenuRows");
    ASSERT_TRUE(action && action->isEnabled() && !action->isChecked());
    EXPECT_EQ(headerMenuValue(action), "Adaptive · $5");
    menu->setActiveAction(action);
    QTest::keyClick(menu, Qt::Key_Right);
    auto *steps = action->menu();
    ASSERT_TRUE(steps);
    ASSERT_TRUE(QTest::qWaitFor([&] { return steps->isVisible(); }, kHangMs));
    auto *adaptive = menuAction(steps, "footprintMenuAdaptive");
    auto *first = menuAction(steps, "footprintMenuManual");
    ASSERT_TRUE(adaptive && first);
    EXPECT_TRUE(adaptive->isChecked());
    EXPECT_EQ(adaptive->actionGroup(), first->actionGroup());
    EXPECT_EQ(headerMenuLabel(first), "$5") << "Do not offer $1 for $5 source trades";
    const auto shotDir = qEnvironmentVariable("SENTINEL_HEADER_SHOT_DIR");
    if (!shotDir.isEmpty()) {
        EXPECT_TRUE(menu->grab().save(QDir(shotDir).filePath("footprint-parent.png")));
        EXPECT_TRUE(steps->grab().save(QDir(shotDir).filePath("footprint-prices.png")));
    }
    steps->setActiveAction(adaptive);
    QTest::keyClick(steps, Qt::Key_Down);
    ASSERT_EQ(steps->activeAction(), first);
    QTest::keyClick(steps, Qt::Key_Return);
    ASSERT_TRUE(port.footprintRows().rows.fixed);
    EXPECT_EQ(renderer.footprintPresentation()->coverage.barCount, 0);
    EXPECT_TRUE(port.footprintSettings()["footprintRowReason"].toString().contains("Waiting"));
    ASSERT_TRUE(QTest::qWaitFor([&] { syncAfterControls(); return port.footprintRows().reason().isEmpty(); }, kHangMs));
    EXPECT_TRUE(header.footprintMenuTip().contains("Manual rows at $5"));
    EXPECT_FALSE(header.footprintMenuTip().contains("Waiting"));
    EXPECT_EQ(renderer.getViewState()->getViewportVersion(), version);
    EXPECT_EQ(renderer.currentFrameContext().raster.tick, before.tick);
    EXPECT_EQ(renderer.currentFrameContext().raster.tickSupplied, before.tickSupplied);
    EXPECT_EQ(renderer.currentFrameContext().raster.drawnMinPrice, before.drawnMinPrice);
    EXPECT_TRUE(model.manualTicks().entries().empty());
    ASSERT_NO_FATAL_FAILURE(movePrice(90));
    EXPECT_TRUE(header.footprintMenuTip().contains("Manual rows at $5"));
    t.settings.sync();
    QSettings again(t.path, QSettings::IniFormat);
    HeatmapSettingsStore store(again);
    HeatmapSettingsModel restarted(store, "main", t.config);
    UnifiedGridRenderer other;
    other.setActiveSymbol("BTC-USD");
    other.view()->setTimeframe(1000);
    HeatmapChartControls restored(&restarted);
    restored.setRenderer(&other);
    EXPECT_TRUE(other.agentPort().footprintRows().rows.fixed);
    EXPECT_EQ(other.agentPort().footprintRows().rows.step, shown.rows.step);
    HeatmapSettingsModel second(store, "second", t.config);
    HeatmapChartControls separate(&second);
    restored.setRenderer(nullptr);
    separate.setRenderer(&other);
    EXPECT_FALSE(other.agentPort().footprintRows().rows.fixed);
    send(2, 2);
    ASSERT_TRUE(QTest::qWaitFor([&] { syncAfterControls(); return port.footprintRows().rows.paused(); }, kHangMs));
    EXPECT_TRUE(header.footprintMenuTip().contains(port.footprintRows().reason()));
    EXPECT_EQ(port.footprintSettings()["footprintRowStep"], 5);
    EXPECT_TRUE(port.footprintSettings()["footprintRowReason"].toString().contains("Adaptive"));
    emit menu->aboutToShow();
    EXPECT_TRUE(action->isEnabled());
    ASSERT_TRUE(menuAction(steps, "footprintMenuSaved"));
    EXPECT_TRUE(menuAction(steps, "footprintMenuSaved")->isChecked());
    EXPECT_TRUE(action->text().contains("Grid mismatch"));
    EXPECT_TRUE(action->toolTip().contains("Rows do not align. Use Adaptive"));
    EXPECT_TRUE(header.footprintMenuTip().contains("Manual rows at $5"));
    const auto held = post(R"({"footprintRowMode":"fixed"})");
    ASSERT_EQ(held.status, 200) << "repeated fixed cannot recapture";
    EXPECT_EQ(held.data["layers"].toObject().value("footprintRowStep"), 5);
    const auto released = post(R"({"footprintRowMode":"auto"})");
    ASSERT_EQ(released.status, 200);
    EXPECT_EQ(released.data["layers"].toObject().value("footprintRowMode"), "auto");
    EXPECT_FALSE(port.footprintRows().rows.fixed);
    ASSERT_TRUE(QTest::qWaitFor([&] { syncAfterControls(); return port.footprintRows().rows.canLock(); }, kHangMs));
    EXPECT_FALSE(header.footprintMenuTip().contains("Waiting"));
    EXPECT_FALSE(header.footprintMenuTip().contains("Manual rows"));
    EXPECT_FALSE(port.applyFootprintPatch(model, lock, &shown).isEmpty()) << "the old command is stale";
    EXPECT_EQ(post(R"({"footprintRowMode":"fixed","footprintNumbers":false})").status, 200);
    EXPECT_FALSE(t.reload().footprintNumbers);
    EXPECT_FALSE(renderer.layers()->footprintNumbers());
    EXPECT_EQ(api.agentApiStateSnapshot().footprintSettings["footprintRowMode"], "fixed");
    EXPECT_EQ(t.store.loadFootprintRows("main", "BTC-USD", 1000), (chart::FootprintStep{2, 1}));
    // An open menu owns its selection. If new data arrives, update the
    // passive tooltip when the menu closes, even without another trade.
    header.openMenu("footprint", nullptr);
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs));
    const auto shownOption = action->text();
    send(3, 5);
    ASSERT_TRUE(QTest::qWaitFor([&] { syncAfterControls(); return port.footprintRows().rows.paused(); }, kHangMs));
    EXPECT_EQ(action->text(), shownOption);
    menu->hide();
    QCoreApplication::sendPostedEvents(&controls, QEvent::MetaCall);
    EXPECT_TRUE(header.footprintMenuTip().contains(port.footprintRows().reason()));
    // Manual prices are exact steps, independent of what Adaptive drew and of heatmap memory.
    ASSERT_EQ(post(R"({"footprintRowMode":"auto"})").status, 200);
    send(4, 1);
    ASSERT_TRUE(QTest::qWaitFor([&] { syncAfterControls(); return port.footprintRows().rows.canLock(); }, kHangMs));
    emit menu->aboutToShow();
    first = menuAction(steps, "footprintMenuManual");
    ASSERT_TRUE(first);
    ASSERT_EQ(headerMenuLabel(first), "$1");
    auto *secondPrice = menuAction(steps, "footprintMenuManual", 1);
    ASSERT_TRUE(secondPrice);
    EXPECT_EQ(headerMenuLabel(secondPrice), "$2");
    secondPrice->trigger();
    EXPECT_EQ(port.footprintSettings()["footprintRowStep"], 2);
    ASSERT_TRUE(QTest::qWaitFor([&] { syncAfterControls(); return port.footprintRows().reason().isEmpty(); }, kHangMs));
    emit menu->aboutToShow();
    EXPECT_TRUE(menuAction(steps, "footprintMenuManual", 1)->isChecked());
    menuAction(steps, "footprintMenuManual")->trigger();
    ASSERT_TRUE(QTest::qWaitFor([&] { syncAfterControls(); return port.footprintRows().reason().isEmpty(); }, kHangMs));
    EXPECT_TRUE(port.footprintRows().rows.fixed);
    EXPECT_EQ(port.footprintSettings()["footprintRowStep"], 1);
    EXPECT_EQ(t.store.loadFootprintRows("main", "BTC-USD", 1000), (chart::FootprintStep{1, 1}));
    EXPECT_TRUE(header.footprintStatus().contains("$1/row · Manual"));
    EXPECT_TRUE(model.manualTicks().entries().empty());
    EXPECT_EQ(renderer.currentFrameContext().raster.tick, before.tick);
    const auto manualOne = port.footprintRows();
    EXPECT_FALSE(port.selectFootprintStep(model, manualOne, {1, 2}).isEmpty());
    EXPECT_EQ(port.footprintRows().rows.step, manualOne.rows.step);
    // A saved lock remains releasable by itself on a candles-only instrument.
    active = "EQ:AAPL";
    ASSERT_TRUE(t.store.saveFootprintRows("main", active, 14400000, {1, 4}));
    renderer.layers()->setFootprintEnabled(false);
    renderer.setActiveSymbol(active);
    renderer.view()->setTimeframe(14400000);
    ASSERT_TRUE(port.footprintRows().rows.fixed);
    EXPECT_EQ(post(R"({"footprintRowMode":"auto","footprint":true})").status, 422);
    EXPECT_TRUE(port.footprintRows().rows.fixed);
    EXPECT_EQ(post(R"({"footprintRowMode":"auto"})").status, 200);
    EXPECT_FALSE(port.footprintRows().rows.fixed);
    EXPECT_EQ(post(R"({"footprintRowMode":"fixed"})").status, 422);
}
TEST(FootprintFlowFeed, RebinsCachedRowsWhenTheNativeGridTickSourceOrTimeframeChanges) {
    chart::FootprintCellsLayer layer;
    chart::FlowFeed feed(layer.mailbox());
    MappingFrameContext frame;
    QString symbol = "BTC-USD";
    feed.setPorts({[&] { return frame; }, [&] { return symbol; }, [] {}});
    feed.setEnabled(true);
    const auto deliver = [&](int64_t tf, double step, int volume) {
        auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
        batch->symbol = symbol; batch->timeframeMs = tf;
        auto& bar = batch->bars.emplace_back().bar;
        bar.timeframeMs = tf; bar.nativeTick = step; bar.priceScale = 100;
        bar.baseScale = 1; bar.lowRow = int64_t(100 / step);
        bar.buyVol = volume; bar.rows = {{0, 0, volume}};
        feed.receive(batch);
    };
    auto current = std::make_unique<chart::FlowSnapshot>();
    const auto publish = [&](int64_t tf, int height, double tick, int band, int volume) {
        frame.activeTimeframeMs = tf;
        frame.raster = chart_raster::computeRaster({0, tf, 92, 108, {}, double(tf), tick, 50, double(height)}, {});
        feed.onFrameChanged();
        feed.publishRows();
        ASSERT_TRUE(layer.mailbox().take(current));
        ASSERT_TRUE(current->valid);
        EXPECT_EQ(current->timeframeMs, tf);
        EXPECT_EQ(current->tick, frame.raster.tick);
        EXPECT_EQ(current->bandRows, band);
        ASSERT_EQ(current->cellCount, 1);
        EXPECT_EQ(current->cells[0].askVol, volume);
    };
    deliver(1000, .25, 10);
    deliver(60000, 1, 20);
    publish(1000, 60, 0, 7, 10);
    publish(1000, 64, 0, 7, 10); // held through a zoom on the same native grid
    publish(1000, 64, .25, 6, 10); // same camera and row prices, newly supplied tick
    publish(1000, 64, 0, 6, 10);
    deliver(1000, .5, 30);
    publish(1000, 64, 0, 3, 30);
    publish(60000, 64, 0, 2, 20);
    publish(1000, 64, 0, 3, 30);
    symbol = "ETH-USD";
    feed.onFrameChanged();
    ASSERT_TRUE(layer.mailbox().take(current));
    EXPECT_FALSE(current->valid);
    EXPECT_EQ(current->rowPrice(), 0);
    EXPECT_EQ(current->maxRowVolume, 0);
    EXPECT_EQ(current->bandRows, 1);
    EXPECT_EQ(layer.presentation().coverage.barCount, 0);
    feed.publishRows();
    ASSERT_TRUE(layer.mailbox().take(current));
    EXPECT_FALSE(current->valid);
    EXPECT_EQ(current->windowState, chart::FlowSnapshot::WindowState::Loading);
    EXPECT_EQ(current->tick, frame.raster.tick);
    EXPECT_FALSE(current->tickSupplied);
    EXPECT_EQ(current->rowPrice(), 0);
    EXPECT_EQ(current->cellCount, 0);
    deliver(1000, 2, 40);
    publish(1000, 64, 0, 1, 40);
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
    ASSERT_TRUE(QQmlProperty::write(layers, "footprintFill", "length"));
    ASSERT_TRUE(QQmlProperty::write(layers, "footprintIntensity", "window"));
    ASSERT_TRUE(QQmlProperty::write(layers, "footprintNumbers", false));
    ASSERT_TRUE(QQmlProperty::write(layers, "footprintCandle", "full"));
    controls.syncNow();
    const auto saved = store.reload();
    EXPECT_EQ(saved.footprintFill, "length");
    EXPECT_EQ(saved.footprintIntensity, "window");
    EXPECT_FALSE(saved.footprintNumbers); EXPECT_EQ(saved.footprintCandle, "full");
    HeatmapSettingsModel restarted(store.store, "main", store.config);
    UnifiedGridRenderer second;
    HeatmapChartControls restored(&restarted); restored.setRenderer(&second);
    EXPECT_EQ(second.agentPort().footprintSettings(), renderer.agentPort().footprintSettings());
    EXPECT_EQ(second.footprintPresentation()->fill, chart::FootprintFill::Length);
    ASSERT_TRUE(model.apply({{"footprintFill", "both"}, {"footprintIntensity", "bar"}}, false).isEmpty());
    controls.syncNow();
    EXPECT_EQ(layers->footprintFill(), "both"); EXPECT_EQ(store.reload().footprintFill, "length");
    EXPECT_EQ(layers->footprintIntensity(), "bar"); EXPECT_EQ(store.reload().footprintIntensity, "window");
    ASSERT_TRUE(QQmlProperty::write(layers, "footprintFill", "both"));
    EXPECT_EQ(store.reload().footprintFill, "both");
    ASSERT_TRUE(QQmlProperty::write(layers, "footprintIntensity", "bar"));
    EXPECT_EQ(store.reload().footprintIntensity, "bar") << "an explicit QML write persists even the process-only current value";
}

TEST(FootprintFlowFeed, PublicationWakesCandlesOnCoverageTransitionsIncludingReenable) {
    UnifiedGridRenderer renderer;
    renderer.view()->controller().session().setSymbol("BTC-USD");
    renderer.view()->controller().session().timeframeMs = 1000;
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
    renderer.view()->controller().session().timeframeMs = 1000;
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
    const QJsonObject patch{{"cvdStripPx", 128}, {"cvdReset", "session"}, {"cvdStyle", "line"}, {"cvdFillAnchor", "none"}};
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
    layer.presentation().reset = chart::CvdReset::Day;
    chart::CvdFeed feed(layer.mailbox(), layer.presentation());
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    frame.raster = chart_raster::computeRaster({1000, 2000, 95, 105, {}, 1000, 1, 10, 20, 1}, {});
    QString symbol = "BTC-USD";
    feed.setPorts({[&] { return frame; }, [&] { return symbol; }, [] { return SessionCalendar::Unit::Day; }, [] {}});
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
                                R"({"flowFooter":false,"cvdStripPx":0,"cvdReset":"day","cvdStyle":"line","cvdFillAnchor":"none"})",
                                R"({"cvdReset":"week"})",
                                R"({"cvdStripPx":64,"cvdReset":"session","cvdStyle":"area","cvdFillAnchor":"auto"})"}) {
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
    layer.presentation().reset = chart::CvdReset::Day;
    chart::CvdFeed feed(layer.mailbox(), layer.presentation());
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000; frame.raster.valid = true;
    frame.raster.drawnStartMs = 1000; frame.raster.drawnEndMs = 2000;
    feed.setPorts({[&] { return frame; }, [] { return QStringLiteral("BTC-USD"); }, [] { return SessionCalendar::Unit::Day; }, [] {}});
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

TEST(CvdKnobs, RemovedResetIsRejectedByQmlAndIgnoredOnLoad) {
    TempStore store;
    EXPECT_EQ(store.reload().cvdReset, "visible");
    for (const auto* removed : {"utcDay", "tpoSession", "none"}) {
        store.settings.setValue("heatmap/main/cvdReset", removed);
        EXPECT_EQ(store.reload().cvdReset, "visible");
        store.settings.setValue("layouts/lab/heatmap/main/cvdReset", removed);
        EXPECT_EQ(store.store.restoreLayout("lab", "main", store.config).cvdReset, "visible");
    }
    HeatmapSettingsModel model(store.store, "main", store.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    EXPECT_EQ(renderer.layers()->cvdReset(), "visible");
    ASSERT_TRUE(QQmlProperty::write(renderer.layers(), "cvdReset", "week")); controls.syncNow();
    for (const auto* removed : {"utcDay", "tpoSession", "none"}) {
        ASSERT_TRUE(QQmlProperty::write(renderer.layers(), "cvdReset", removed)); controls.syncNow();
        EXPECT_EQ(renderer.layers()->cvdReset(), "week"); EXPECT_EQ(store.reload().cvdReset, "week");
    }
}

TEST(FlowFooterKnob, QmlPersistsAgentPatchIsReportedAndRestoreKeepsIt) {
    TempStore store;
    HeatmapSettingsModel model(store.store, "main", store.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    EXPECT_FALSE(renderer.layers()->flowFooter()); EXPECT_FALSE(store.reload().flowFooter);
    ASSERT_TRUE(QQmlProperty::write(renderer.layers(), "flowFooter", true)); controls.syncNow();
    EXPECT_TRUE(store.reload().flowFooter);
    EXPECT_EQ(renderer.layers()->footerMode(), "exact");
    ASSERT_TRUE(QQmlProperty::write(renderer.layers(), "footerMode", "adaptive"));
    EXPECT_EQ(renderer.agentPort().footprintSettings()["flowFooter"], true);
    ASSERT_TRUE(model.apply(ChartAgentPort::footprintPatch({{"flowFooter", false}}), false).isEmpty()); controls.syncNow();
    EXPECT_FALSE(renderer.layers()->flowFooter()); EXPECT_TRUE(store.reload().flowFooter);
    HeatmapSettingsModel restarted(store.store, "main", store.config);
    UnifiedGridRenderer second;
    HeatmapChartControls restored(&restarted); restored.setRenderer(&second);
    EXPECT_TRUE(second.layers()->flowFooter());
    EXPECT_EQ(renderer.layers()->footerMode(), "adaptive");
    EXPECT_EQ(second.layers()->footerMode(), "adaptive");
}

TEST(FlowFooterKnob, FooterAloneExtendsHistoryAndResetChangesRequestHistory) {
    const auto before = DisplayTime::instance().zoneId();
    const auto cleanup = qScopeGuard([&] { DisplayTime::instance().setZone(before); });
    DisplayTime::instance().setZone("UTC");
    UnifiedGridRenderer renderer;
    auto* visibility = renderer.layers();
    QSignalSpy history(visibility, &chart::LayerVisibility::cvdHistoryChanged);
    visibility->setCvdReset("day");
    EXPECT_EQ(renderer.agentPort().cvdHistoryAnchor(3600000, 1000), -1);
    visibility->setFlowFooter(true);
    EXPECT_EQ(history.count(), 1);
    EXPECT_EQ(renderer.agentPort().cvdHistoryAnchor(3600000, 1000), 0);
    visibility->setCvdReset("session"); EXPECT_EQ(history.count(), 2);
    visibility->refreshCvdSessionHistory(); EXPECT_EQ(history.count(), 3);
    visibility->setFlowFooter(false);
    EXPECT_EQ(renderer.agentPort().cvdHistoryAnchor(3600000, 1000), -1);
}

TEST(ChartPaneLayout, OptionalVolumeHeightSurvivesPassiveResizingWithCvd) {
    QQmlEngine engine;
    engine.addImportPath("qrc:/qt/qml");
    QQmlComponent component(&engine);
    component.setData("import Sentinel.Charts\nPaneLayoutQml { cvdHeight: 96; footerEnabled: true }", QUrl());
    ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
    std::unique_ptr<QObject> layout(component.create());
    ASSERT_TRUE(layout);
    auto px = [&](const char* field) { return layout->property(field).toDouble(); };
    ASSERT_TRUE(layout->setProperty("availableHeight", 320));
    EXPECT_EQ(px("priceHeight"), 167);
    ASSERT_TRUE(layout->setProperty("volumeHeight", 64));
    for (double height : {320., 130., 80., 0., 320.}) {
        ASSERT_TRUE(layout->setProperty("availableHeight", height));
        EXPECT_EQ(px("volumeHeight"), 64);
        EXPECT_EQ(px("cvdHeight"), 96);
        EXPECT_EQ(px("footerHeight"), height == 320 ? 55 : 0);
        EXPECT_EQ(px("actualVolumeHeight"), height == 320 ? 64 : height == 130 ? 24 : 0);
        EXPECT_EQ(px("actualCvdHeight"), height == 320 ? 96 : height == 130 ? 24 : 0);
        if (height >= 130) EXPECT_EQ(px("volumeTop") + px("actualVolumeHeight") + 1, px("cvdTop"));
    }
    ASSERT_TRUE(layout->setProperty("volumeHeight", 0));
    EXPECT_EQ(px("priceHeight"), 167);
    EXPECT_EQ(px("actualVolumeHeight"), 0);
}

// A pane's height can change the price column and with it the plot's width. That width moves the
// handles only: the heights are not announced again, and a divider drag goes on.
TEST(ChartPaneLayout, AWidthChangeLeavesTheHeightsAndADividerDragAlone) {
    QWindow window;
    chart::PaneLayoutQml layout;
    layout.setAvailableWidth(600);
    layout.setAvailableHeight(320);
    layout.setCvdHeight(96);
    layout.setVolumeHeight(64);
    int heights = 0, handles = 0;
    QObject::connect(&layout, &chart::PaneLayoutQml::changed, [&] { ++heights; });
    QObject::connect(&layout, &chart::PaneLayoutQml::handlesChanged, [&] { ++handles; });
    const double price = layout.priceHeight();
    layout.setAvailableWidth(590);
    EXPECT_EQ(heights, 0);
    EXPECT_EQ(handles, 1);
    EXPECT_EQ(layout.volumeHandle().width(), 590);
    EXPECT_EQ(layout.cvdHandle().width(), 590);

    const double y = layout.volumeHandle().center().y();
    ASSERT_TRUE(layout.beginResize(y, &window));
    layout.resizeTo(y - 10);
    EXPECT_EQ(layout.priceHeight(), price - 10);
    layout.setAvailableWidth(600);
    EXPECT_EQ(layout.priceHeight(), price - 10) << "the drag keeps its preview";
    layout.resizeTo(y - 20);
    EXPECT_EQ(layout.priceHeight(), price - 20) << "and its grab";
    layout.cancelResize();
    EXPECT_EQ(layout.priceHeight(), price);
}

TEST(ChartPaneLayout, ProductionSceneSizesPriceOverlaysAndFitToPricePaneOnly) {
    QQmlEngine engine;
    engine.addImportPath("qrc:/qt/qml");
    engine.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject*>(nullptr));
    engine.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject*>(nullptr));
    QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
    std::unique_ptr<QObject> shell(component.create());
    ASSERT_TRUE(shell);
    shell->setProperty("width", 960); shell->setProperty("height", 640);
    auto* renderer = shell->findChild<UnifiedGridRenderer*>(); ASSERT_TRUE(renderer);
    auto* priceAxis = shell->findChild<QQuickItem*>("priceAxisChrome"); ASSERT_TRUE(priceAxis);
    auto* cvd = shell->findChild<QQuickItem*>("cvdPane"); ASSERT_TRUE(cvd);
    auto* footer = shell->findChild<QQuickItem*>("flowFooterPane"); ASSERT_TRUE(footer);
    auto* time = shell->findChild<QQuickItem*>("timeAxisText"); ASSERT_TRUE(time);
    renderer->layers()->setCvdStripPx(96); renderer->layers()->setFlowFooter(true);
    QCoreApplication::processEvents();
    EXPECT_EQ(cvd->height(), 96);
    EXPECT_EQ(renderer->layers()->footerMode(), "exact");
    EXPECT_EQ(footer->height(), chart::FlowFooterLayout::cellsHeight);
    const auto cellsPrice = renderer->height();
    renderer->layers()->setFooterMode("adaptive");
    EXPECT_EQ(footer->height(), chart::FlowFooterLayout::height);
    EXPECT_EQ(renderer->height(), cellsPrice + chart::FlowFooterLayout::readoutHeight);
    renderer->layers()->setFooterMode("exact");
    EXPECT_EQ(renderer->height(), cellsPrice);
    EXPECT_EQ(footer->y(), renderer->height() + 1);
    EXPECT_EQ(cvd->y(), footer->y() + footer->height() + 1);
    EXPECT_EQ(time->y(), cvd->y() + cvd->height());
    EXPECT_EQ(priceAxis->height(), renderer->height());
    for (auto* overlay : renderer->findChildren<CandlestickOverlayItem*>()) EXPECT_EQ(overlay->size(), renderer->size());
    auto* bubbles = shell->findChild<QQuickItem*>("tradeBubbleOverlay"); ASSERT_TRUE(bubbles);
    EXPECT_EQ(bubbles->size(), renderer->size());
    CandleSeriesBuffer buffer;
    renderer->setActiveSymbol("PANE-TEST"); renderer->view()->setTimeframe(1000);
    buffer.applyHistory("PANE-TEST", 1000, {{1000, 2000, 100, 110, 90, 100, 1}});
    renderer->setCandleBuffer(&buffer);
    renderer->onViewChanged(1000, 3000, 80, 120);
    renderer->view()->fitPriceToData();
    const auto camera = renderer->rasterCameraNow();
    ASSERT_TRUE(camera.valid);
    const double centre = (camera.yDev(90) + camera.yDev(110)) / (2 * camera.dpr);
    EXPECT_NEAR(centre, renderer->height() * .5, 1.0);
    EXPECT_LT(centre, time->y() * .5 - 50) << "W-0244: fitting must not centre across indicator panes";
    renderer->setCandleBuffer(nullptr);
    renderer->layers()->setLadderEnabled(true);
    EXPECT_EQ(time->width(), renderer->width());
    auto* chrome = shell->findChild<QQuickItem*>("indicatorAxisChrome"); ASSERT_TRUE(chrome);
    EXPECT_EQ(chrome->property("color"), priceAxis->property("color"));
    EXPECT_EQ(chrome->y(), priceAxis->height());
    EXPECT_EQ(chrome->y() + chrome->height(), time->y());
    int visibleDividers = 0;
    for (auto* divider : shell->findChildren<QQuickItem*>("flowFooterDivider"))
        visibleDividers += divider->isVisible();
    EXPECT_EQ(visibleDividers, 1);
    auto* divider = shell->findChild<QQuickItem*>("flowFooterDivider"); ASSERT_TRUE(divider);
    EXPECT_EQ(divider->width(), footer->width()) << "continue through the right value axis";
    EXPECT_GT(divider->width(), renderer->width());
    EXPECT_EQ(divider->height(), 2);
    EXPECT_EQ(divider->y(), footer->y() - 1);
    auto* rsi = shell->findChild<QQuickItem*>("rsiPane"); ASSERT_TRUE(rsi);
    EXPECT_FALSE(rsi->isVisible());
    renderer->layers()->setRsiStripPx(120);
    EXPECT_EQ(cvd->y() + cvd->height() + 1, rsi->y());
    EXPECT_EQ(rsi->y() + rsi->height(), time->y());
    for (auto [rule, pane] : {std::pair{"cvdDivider", cvd}, {"rsiDivider", rsi}, {"paneTimeDivider", time}}) {
        auto* line = shell->findChild<QQuickItem*>(rule);
        ASSERT_TRUE(line && line->isVisible());
        EXPECT_EQ(line->width(), divider->width());
        EXPECT_EQ(line->height(), 2);
        EXPECT_EQ(line->y(), pane->y() - (pane == time ? 0 : 1));
        EXPECT_EQ(line->property("color").value<QColor>(), QColor("#647180"));
    }
    renderer->layers()->setRsiStripPx(0);
    renderer->layers()->setCvdStripPx(0); renderer->layers()->setFlowFooter(false);
    for (const auto* name : {"flowFooterDivider", "cvdDivider", "rsiDivider", "paneTimeDivider"})
        EXPECT_FALSE(shell->findChild<QQuickItem*>(name)->isVisible());
    EXPECT_EQ(cvd->height(), 0);
    EXPECT_EQ(footer->height(), 0);
    EXPECT_EQ(renderer->height(), time->y());
    renderer->layers()->setCvdStripPx(96); renderer->layers()->setFlowFooter(true);
    for (double available : {200., 160., 100., 80., 64., 1., 0.}) {
        shell->setProperty("height", available + time->height());
        EXPECT_EQ(footer->height(), 0);
        EXPECT_GE(renderer->height(), std::min(80.0, available));
        EXPECT_LE(renderer->y() + renderer->height(), time->y());
        EXPECT_LE(cvd->y() + cvd->height(), time->y());
        EXPECT_LE(footer->y() + footer->height(), time->y());
    }
}

TEST(ChartPaneLayout, VolumePlacementSharesPriceWidthAndRestoresAfterCompressionAndEquityMode) {
    QQuickView view;
    view.rootContext()->setContextProperty("uiTheme", nullptr);
    view.rootContext()->setContextProperty("dataSource", nullptr);
    view.setSource(QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_EQ(view.status(), QQuickView::Ready);
    auto *root = view.rootObject();
    root->setSize({960, 640});
    auto *renderer = root->findChild<UnifiedGridRenderer *>();
    auto *volume = root->findChild<QQuickItem *>("volumePane");
    auto *overlay = root->findChild<QQuickItem *>("volumeBarOverlay");
    auto *footer = root->findChild<QQuickItem *>("flowFooterPane");
    auto *cvd = root->findChild<QQuickItem *>("cvdPane");
    auto *time = root->findChild<QQuickItem *>("timeAxisText");
    ASSERT_TRUE(renderer && volume && overlay && footer && cvd && time);
    TempStore t;
    HeatmapSettingsModel model(t.store, "main", t.config);
    HeatmapChartControls controls(&model); controls.setRenderer(renderer);
    ASSERT_TRUE(model.apply({{"flowFooter", true}, {"footerMode", "adaptive"}, {"cvdStripPx", 96}}).isEmpty());
    EXPECT_FALSE(volume->isVisible());
    EXPECT_TRUE(overlay->isVisible());
    const auto price = renderer->height();
    ASSERT_TRUE(model.apply({{"volumePlacement", "pane"}}).isEmpty());
    EXPECT_FALSE(overlay->isVisible());
    EXPECT_TRUE(volume->isVisible());
    EXPECT_TRUE(volume->clip());
    EXPECT_EQ(volume->width() - volume->property("gutterWidth").toDouble(), renderer->width());
    EXPECT_EQ(volume->height(), 64);
    EXPECT_EQ(renderer->height(), price - 65);
    EXPECT_EQ(footer->y(), renderer->height() + 1);
    EXPECT_EQ(volume->y(), footer->y() + 56);
    EXPECT_EQ(cvd->y(), volume->y() + 65);
    EXPECT_EQ(time->y(), cvd->y() + 96);
    for (double h : {297., 130., 82., 0., 298.}) {
        root->setHeight(time->height() + h);
        EXPECT_EQ(footer->height(), h >= 298 ? 55 : 0);
        EXPECT_EQ(volume->height(), h >= 242 ? 64 : h == 130 ? 24 : 0);
        EXPECT_EQ(cvd->height(), h >= 242 ? 96 : h == 130 ? 24 : 0);
        EXPECT_EQ(volume->isVisible(), h > 82);
        EXPECT_FALSE(overlay->isVisible());
        EXPECT_EQ(time->y(), h);
    }
    root->setHeight(640);
    ASSERT_TRUE(root->setProperty("symbol", "EQ:ABC"));
    EXPECT_FALSE(cvd->isVisible());
    EXPECT_FALSE(footer->isVisible());
    EXPECT_EQ(volume->y(), renderer->height() + 1);
    EXPECT_EQ(volume->y() + 64, time->y());
    ASSERT_TRUE(root->setProperty("symbol", "BTC-USD"));
    EXPECT_EQ(renderer->height(), price - 65);
    ASSERT_TRUE(model.apply({{"showVolumeBars", false}}).isEmpty());
    EXPECT_FALSE(volume->isVisible());
    EXPECT_FALSE(overlay->isVisible());
    EXPECT_EQ(renderer->height(), price);
    ASSERT_TRUE(model.apply({{"showVolumeBars", true}, {"volumePlacement", "overlay"}}).isEmpty());
    EXPECT_FALSE(volume->isVisible());
    EXPECT_TRUE(overlay->isVisible());
    EXPECT_EQ(renderer->height(), price);
}

namespace {
struct PaneDragScene {
    QQuickView view;
    TempStore store;
    HeatmapSettingsModel model{store.store, "main", store.config};
    HeatmapChartControls controls{&model};
    QQuickItem *root = nullptr, *footer = nullptr, *volume = nullptr, *cvd = nullptr, *time = nullptr;
    QQuickItem *upper = nullptr, *lower = nullptr;
    UnifiedGridRenderer *renderer = nullptr;

    void load(const QString &placement = "pane") {
        view.rootContext()->setContextProperty("uiTheme", nullptr);
        view.rootContext()->setContextProperty("dataSource", nullptr);
        view.setSource(QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
        ASSERT_EQ(view.status(), QQuickView::Ready);
        view.resize(960, 640);
        root = view.rootObject();
        root->setSize({960, 640});
        renderer = root->findChild<UnifiedGridRenderer *>();
        footer = root->findChild<QQuickItem *>("flowFooterPane");
        volume = root->findChild<QQuickItem *>("volumePane");
        cvd = root->findChild<QQuickItem *>("cvdPane");
        time = root->findChild<QQuickItem *>("timeAxisText");
        upper = root->findChild<QQuickItem *>("volumeResizeHandle");
        lower = root->findChild<QQuickItem *>("cvdResizeHandle");
        ASSERT_TRUE(renderer && footer && volume && cvd && time && upper && lower);
        controls.setRenderer(renderer);
        ASSERT_TRUE(model.apply({{"flowFooter", true}, {"footerMode", "adaptive"},
                                 {"cvdStripPx", 96}, {"volumePlacement", placement}}).isEmpty());
        renderer->view()->setTimeframe(60000);
        renderer->view()->setViewport(1'000'000'000, 1'006'000'000, 100, 200);
    }
    QPoint point(QQuickItem *item, int y) const { return item->mapToScene({370, double(y)}).toPoint(); }
    void press(QPoint at) { QTest::mousePress(&view, Qt::LeftButton, {}, at); }
    void move(QPoint at) { QTest::mouseMove(&view, at); }
    void release(QPoint at) { QTest::mouseRelease(&view, Qt::LeftButton, {}, at); }
    void height(double h) { root->setHeight(time->height() + h); }
    void activate() {
        view.show();
        view.requestActivate();
        ASSERT_TRUE(QTest::qWaitForWindowActive(&view, kHangMs));
    }
    QPoint centre(QQuickItem *item) const { return item->mapToScene(item->boundingRect().center()).toPoint(); }
    QQuickItem *item(const char *name) const { return root->findChild<QQuickItem *>(QLatin1String(name)); }
    void key(Qt::Key key, Qt::KeyboardModifiers modifiers = {}) { QTest::keyClick(&view, key, modifiers); }
    QMenu *menu() const {
        auto *active = qobject_cast<QMenu *>(QApplication::activePopupWidget());
        return active && active->objectName() == "chartPaneMenu" ? active : nullptr;
    }
};
} // namespace

TEST(ChartPaneLayout, VisibleIndicatorsHaveControlsAndAnIndependentValueGutter) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    s.renderer->layers()->showRsi(true);
    for (const auto &name : {"cvd", "rsi", "volume"}) {
        const auto *axis = s.root->findChild<QQuickItem *>(QString(name) + "ValueGutter");
        ASSERT_TRUE(axis) << name;
        EXPECT_TRUE(axis->isVisible());
        EXPECT_EQ(axis->x(), s.renderer->width());
    }
    for (const auto &name : {"cvd", "rsi", "volume", "flowFooter"}) {
        const auto *actions = s.root->findChild<QQuickItem *>(QString(name) + "PaneActions");
        ASSERT_TRUE(actions) << name;
        EXPECT_TRUE(actions->isVisible());
        const auto *menu = s.root->findChild<QQuickItem *>(QString(name) + "PaneMenu");
        ASSERT_TRUE(menu) << name;
        EXPECT_EQ(menu->property("color").value<QColor>().alpha(), 0) << "resting controls must leave the latest data visible";
    }
    EXPECT_FALSE(s.root->findChild<QQuickItem *>("flowFooterValueGutter"));
}

TEST(ChartPaneLayout, PaneKeysMoveSizeMaximizeAndRestoreWithoutMovingTimeOrResettingHistory) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    s.renderer->layers()->showRsi(true);
    ASSERT_NO_FATAL_FAILURE(s.activate());
    auto *tools = s.item("cvdPaneActions");
    auto *rsi = s.item("rsiPane");
    ASSERT_TRUE(tools && rsi);
    tools->forceActiveFocus(Qt::TabFocusReason);
    ASSERT_TRUE(tools->hasActiveFocus());
    const auto start = s.renderer->view()->getVisibleTimeStart(), end = s.renderer->view()->getVisibleTimeEnd();
    QSignalSpy history(s.renderer->layers(), &chart::LayerVisibility::cvdHistoryChanged);
    QSignalSpy changes(&s.model, &HeatmapSettingsModel::changed);
    s.key(Qt::Key_Up);
    EXPECT_EQ(s.store.reload().paneOrder, "cvd,volume,rsi");
    EXPECT_EQ(s.cvd->y(), s.footer->y() + s.footer->height() + 1);
    EXPECT_EQ(s.volume->y(), s.cvd->y() + 97);
    EXPECT_EQ(s.cvd->height(), 96);
    EXPECT_EQ(s.volume->height(), 64);
    s.key(Qt::Key_Up); // first visible indicator
    EXPECT_EQ(changes.count(), 1);
    s.key(Qt::Key_Up, Qt::ShiftModifier);
    EXPECT_EQ(s.cvd->height(), 104);
    EXPECT_EQ(s.store.reload().cvdStripPx, 104);
    EXPECT_EQ(changes.count(), 2);
    const auto price = s.renderer->height();
    s.key(Qt::Key_M);
    EXPECT_EQ(s.renderer->height(), 80);
    EXPECT_GT(s.cvd->height(), 104);
    EXPECT_EQ(s.cvd->y() + s.cvd->height(), s.time->y());
    EXPECT_FALSE(s.footer->isVisible());
    EXPECT_FALSE(s.volume->isVisible());
    EXPECT_FALSE(rsi->isVisible());
    EXPECT_FALSE(s.lower->isVisible());
    EXPECT_EQ(s.store.reload().cvdStripPx, 104);
    s.key(Qt::Key_Down, Qt::ShiftModifier);
    s.key(Qt::Key_Down);
    s.key(Qt::Key_Escape);
    EXPECT_EQ(s.renderer->height(), price);
    EXPECT_TRUE(s.volume->isVisible() && s.footer->isVisible() && rsi->isVisible());
    EXPECT_EQ(s.cvd->height(), 104);
    EXPECT_EQ(s.volume->height(), 64);
    EXPECT_EQ(changes.count(), 2);
    EXPECT_EQ(history.count(), 0);
    EXPECT_EQ(s.renderer->view()->getVisibleTimeStart(), start);
    EXPECT_EQ(s.renderer->view()->getVisibleTimeEnd(), end);
    s.key(Qt::Key_Escape);
    EXPECT_FALSE(tools->hasActiveFocus());
}

TEST(ChartPaneLayout, EachGearOpensItsOwnSettingsAndMenusUseTheSharedModel) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    s.renderer->layers()->showRsi(true);
    QString section;
    HeatmapChartControls::MenuHooks hooks;
    hooks.openSettings = [&](const QString &tab) { section = tab; };
    s.controls.setMenuHooks(hooks);
    ASSERT_NO_FATAL_FAILURE(s.activate());
    for (const auto *prefix : {"volumePane", "rsiPane", "cvdPane", "flowFooterPane"}) {
        SCOPED_TRACE(prefix);
        auto *menu = s.root->findChild<QQuickItem *>(QString(prefix) + "Menu");
        auto *gear = s.root->findChild<QQuickItem *>(QString(prefix) + "Gear");
        ASSERT_TRUE(menu && gear && menu->isVisible());
        section.clear();
        const auto at = s.centre(menu);
        s.move(at);
        ASSERT_TRUE(QTest::qWaitFor([&] { return gear->isVisible(); }, kHangMs));
        EXPECT_EQ(s.centre(menu), at) << "the menu does not move away from the pointer";
        s.move(s.centre(gear));
        QTest::mouseClick(&s.view, Qt::LeftButton, {}, s.centre(gear));
        EXPECT_EQ(section, QString(prefix) == "volumePane" ? "Volume" : QString(prefix) == "rsiPane" ? "RSI"
                           : QString(prefix) == "cvdPane" ? "CVD" : "Flow footer");
    }
    QTest::mouseClick(&s.view, Qt::RightButton, {}, s.centre(s.footer));
    auto *footerMenu = s.menu();
    ASSERT_TRUE(footerMenu);
    EXPECT_FALSE(footerMenu->findChild<QAction *>("paneResetScale"));
    EXPECT_FALSE(footerMenu->findChild<QAction *>("paneMaximize"));
    EXPECT_TRUE(menuAction(footerMenu, "paneFlowAdaptive")->isChecked());
    menuAction(footerMenu, "paneFlowCells")->trigger();
    closeMenus();
    EXPECT_EQ(s.footer->height(), 72);
    EXPECT_EQ(s.store.reload().footerMode, "exact");
    QTest::mouseClick(&s.view, Qt::LeftButton, {}, s.centre(s.item("volumePaneMenu")));
    auto *volumeMenu = s.menu();
    ASSERT_TRUE(volumeMenu);
    EXPECT_FALSE(menuAction(volumeMenu, "paneMoveUp")->isEnabled());
    EXPECT_TRUE(menuAction(volumeMenu, "paneMoveDown")->isEnabled());
    EXPECT_FALSE(menuAction(volumeMenu, "paneResetScale")->isEnabled());
    menuAction(volumeMenu, "paneOverlay")->trigger();
    closeMenus();
    EXPECT_EQ(s.store.reload().volumePlacement, "overlay");
    EXPECT_TRUE(s.store.reload().showVolumeBars);
    EXPECT_FALSE(s.volume->isVisible());
    EXPECT_TRUE(s.cvd->isVisible());
}

TEST(ChartPaneLayout, KeyboardMenuHidesAndReopensAnIndicatorAtItsSavedHeight) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    ASSERT_TRUE(s.model.apply({{"rsiStripPx", 123}}).isEmpty());
    ASSERT_NO_FATAL_FAILURE(s.activate());
    auto *tools = s.item("rsiPaneActions");
    ASSERT_TRUE(tools);
    tools->forceActiveFocus(Qt::TabFocusReason);
    s.key(Qt::Key_Return);
    auto *menu = s.menu();
    ASSERT_TRUE(menu);
    EXPECT_EQ(menu->activeAction(), menuAction(menu, "paneSettings"));
    menu->setActiveAction(menuAction(menu, "paneHide"));
    QTest::keyClick(menu, Qt::Key_Return);
    closeMenus();
    EXPECT_FALSE(tools->isVisible());
    EXPECT_EQ(s.store.reload().rsiStripPx, 0);
    EXPECT_EQ(s.store.store.hiddenPaneHeights("main").rsi, 123);
    s.controls.setRenderer(nullptr);
    s.renderer->layers()->rememberHeights(0, 0);
    s.controls.setRenderer(s.renderer);
    s.renderer->layers()->showRsi(true);
    EXPECT_TRUE(tools->isVisible());
    EXPECT_EQ(s.item("rsiPane")->height(), 123);
    EXPECT_EQ(s.store.reload().rsiStripPx, 123);
}

TEST(ChartPaneLayout, SavedAxesFollowSymbolAndIntervalWhileResetOnlyTouchesTheFocusedPane) {
    PaneDragScene s;
    using Axis = HeatmapSettingsStore::PaneAxis;
    const HeatmapSettingsStore::ScaleKey rsi{"main", "BTC-USD", 60000, Axis::Rsi};
    const HeatmapSettingsStore::ScaleKey volume{"main", "BTC-USD", 60000, Axis::Volume};
    s.store.store.savePaneScale(rsi, {10, 80});
    s.store.store.savePaneScale(volume, {0, 1.5});
    ASSERT_NO_FATAL_FAILURE(s.load());
    s.renderer->layers()->showRsi(true);
    auto *oscillator = s.item("rsiPane");
    auto *tools = s.item("rsiPaneActions");
    ASSERT_TRUE(oscillator && tools);
    const auto automatic = [](QQuickItem *item) { return item->property("valueAutomatic").toBool(); };
    EXPECT_TRUE(automatic(s.cvd));
    EXPECT_FALSE(automatic(oscillator));
    EXPECT_FALSE(automatic(s.volume));
    s.renderer->view()->setTimeframe(1000);
    EXPECT_TRUE(automatic(oscillator));
    EXPECT_TRUE(automatic(s.volume));
    s.renderer->view()->setTimeframe(60000);
    EXPECT_FALSE(automatic(oscillator));
    EXPECT_FALSE(automatic(s.volume));
    ASSERT_TRUE(s.root->setProperty("symbol", "ETH-USD"));
    EXPECT_TRUE(automatic(oscillator));
    EXPECT_TRUE(automatic(s.volume));
    ASSERT_TRUE(s.root->setProperty("symbol", "BTC-USD"));
    EXPECT_FALSE(automatic(oscillator));
    EXPECT_FALSE(automatic(s.volume));
    ASSERT_NO_FATAL_FAILURE(s.activate());
    tools->forceActiveFocus(Qt::TabFocusReason);
    s.key(Qt::Key_Home);
    EXPECT_TRUE(automatic(oscillator));
    EXPECT_FALSE(automatic(s.volume));
    EXPECT_FALSE(s.store.store.loadPaneScale(rsi).valid());
    EXPECT_EQ(s.store.store.loadPaneScale(volume).max, 1.5);
}

TEST(ChartPaneLayout, MovedRsiResizesItsNewNeighboursAndMaximizePreservesTheirPreferences) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    ASSERT_TRUE(s.model.apply({{"rsiStripPx", 105}, {"paneOrder", "cvd,rsi,volume"}}).isEmpty());
    ASSERT_NO_FATAL_FAILURE(s.activate());
    auto *rsi = s.item("rsiPane");
    auto *maximize = s.item("rsiPaneMaximize");
    auto *menu = s.item("rsiPaneMenu");
    ASSERT_TRUE(rsi && maximize && menu);
    ASSERT_LT(s.cvd->y(), rsi->y());
    ASSERT_LT(rsi->y(), s.volume->y());
    QSignalSpy changes(&s.model, &HeatmapSettingsModel::changed);
    const auto edge = s.point(rsi, 1);
    s.press(edge);
    s.move(edge - QPoint(0, 15));
    EXPECT_EQ(s.cvd->height(), 81);
    EXPECT_EQ(rsi->height(), 120);
    EXPECT_EQ(changes.count(), 0);
    s.release(edge - QPoint(0, 15));
    EXPECT_EQ(changes.count(), 1) << "both sizes are one settings edit";
    EXPECT_EQ(s.store.reload().rsiStripPx, 120);
    EXPECT_EQ(s.store.reload().cvdStripPx, 81);
    EXPECT_EQ(s.store.reload().volumePanePx, 64);
    s.move(s.centre(menu));
    ASSERT_TRUE(QTest::qWaitFor([&] { return maximize->isVisible(); }, kHangMs));
    QTest::mouseClick(&s.view, Qt::LeftButton, {}, s.centre(maximize));
    EXPECT_GT(rsi->height(), 120);
    EXPECT_FALSE(s.cvd->isVisible());
    EXPECT_TRUE(maximize->isVisible());
    s.root->forceActiveFocus();
    s.key(Qt::Key_Escape);
    EXPECT_EQ(rsi->height(), 120);
    EXPECT_EQ(s.cvd->height(), 81);
    s.height(170);
    EXPECT_LT(rsi->height(), 120);
    s.height(640);
    EXPECT_EQ(rsi->height(), 120);
    EXPECT_EQ(s.cvd->height(), 81);
    EXPECT_EQ(changes.count(), 1);
    EXPECT_EQ(s.store.reload().paneOrder, "cvd,rsi,volume");
}

TEST(ChartPaneLayout, DraggingTheFirstIndicatorMovesTheFooterWithoutPanningAndSavesOnlyAtRelease) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load("overlay"));
    auto *renderer = s.renderer;
    const auto start = renderer->view()->getVisibleTimeStart(), end = renderer->view()->getVisibleTimeEnd();
    const double price = renderer->height();
    const auto at = s.point(s.cvd, 1);
    QSignalSpy changes(&s.model, &HeatmapSettingsModel::changed);
    s.press(at);
    EXPECT_FALSE(renderer->getViewState()->isDragging());
    for (int dy : {-9, -17, -26}) {
        s.move(at + QPoint(51, dy));
        EXPECT_EQ(s.cvd->height(), 96 - dy);
        EXPECT_EQ(renderer->height(), price + dy);
        EXPECT_EQ(s.footer->y(), renderer->height() + 1);
        EXPECT_EQ(s.footer->height(), 55);
        EXPECT_EQ(s.footer->y() + 56, s.cvd->y());
        EXPECT_EQ(changes.count(), 0);
        EXPECT_EQ(s.store.reload().cvdStripPx, 96);
    }
    s.release(at + QPoint(51, -26));
    EXPECT_EQ(changes.count(), 1);
    EXPECT_EQ(s.store.reload().cvdStripPx, 122);
    EXPECT_EQ(s.cvd->height(), 122);
    EXPECT_EQ(renderer->view()->getVisibleTimeStart(), start);
    EXPECT_EQ(renderer->view()->getVisibleTimeEnd(), end);
}

TEST(ChartPaneLayout, EachDividerOwnsBothEdgesButPansFromOutsideKeepTheirGrab) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    auto *view = s.renderer->view();
    QSignalSpy changes(&s.model, &HeatmapSettingsModel::changed);
    EXPECT_EQ(s.upper->y(), s.volume->y() - 4);
    EXPECT_EQ(s.lower->y(), s.cvd->y() - 3);
    for (auto *hit : {s.upper, s.lower}) {
        SCOPED_TRACE(hit->objectName().toStdString());
        ASSERT_EQ(hit->height(), 7);
        EXPECT_EQ(hit->width(), s.renderer->width());
        for (int offset : {0, 6, -1, 7}) {
            SCOPED_TRACE(offset);
            const auto start = view->getVisibleTimeStart();
            const auto at = s.point(hit, offset);
            const bool resize = offset == 0 || offset == 6;
            s.press(at);
            EXPECT_EQ(hit->property("pressed").toBool(), resize);
            const auto to = at + QPoint(47, offset <= 0 ? 17 : -17);
            s.move(to);
            if (resize) {
                EXPECT_EQ(view->getVisibleTimeStart(), start);
                EXPECT_NE(s.volume->height(), 64);
                s.move(at);
                s.release(at);
            } else {
                s.release(to);
                EXPECT_NE(view->getVisibleTimeStart(), start);
            }
            EXPECT_EQ(s.volume->height(), 64);
            EXPECT_EQ(s.cvd->height(), 96);
        }
    }
    EXPECT_EQ(changes.count(), 0);
}

TEST(ChartPaneLayout, LowerDividerClampsEachNeighbourReversesImmediatelyAndReleasesOutside) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    s.view.resize(960, 1080);
    s.height(1010);
    ASSERT_TRUE(s.model.apply({{"volumePanePx", 396}, {"cvdStripPx", 395}}).isEmpty());
    const auto price = s.renderer->height();
    const auto start = s.renderer->view()->getVisibleTimeStart();
    const auto at = s.point(s.lower, 3);
    QSignalSpy changes(&s.model, &HeatmapSettingsModel::changed);
    const auto mouse = [&](QEvent::Type type, QPoint pos) {
        QMouseEvent event(type, pos, s.view.mapToGlobal(pos), type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                          type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&s.view, &event);
    };
    mouse(QEvent::MouseButtonPress, at);
    for (const auto [dy, volume] : {std::pair{100, 400}, {99, 399}, {-100, 391}, {-99, 392}}) {
        mouse(QEvent::MouseMove, at + QPoint(53, dy));
        EXPECT_EQ(s.volume->height(), volume);
        EXPECT_EQ(s.cvd->height(), 791 - volume);
        EXPECT_EQ(s.renderer->height(), price);
        EXPECT_EQ(s.footer->height(), 55);
        EXPECT_EQ(s.renderer->view()->getVisibleTimeStart(), start);
        EXPECT_EQ(changes.count(), 0);
    }
    mouse(QEvent::MouseButtonRelease, {1110, at.y() - 98});
    EXPECT_EQ(changes.count(), 1);
    EXPECT_EQ(s.volume->height(), 393);
    EXPECT_EQ(s.cvd->height(), 398);
    EXPECT_EQ(s.store.reload().volumePanePx, 393);
    EXPECT_EQ(s.store.reload().cvdStripPx, 398);
    EXPECT_EQ(s.renderer->view()->getVisibleTimeStart(), start);
    EXPECT_FALSE(s.lower->property("pressed").toBool());
}

TEST(ChartPaneLayout, CompressedNeighboursOnlyPersistAfterANetResize) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    QSignalSpy changes(&s.model, &HeatmapSettingsModel::changed);
    s.height(186);
    ASSERT_EQ(s.renderer->height(), 80);
    ASSERT_EQ(s.volume->height(), 44);
    ASSERT_EQ(s.cvd->height(), 60);
    const auto at = s.point(s.upper, 3);
    for (int dy : {0, -8, 10}) {
        s.press(at);
        s.move(at + QPoint(43, dy));
        if (dy > 0) s.move(at);
        s.release(at + QPoint(43, std::min(0, dy)));
        EXPECT_EQ(s.volume->height(), 44);
        EXPECT_EQ(s.cvd->height(), 60);
    }
    s.press(at);
    s.move(at + QPoint(77, 10));
    EXPECT_EQ(s.volume->height(), 34);
    s.upper->ungrabMouse();
    s.release(at + QPoint(77, 10));
    EXPECT_EQ(s.volume->height(), 44);
    EXPECT_EQ(changes.count(), 0);
    s.height(400);
    EXPECT_EQ(s.volume->height(), 64);
    EXPECT_EQ(s.cvd->height(), 96);
    s.height(186);
    s.press(at);
    const auto to = at + QPoint(81, 10);
    s.move(to);
    EXPECT_EQ(s.renderer->height(), 90);
    EXPECT_EQ(s.volume->height(), 34);
    EXPECT_EQ(s.cvd->height(), 60);
    EXPECT_EQ(changes.count(), 0);
    QSignalSpy price(s.renderer, &QQuickItem::heightChanged);
    s.release(to);
    EXPECT_EQ(changes.count(), 1);
    EXPECT_EQ(price.count(), 0);
    EXPECT_EQ(s.store.reload().volumePanePx, 34);
    EXPECT_EQ(s.store.reload().cvdStripPx, 60);
    s.height(400);
    EXPECT_EQ(s.volume->height(), 34);
    EXPECT_EQ(s.cvd->height(), 60);
}

TEST(ChartPaneLayout, TinyAndTemporarilyHiddenCvdKeepTheirSavedPreferenceOnVolumeResize) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    ASSERT_TRUE(s.model.apply({{"cvdStripPx", 1}}, false).isEmpty());
    EXPECT_EQ(s.lower->height(), 4);
    EXPECT_EQ(s.lower->y() + s.lower->height(), s.time->y());
    const auto lower = s.point(s.lower, 3);
    s.press(lower);
    s.move(lower + QPoint(38, 7));
    s.release(lower + QPoint(38, 7));
    EXPECT_EQ(s.cvd->height(), 1);
    EXPECT_EQ(s.store.reload().cvdStripPx, 96);
    for (const int height : {1, 0}) {
        ASSERT_TRUE(s.model.apply({{"cvdStripPx", height}}, false).isEmpty());
        EXPECT_EQ(s.lower->isVisible(), height != 0);
        const auto at = s.point(s.upper, 3), to = at - QPoint(31, 10);
        const auto volume = s.volume->height();
        s.press(at);
        s.move(to);
        s.release(to);
        EXPECT_EQ(s.volume->height(), volume + 10);
        EXPECT_EQ(s.store.reload().volumePanePx, volume + 10);
        EXPECT_EQ(s.cvd->height(), height);
        EXPECT_EQ(s.store.reload().cvdStripPx, 96);
    }
}

TEST(ChartPaneLayout, TheFooterCanReturnOnReleaseWithoutMovingTheIndicator) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    s.height(290);
    ASSERT_EQ(s.footer->height(), 0);
    ASSERT_EQ(s.renderer->height(), 128);
    const auto at = s.point(s.upper, 3), to = at + QPoint(57, 10);
    s.press(at);
    s.move(to);
    EXPECT_EQ(s.footer->height(), 0);
    EXPECT_EQ(s.renderer->height(), 138);
    EXPECT_EQ(s.volume->height(), 54);
    const auto boundary = s.volume->y();
    QSignalSpy y(s.volume, &QQuickItem::yChanged);
    s.release(to);
    EXPECT_EQ(y.count(), 0);
    EXPECT_EQ(s.volume->y(), boundary);
    EXPECT_EQ(s.renderer->height(), 82);
    EXPECT_EQ(s.footer->height(), 55);
    EXPECT_EQ(s.store.reload().volumePanePx, 54);
}

TEST(ChartPaneLayout, AgentInputUsesCurrentPaneCoordinatesToSaveBothHeights) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    AgentApi::InputDispatcher input;
    QSignalSpy changes(&s.model, &HeatmapSettingsModel::changed);
    const auto start = s.renderer->view()->getVisibleTimeStart();
    const auto end = s.renderer->view()->getVisibleTimeEnd();
    for (const char *target : {"volume", "cvd"}) {
        const auto apply = [&](const char *kind, int x, int y) {
            const auto chart = s.renderer->mapRectToScene(s.renderer->boundingRect());
            return input.apply(&s.view, chart, {kind, target, double(x), double(y), 0, {}}).status;
        };
        const auto count = changes.count();
        ASSERT_EQ(apply("dragStart", 300, 1), 200);
        ASSERT_EQ(apply("dragMove", 327, 13), 200);
        EXPECT_EQ(changes.count(), count);
        ASSERT_EQ(apply("dragEnd", 349, 1), 200);
        EXPECT_EQ(changes.count(), count + 1);
        EXPECT_EQ(s.store.reload().volumePanePx, count == 0 ? 52 : 64);
        EXPECT_EQ(s.store.reload().cvdStripPx, count == 0 ? 96 : 84);
        EXPECT_EQ(s.renderer->view()->getVisibleTimeStart(), start);
        EXPECT_EQ(s.renderer->view()->getVisibleTimeEnd(), end);
    }
}

TEST(ChartPaneLayout, AgentInputTargetsMovedRsiAndResetsOnlyTheChosenValueGutter) {
    PaneDragScene s;
    using Axis = HeatmapSettingsStore::PaneAxis;
    const HeatmapSettingsStore::ScaleKey rsi{"main", "BTC-USD", 60000, Axis::Rsi};
    const HeatmapSettingsStore::ScaleKey volume{"main", "BTC-USD", 60000, Axis::Volume};
    s.store.store.savePaneScale(rsi, {20, 78});
    s.store.store.savePaneScale(volume, {0, 1.6});
    ASSERT_NO_FATAL_FAILURE(s.load());
    AgentApi::InputDispatcher input;
    const auto apply = [&](const char *kind, const char *target, double x, double y) {
        const auto chart = s.renderer->mapRectToScene(s.renderer->boundingRect());
        return input.apply(&s.view, chart, {kind, target, x, y, 0, {}}).status;
    };
    EXPECT_EQ(apply("click", "rsi", 300, 18), 503);
    ASSERT_TRUE(s.model.apply({{"rsiStripPx", 112}, {"paneOrder", "rsi,volume,cvd"}}).isEmpty());
    auto *pane = s.item("rsiPane");
    ASSERT_TRUE(pane && pane->isVisible());
    EXPECT_LT(pane->y(), s.volume->y());
    EXPECT_FALSE(pane->property("valueAutomatic").toBool());
    EXPECT_FALSE(s.volume->property("valueAutomatic").toBool());
    const auto start = s.renderer->view()->getVisibleTimeStart(), end = s.renderer->view()->getVisibleTimeEnd();
    const double gutter = s.renderer->width() + 4;
    EXPECT_EQ(apply("doubleClick", "rsi", pane->width(), 32), 422);
    ASSERT_EQ(apply("doubleClick", "rsi", gutter, 32), 200);
    EXPECT_TRUE(pane->property("valueAutomatic").toBool());
    EXPECT_FALSE(s.store.store.loadPaneScale(rsi).valid());
    EXPECT_FALSE(s.volume->property("valueAutomatic").toBool());
    ASSERT_EQ(apply("doubleClick", "volume", gutter, 25), 200);
    EXPECT_TRUE(s.volume->property("valueAutomatic").toBool());
    EXPECT_FALSE(s.store.store.loadPaneScale(volume).valid());
    EXPECT_FALSE(s.renderer->view()->autoPriceScale());
    ASSERT_EQ(apply("dragStart", "rsi", 300, 1), 200);
    ASSERT_EQ(apply("dragMove", "rsi", 300, 13), 200);
    EXPECT_EQ(s.store.reload().rsiStripPx, 112);
    ASSERT_EQ(apply("dragEnd", "rsi", 300, 1), 200);
    EXPECT_EQ(s.store.reload().rsiStripPx, 100);
    EXPECT_EQ(s.store.reload().volumePanePx, 64);
    EXPECT_EQ(s.store.reload().cvdStripPx, 96);
    EXPECT_EQ(s.renderer->view()->getVisibleTimeStart(), start);
    EXPECT_EQ(s.renderer->view()->getVisibleTimeEnd(), end);
    ASSERT_TRUE(s.model.apply({{"rsiStripPx", 0}}).isEmpty());
    EXPECT_EQ(apply("click", "rsi", 300, 18), 503);
}

TEST(ChartPaneLayout, ResizeHostChangeSymbolOrHideAnIndicatorCancelsTheGesture) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    for (const auto change : {"width", "height", "symbol", "equity", "hide", "overlay", "cvd", "zero", "escape", "deactivate"}) {
        SCOPED_TRACE(change);
        const auto at = s.point(s.upper, 3), to = at + QPoint(87, 20);
        s.press(at);
        s.move(to);
        ASSERT_EQ(s.volume->height(), 44);
        const QString which(change);
        if (which == "width") s.root->setWidth(900);
        if (which == "height") s.height(320);
        if (which == "symbol") s.root->setProperty("symbol", "ETH-USD");
        if (which == "equity") s.root->setProperty("symbol", "EQ:ABC");
        if (which == "hide") ASSERT_TRUE(s.model.apply({{"showVolumeBars", false}}).isEmpty());
        if (which == "overlay") ASSERT_TRUE(s.model.apply({{"volumePlacement", "overlay"}}).isEmpty());
        if (which == "cvd") ASSERT_TRUE(s.model.apply({{"cvdStripPx", 0}}).isEmpty());
        if (which == "zero") s.height(0);
        if (which == "escape") QTest::keyClick(&s.view, Qt::Key_Escape);
        if (which == "deactivate") {
            QEvent event(QEvent::WindowDeactivate);
            QCoreApplication::sendEvent(&s.view, &event);
        }
        s.move(to + QPoint(10, 10));
        s.release(to + QPoint(10, 10));
        s.root->setSize({960, 640});
        s.root->setProperty("symbol", "BTC-USD");
        ASSERT_TRUE(s.model.apply({{"showVolumeBars", true}, {"volumePlacement", "pane"}, {"cvdStripPx", 96}}).isEmpty());
        EXPECT_EQ(s.store.reload().volumePanePx, 64);
        EXPECT_EQ(s.volume->height(), 64);
        EXPECT_EQ(s.cvd->height(), 96);
        EXPECT_FALSE(s.renderer->getViewState()->isDragging());
    }
}

TEST(ChartPaneLayout, APriceColumnThatWidensDuringTheGestureLeavesItRunning) {
    PaneDragScene s;
    ASSERT_NO_FATAL_FAILURE(s.load());
    const auto at = s.point(s.upper, 3), to = at + QPoint(87, 20);
    s.press(at);
    s.move(to);
    ASSERT_EQ(s.volume->height(), 44);
    auto* axis = s.renderer->priceAxisSource();
    ASSERT_TRUE(axis);
    const double width = s.renderer->width();
    ASSERT_TRUE(axis->setProperty("minimumColumnWidth", s.renderer->priceAxisWidthPx() + 20));
    ASSERT_EQ(s.renderer->width(), width - 20);
    EXPECT_EQ(s.volume->height(), 44);
    s.move(to + QPoint(0, 5));
    EXPECT_EQ(s.volume->height(), 39);
    s.release(to + QPoint(0, 5));
    EXPECT_EQ(s.store.reload().volumePanePx, 39);
}

TEST(ChartPaneLayout, AChartAround110PixelsKeepsPriceAboveTheTimeGutter) {
    QQmlEngine engine;
    engine.addImportPath("qrc:/qt/qml");
    engine.rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject*>(nullptr));
    engine.rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject*>(nullptr));
    QQmlComponent component(&engine, QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
    std::unique_ptr<QObject> shell(component.create()); ASSERT_TRUE(shell);
    shell->setProperty("width", 960); shell->setProperty("height", 110);
    auto* renderer = shell->findChild<UnifiedGridRenderer*>(); ASSERT_TRUE(renderer);
    renderer->layers()->setCvdStripPx(96); renderer->layers()->setFlowFooter(true);
    auto* time = shell->findChild<QQuickItem*>("timeAxisText"); ASSERT_TRUE(time);
    for (double height : {110., 105., 100.}) {
        shell->setProperty("height", height);
        EXPECT_EQ(renderer->height(), time->y());
        EXPECT_EQ(time->y() + time->height(), height);
        EXPECT_EQ(shell->findChild<QQuickItem*>("cvdPane")->height(), 0);
        EXPECT_EQ(shell->findChild<QQuickItem*>("flowFooterPane")->height(), 0);
    }
}

TEST(ChartHeader, VolumeLegendOpensVolumeAndReturnsFocus) {
    QMainWindow window;
    auto *dock = new ChartDock(&window);
    window.addDockWidget(Qt::RightDockWidgetArea, dock);
    auto *view = dock->qquickView();
    view->rootContext()->setContextProperty("uiTheme", QVariant::fromValue<QObject *>(nullptr));
    view->rootContext()->setContextProperty("dataSource", QVariant::fromValue<QObject *>(nullptr));
    view->setSource(QUrl("qrc:/qt/qml/Sentinel/Charts/qml/DepthChartView.qml"));
    ASSERT_EQ(view->status(), QQuickView::Ready);
    auto *root = view->rootObject();
    root->setProperty("headerModel", QVariant::fromValue<QObject *>(dock->header()));
    auto *gear = root->findChild<QQuickItem *>("volumeLegend");
    auto *label = root->findChild<QQuickItem *>("volumeLegendLabel");
    auto *pane = root->findChild<QQuickItem *>("volumePane");
    auto *renderer = root->findChild<UnifiedGridRenderer *>("unifiedGridRenderer");
    ASSERT_TRUE(gear && renderer && pane && label);
    TempStore t;
    HeatmapSettingsModel settings(t.store, "main", t.config);
    HeatmapChartControls controls(&settings);
    controls.setHeader(dock->header());
    controls.setRenderer(renderer);
    HeatmapSettingsDialog dialog(&settings, renderer, &window);
    controls.setDialog(&dialog);
    int opens = 0;
    HeatmapChartControls::MenuHooks hooks;
    hooks.openSettings = [&](const QString &tab) {
        EXPECT_EQ(tab, "Volume");
        ++opens;
        dialog.show();
        dialog.activateWindow();
    };
    controls.setMenuHooks(hooks);
    renderer->layers()->setCvdStripPx(96);
    renderer->layers()->setFlowFooter(true);
    renderer->view()->setTimeframe(60000);
    renderer->view()->setViewport(1'000'000'000, 1'006'000'000, 100, 200);
    window.resize(480, 560);
    window.show();
    window.activateWindow();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&window, kHangMs));
    dock->qmlContainer()->setFocus(Qt::OtherFocusReason);
    view->requestActivate();
    ASSERT_LE(root->width(), 480);
    const auto chain = QuickTabChain::items(view);
    const auto index = chain.indexOf(gear);
    ASSERT_GT(index, 0);
    chain[index - 1]->forceActiveFocus(Qt::TabFocusReason);
    ASSERT_TRUE(QTest::qWaitFor([&] { return chain[index - 1]->hasActiveFocus(); }, kHangMs));
    QTest::keyClick(view, Qt::Key_Tab);
    ASSERT_EQ(view->activeFocusItem(), gear);
    EXPECT_TRUE(gear->property("expanded").toBool());
    EXPECT_LE(gear->x() + gear->width(), renderer->width());
    EXPECT_LT(gear->y() + gear->height(), renderer->height());
    ASSERT_LT(index + 1, chain.size());
    QTest::keyClick(view, Qt::Key_Tab);
    EXPECT_EQ(view->activeFocusItem(), chain[index + 1]);
    QTest::keyClick(view, Qt::Key_Backtab);
    EXPECT_EQ(view->activeFocusItem(), gear);
    QTest::keyClick(view, Qt::Key_Backtab);
    EXPECT_EQ(view->activeFocusItem(), chain[index - 1]);
    ASSERT_TRUE(settings.apply({{"volumePlacement", "pane"}, {"showVolumeBars", false}}).isEmpty());
    auto checkLegend = [&](bool enabled) {
        EXPECT_TRUE(gear->isVisible());
        EXPECT_EQ(gear->property("barsVisible").toBool(), enabled);
        EXPECT_FALSE(label->property("font").value<QFont>().strikeOut());
        EXPECT_EQ(label->property("color").value<QColor>(), QColor(enabled ? "#E6EDF3" : "#8A94A0"));
        EXPECT_EQ(pane->isVisible(), enabled);
        if (enabled) {
            EXPECT_EQ(gear->x() + label->x(), 7);
            EXPECT_EQ(gear->y(), pane->y() + 4);
        } else {
            EXPECT_EQ(label->property("text").toString(), "Vol off");
            EXPECT_GT(QQmlProperty::read(gear, "border.color").value<QColor>().alpha(), 0);
            EXPECT_EQ(gear->y() + gear->height() + 5, renderer->height());
        }
        EXPECT_EQ(QuickTabChain::items(view).indexOf(gear), index);
    };
    checkLegend(false);
    QTest::mouseMove(view, gear->mapToScene(gear->boundingRect().center()).toPoint());
    auto *tip = root->findChild<QObject *>("paneActionToolTip");
    ASSERT_TRUE(tip);
    EXPECT_EQ(tip->property("text").toString(), "Volume is off. Open Volume settings to show bars.");
    EXPECT_LE(gear->x() + gear->width(), renderer->width());
    dialog.resize(560, 430);
    for (const auto key : {Qt::Key_Space, Qt::Key_Return, Qt::Key_Enter}) {
        dialog.tabs()->setCurrentIndex(1);
        gear->forceActiveFocus(Qt::TabFocusReason);
        const int before = opens;
        QTest::keyClick(view, key);
        ASSERT_EQ(opens, before + 1);
        ASSERT_EQ(dialog.tabs()->tabText(dialog.tabs()->currentIndex()), "Volume");
        auto *show = dialog.findChild<QCheckBox *>("showVolumeBars");
        ASSERT_TRUE(show);
        ASSERT_TRUE(QTest::qWaitFor([&] { return show->hasFocus() && !show->visibleRegion().isEmpty(); }, kHangMs));
        EXPECT_LT(show->mapTo(&dialog, QPoint()).y(), 150);
        const bool enabled = !show->isChecked();
        QTest::keyClick(show, Qt::Key_Space);
        checkLegend(enabled);
        QTest::keyClick(show, Qt::Key_Escape);
        ASSERT_TRUE(QTest::qWaitFor([&] { return !dialog.isVisible() && gear->hasActiveFocus(); }, kHangMs));
        checkLegend(enabled);
    }
    ASSERT_TRUE(root->setProperty("symbol", "EQ:ABC"));
    EXPECT_TRUE(gear->hasActiveFocus());
    checkLegend(true);
    ASSERT_TRUE(root->setProperty("symbol", "BTC-USD"));
    EXPECT_TRUE(gear->hasActiveFocus());
    QTest::keyClick(view, Qt::Key_Escape);
    EXPECT_FALSE(gear->hasActiveFocus());
    const QPoint point = gear->mapToScene(gear->boundingRect().center()).toPoint();
    const QPoint outside = point + QPoint(90, 0);
    QTest::mouseMove(view, outside);
    EXPECT_FALSE(gear->property("expanded").toBool());
    QTest::mouseMove(view, point);
    EXPECT_TRUE(gear->property("expanded").toBool());
    const auto start = renderer->view()->getVisibleTimeStart();
    QTest::mousePress(view, Qt::LeftButton, {}, point);
    QTest::mouseMove(view, outside);
    QTest::mouseRelease(view, Qt::LeftButton, {}, outside);
    EXPECT_EQ(opens, 3);
    EXPECT_EQ(renderer->view()->getVisibleTimeStart(), start);
    QTest::mouseMove(view, point);
    ASSERT_TRUE(QTest::qWaitFor([&] { return gear->width() > 42; }, kHangMs));
    const QPoint icon = gear->mapToScene({gear->width() - 14, 12}).toPoint();
    QTest::mouseMove(view, icon);
    ASSERT_TRUE(gear->property("expanded").toBool());
    QTest::mouseClick(view, Qt::LeftButton, {}, icon);
    ASSERT_EQ(opens, 4);
    ASSERT_TRUE(QTest::qWaitFor([&] { return dialog.isActiveWindow(); }, kHangMs));
    dialog.reject();
    view->requestActivate();
    ASSERT_TRUE(QTest::qWaitFor([&] { return QGuiApplication::focusWindow() == view; }, kHangMs));
    settleViews();
    QTest::mouseMove(view, outside);
    EXPECT_FALSE(gear->hasActiveFocus());
    EXPECT_FALSE(gear->property("expanded").toBool());

    // Away from the legend the same gesture pans the shared time axis.
    const QPoint dragEnd = outside + (outside - point);
    QTest::mousePress(view, Qt::LeftButton, {}, outside);
    QTest::mouseMove(view, dragEnd);
    QTest::mouseRelease(view, Qt::LeftButton, {}, dragEnd);
    EXPECT_NE(renderer->view()->getVisibleTimeStart(), start);
}
