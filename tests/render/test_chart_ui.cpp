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
#include "config/TooltipHelp.hpp"
#include "marketdata/model/TradeData.h"
#include "datasources/RemoteGridDataSource.hpp"
#include "chart/feeds/BookLadderFeed.hpp"
#include "chart/layers/CvdLayer.hpp"
#include "SentinelLogging.hpp"
#include "models/PriceAxisModel.hpp"
#include "models/TimeAxisModel.hpp"
#include "lab/LabData.hpp"
#include "lab/OffscreenQuick.hpp"
#include "lab/RhiBackend.hpp"
#include "heatmap/HeatmapSpanPlanner.hpp"
#include "mainwindow/HeatmapChartControls.hpp"
#include "mainwindow/ChartAgentPort.hpp"
#include "mainwindow/AgentApiCodec.hpp"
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
#include "themes/WidgetToolTips.hpp"
#include "themes/FontManager.hpp"
#include "themes/ThemePalette.hpp"
#include "SyntheticHmc2Fixture.hpp"
#include <QAction>
#include <QApplication>
#include <QMainWindow>
#include <QDockWidget>
#include <QSet>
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

void qml_register_types_Sentinel_Charts();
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

QStringList menuEntries(QMenu *menu) {
    QStringList entries;
    for (auto *action : menu->actions())
        if (action->isVisible()) entries << (action->isSeparator() ? QStringLiteral("|") : action->text());
    return entries;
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
        // Fixed slots: tick and candle style stay, disabled with a reason while their layer is off.
        // The tick matters to the heatmap and to the footprint, which bins on it.
        const bool tickOn = c.mode.heatmap || c.mode.footprint;
        EXPECT_EQ(strip.control("headerTick")->isEnabled(), tickOn);
        EXPECT_EQ(strip.control("headerCandleStyle")->isEnabled(), c.mode.candles);
        if (!tickOn) EXPECT_TRUE(strip.model.tickToolTip().contains("Enable the heatmap or footprint layer"));
        if (!c.mode.candles) EXPECT_TRUE(strip.model.candleStyleToolTip().contains("Enable candles"));
        EXPECT_EQ(strip.model.shownControls(), c.shown) << "the model applies the rules";
        EXPECT_EQ(bool(strip.control("headerLiquidityRange")), c.shown.rangeSlider);
        EXPECT_TRUE(strip.control("headerTick"));
        EXPECT_TRUE(strip.control("headerCandleStyle"));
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
// the strip, its tooltips and the complete menu's entry.
TEST(ChartHeader, LiquidityRangeTextHasNoExponentAndAFloor) {
    const std::vector<std::pair<double, QString>> amounts{
        {6.7e-08, "<0.0001"}, {0.0001, "0.0001"}, {0.000235, "0.000235"}, {0.0642, "0.0642"},
        {0.2, "0.2"}, {9.41, "9.41"}, {20, "20"}, {999.4, "999"}, {12345.6, "12,346"}};
    for (const auto &[value, text] : amounts) EXPECT_EQ(LiquidityRangeScale::amountText(value), text) << value;
    HeaderStripModel model;
    model.setLiquidityRange(1e-9, 12, 6.7e-08, 9.41);
    EXPECT_EQ(model.liqText(), QStringLiteral("<0.0001 – 9.41 BTC"));
    emit model.controlsMenu()->aboutToShow();
    const QStringList surfaces{model.liqTextToolTip(), model.liqToolTip(),
                               menuAction(model.controlsMenu(), "controlsLiquidityRange")->text()};
    for (const QString &text : surfaces) {
        SCOPED_TRACE(text.toStdString());
        EXPECT_FALSE(text.contains(QRegularExpression("\\de[-+]\\d")));
        EXPECT_TRUE(text.contains("<0.0001"));
    }
}

// The overflow menu's slider: the track and handles use the shared theme tokens.
TEST(ChartHeader, LiquiditySliderPaintsThemeColours) {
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
    strip.model.setModeState({true, false, false}); // candles off: style disabled
    strip.model.setFullscreen(false);
    settleViews();
    const std::vector<std::pair<const char *, QString>> tips{
        {"headerCandles", "Candles"}, {"headerHeatmap", "Heatmap"}, {"headerFootprint", "Footprint"},
        {"headerProfiles", "Market profile from the trade feed (TPO and volume)"},
        {"headerCandleStyle", "Enable candles to change their style"},
        {"headerLayouts", "Save, restore or reset a workspace layout"}, {"headerScreenshot", "Save chart screenshot"},
        {"headerFullscreen", "Enter fullscreen (F11)"}, {"headerSettings", "Chart settings and appearance"},
        {"headerSymbol", "BTC-USD"}, {"headerLiquidityRange", strip.model.liqToolTip()},
        {"headerLiquidityText", strip.model.liqTextToolTip()}};
    for (const auto &[name, tip] : tips) {
        SCOPED_TRACE(name);
        auto *item = strip.control(name);
        ASSERT_TRUE(item);
        EXPECT_EQ(item->property("tip").toString(), tip);
    }
    auto *header = strip.view.rootObject();
    for (const char *name : {"headerHeatmap", "headerCandleStyle", "headerLiquidityText"}) {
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

// "On" is never a box. Every on layer has the amber word and underline, regardless
// of the mode controller's primary field. The current timeframe has a teal underline.
// The trade-feed profiles toggle (MP) sits after the layers and marks like them; its options
// button names the current measure in its tooltip.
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
    EXPECT_EQ(ink(), QColor("#9AA5B1")) << "off: dim word";
    QSignalSpy toggled(&strip.model, &HeaderStripModel::profilesToggled);
    strip.click("headerProfiles");
    ASSERT_EQ(toggled.count(), 1);
    EXPECT_TRUE(toggled[0][0].toBool());
    EXPECT_TRUE(strip.model.profiles());
    EXPECT_EQ(mark(), "layer");
    EXPECT_EQ(toggle->findChild<QQuickItem *>("mark")->property("color").value<QColor>(), QColor("#C58A1E"));
    EXPECT_EQ(ink(), QColor("#F2A33A"));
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

// The heatmap's Extend toggle sits right after Heatmap, always shown (a mode switch moves no
// slot) and enabled only while the heatmap is on.
// A click saves extendHeatmap (off by default), which reaches the chart's heatmap layer; a
// settings change from elsewhere (the Agent API's settings route) shows on the button.
TEST(ChartHeader, HeatmapExtendToggleSitsByHeatmapPersistsAndReachesTheLayer) {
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
    auto *extend = strip.control("headerHeatmapExtend");
    ASSERT_TRUE(extend);
    EXPECT_TRUE(extend->isEnabled()) << "live while the heatmap is on";
    EXPECT_EQ(extend->property("layerIcon").toString(), "extend") << "an icon button";
    EXPECT_EQ(extend->property("accessibleName").toString(), "Extend heatmap");
    EXPECT_FALSE(extend->property("checked").toBool()) << "off by default";
    EXPECT_FALSE(settings.settings().extendHeatmap);
    EXPECT_FALSE(renderer.gpuHeatmapLayer()->settings().extendHeatmap);
    const auto x = [&](const char *name) {
        auto *item = strip.control(name);
        EXPECT_TRUE(item) << name << " is not shown";
        return item ? item->mapToScene(QPointF(0, 0)).x() : std::numeric_limits<double>::quiet_NaN();
    };
    EXPECT_LT(x("headerHeatmap"), x("headerHeatmapExtend"));
    EXPECT_LT(x("headerHeatmapExtend"), x("headerFootprint"));
    strip.click("headerHeatmapExtend");
    EXPECT_TRUE(settings.settings().extendHeatmap);
    EXPECT_TRUE(t.reload().extendHeatmap) << "saved";
    EXPECT_TRUE(renderer.gpuHeatmapLayer()->settings().extendHeatmap) << "reaches the heatmap layer";
    EXPECT_TRUE(extend->property("checked").toBool());
    EXPECT_EQ(extend->property("mark").toString(), "layer");
    EXPECT_TRUE(renderer.layers()->heatmapEnabled()) << "an option of the heatmap, not a layer switch";
    ASSERT_TRUE(settings.apply({{"extendHeatmap", false}}).isEmpty());
    settleViews();
    EXPECT_FALSE(extend->property("checked").toBool());
    EXPECT_FALSE(renderer.gpuHeatmapLayer()->settings().extendHeatmap);
    strip.click("headerHeatmapExtend");
    EXPECT_TRUE(t.reload().extendHeatmap);
    renderer.layers()->setHeatmapEnabled(false);
    settleViews();
    ASSERT_EQ(strip.control("headerHeatmapExtend"), extend) << "still in its slot";
    EXPECT_FALSE(extend->isEnabled()) << "disabled while the heatmap is off";
    EXPECT_EQ(extend->property("mark").toString(), "") << "no underline while disabled";
    EXPECT_TRUE(settings.settings().extendHeatmap) << "the saved choice stays";
}

// MP's options are one menu behind a chevron right after MP, shown while MP is on. At the
// owner's 1920 px with Extend shown and MP on, nothing shortens: every timeframe stays and
// nothing goes behind ">>". The menu has Measure, Squares, Session and Naked levels sections;
// a click opens it under its control and each pick reaches the model. The old per-choice
// buttons and the retired TPO/VP toggles are gone.
TEST(ChartHeader, MpOptionsMenuHoldsEverySectionAndFitsAt1920) {
    StripView strip(1920);
    strip.model.setChartAttached(true);
    settleViews();
    for (const char *retired : {"headerTpo", "headerVolumeProfile", "headerTpoSession", "headerTpoLayout",
                                "headerProfileMeasure", "headerProfileSquares", "headerProfileSession", "headerProfileNaked"})
        EXPECT_FALSE(strip.control(retired)) << retired;
    EXPECT_FALSE(strip.control("headerProfileMenu")) << "hidden while MP is off";
    strip.click("headerProfiles");
    ASSERT_TRUE(strip.model.profiles());
    for (const char *kept : {"headerTimeframe100", "headerTimeframe86400000", "headerCandleStyle", "headerTick",
                             "headerHeatmapExtend", "headerProfileMenu"})
        EXPECT_TRUE(strip.control(kept)) << kept << " stays on the strip at 1920 px with MP on";
    EXPECT_FALSE(strip.control("headerTimeframeMenu")) << "the timeframe row does not shorten";
    EXPECT_TRUE(strip.strip()->property("noOverflow").toBool()) << "nothing behind >>";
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
                                              "Naked levels", "Off", "nPOC", "nPOC+VA"}));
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
        if (!action->isSeparator()) EXPECT_FALSE(action->isEnabled()) << "no chart, no choice";
}

// Hover fills but keeps the ink; a disabled control is dim and unmarked.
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
    EXPECT_EQ(ink("headerFootprint"), QColor("#F2A33A"));
    EXPECT_EQ(mark("headerHeatmap"), "layer");
    EXPECT_EQ(markColor("headerHeatmap"), QColor("#C58A1E"));
    EXPECT_EQ(ink("headerHeatmap"), QColor("#F2A33A"));
    EXPECT_EQ(mark("headerCandles"), "layer");
    EXPECT_EQ(markColor("headerCandles"), QColor("#C58A1E"));
    EXPECT_EQ(ink("headerCandles"), QColor("#F2A33A"));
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
    EXPECT_EQ(ink("headerFootprint"), QColor("#F2A33A"));
    strip.model.setPrimaryField(1);
    strip.model.setModeState({true, false, true});
    settleViews();
    EXPECT_EQ(strip.model.primaryField(), 1);
    EXPECT_EQ(mark("headerFootprint"), "") << "off: no underline";
    EXPECT_EQ(ink("headerFootprint"), QColor("#9AA5B1")) << "off: dim word";
    EXPECT_EQ(mark("headerCandles"), "layer");
    EXPECT_EQ(mark("headerHeatmap"), "layer");
    EXPECT_EQ(markColor("headerCandles"), QColor("#C58A1E"));
    EXPECT_EQ(markColor("headerHeatmap"), QColor("#C58A1E"));
    EXPECT_EQ(ink("headerCandles"), QColor("#F2A33A"));
    EXPECT_EQ(ink("headerHeatmap"), QColor("#F2A33A"));
    strip.model.setModeState({true, true, true});
    strip.model.setProfileState(true, "time");
    settleViews();
    for (const char *name : {"headerFootprint", "headerProfiles"}) {
        EXPECT_EQ(mark(name), "layer") << name;
        EXPECT_EQ(markColor(name), QColor("#C58A1E")) << name;
        EXPECT_EQ(ink(name), QColor("#F2A33A")) << name;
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
    EXPECT_EQ(ink("headerFootprint"), QColor("#F2A33A")) << "hover keeps an on layer's ink";
    EXPECT_EQ(mark("headerFootprint"), "layer");
    strip.model.setChartAttached(false);
    settleViews();
    EXPECT_EQ(mark("headerFootprint"), "") << "disabled: no underline";
    EXPECT_EQ(mark("headerTimeframe60000"), "");
    EXPECT_EQ(ink("headerFootprint"), QColor("#4A525B"));
}

// The layer buttons are the owner's icons (TOKENS.md, Layer icons): per style, on, off and
// disabled each show the right SVG (colour or mono), tint and opacity; the old word is the
// tooltip and the accessible name, and no button draws text. Every style keeps the amber
// underline for on. The icon is rasterised at device pixels (20 px at 1x).
TEST(ChartHeader, LayerButtonsShowTheirIconPerStateInEveryStyle) {
    StripView strip(1920);
    strip.model.setChartAttached(true);
    strip.model.setModeState({true, false, true}); // heatmap and candles on, footprint off
    strip.model.setHeatmapExtend(false);
    settleViews();
    struct Layer { const char *name, *icon, *tip, *accessible; };
    const std::vector<Layer> layers{
        {"headerCandles", "candles", "Candles", "Candles"},
        {"headerHeatmap", "heatmap", "Heatmap", "Heatmap"},
        {"headerHeatmapExtend", "extend",
         "Extend the heatmap: draw the newest book column forward from the live edge to the price axis", "Extend heatmap"},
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
    const QColor grey("#9AA5B1"), amber("#F2A33A"), dim("#4A525B");
    struct Look { QString variant; bool tinted; QColor tint; double opacity; };
    const auto look = [&](const char *name, const char *file) {
        auto *item = icon(name);
        const QString source = item->property("source").toString();
        EXPECT_TRUE(source.endsWith(QString("/%1.svg").arg(file))) << source.toStdString();
        const QString variant = source.section('/', -2, -2);
        return Look{variant, item->property("tinted").toBool(), item->property("tint").value<QColor>(),
                    item->opacity()};
    };
    const auto expectLook = [&](const char *name, const char *file, const Look &want) {
        SCOPED_TRACE(name);
        const Look got = look(name, file);
        EXPECT_EQ(got.variant, want.variant);
        EXPECT_EQ(got.tinted, want.tinted);
        if (want.tinted) EXPECT_EQ(got.tint, want.tint);
        EXPECT_DOUBLE_EQ(got.opacity, want.opacity);
    };
    const auto mark = [&](const char *name) { return strip.control(name)->property("mark").toString(); };
    struct Style { const char *name; Look on, off; };
    for (const Style &style : {Style{"colorWhenOn", {"color", false, {}, 1}, {"mono", true, grey, 1}},
                               Style{"monoAmber", {"mono", true, amber, 1}, {"mono", true, grey, 1}},
                               Style{"allColor", {"color", false, {}, 1}, {"color", false, {}, 0.45}}}) {
        SCOPED_TRACE(style.name);
        strip.model.setHeaderIconStyle(style.name);
        strip.model.setChartAttached(true);
        strip.model.setModeState({true, false, true});
        settleViews();
        EXPECT_EQ(strip.strip()->property("iconStyle").toString(), style.name);
        expectLook("headerCandles", "candles", style.on);
        expectLook("headerHeatmap", "heatmap", style.on);
        expectLook("headerFootprint", "footprint", style.off);
        expectLook("headerProfiles", "mp", style.off);
        expectLook("headerHeatmapExtend", "extend", style.off);
        EXPECT_EQ(mark("headerCandles"), "layer") << "on keeps the amber underline";
        EXPECT_EQ(mark("headerFootprint"), "");
        // Disabled (Extend while the heatmap is off; every layer without a chart): dim mono.
        strip.model.setModeState({false, false, true});
        settleViews();
        ASSERT_FALSE(strip.control("headerHeatmapExtend")->isEnabled());
        expectLook("headerHeatmapExtend", "extend", {"mono", true, dim, 1});
        strip.model.setChartAttached(false);
        settleViews();
        expectLook("headerCandles", "candles", {"mono", true, dim, 1});
    }
    strip.model.setHeaderIconStyle("colorWhenOn");
    strip.model.setChartAttached(true);
    settleViews();
}

// headerIconStyle is a saved chart setting: the chart menu's "Header icons" (one click from the
// gear) and the settings route (the Agent API's path) switch the strip live; an unknown style
// is refused; a restart (a new model over the same store) keeps it.
TEST(ChartHeader, HeaderIconStyleIsSavedAndSwitchesLiveFromTheChartMenuAndTheApi) {
    StripView strip(1920);
    TempStore t;
    HeatmapSettingsModel settings(t.store, "main", t.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&settings);
    controls.setRenderer(&renderer);
    controls.setHeader(&strip.model);
    settleViews();
    const auto style = [](StripView &view) { return view.strip()->property("iconStyle").toString(); };
    EXPECT_EQ(settings.settings().headerIconStyle, "colorWhenOn") << "the default";
    EXPECT_EQ(style(strip), "colorWhenOn");
    QMenu *chart = strip.model.chartMenu();
    ASSERT_TRUE(chart);
    QMenu *icons = chart->findChild<QMenu *>("chartMenuHeaderIcons");
    ASSERT_TRUE(icons);
    EXPECT_TRUE(chart->actions().contains(icons->menuAction())) << "a top-level entry of the gear's menu";
    const auto checkedStyle = [&] {
        emit chart->aboutToShow();
        QStringList checked;
        for (auto *a : icons->actions()) if (a->isChecked()) checked << a->data().toString();
        return checked;
    };
    QStringList offered;
    for (auto *a : icons->actions()) offered << a->data().toString();
    EXPECT_EQ(offered, (QStringList{"colorWhenOn", "monoAmber", "allColor"}));
    EXPECT_EQ(checkedStyle(), QStringList{"colorWhenOn"});
    QAction *mono = nullptr;
    for (auto *a : icons->actions()) if (a->data().toString() == "monoAmber") mono = a;
    ASSERT_TRUE(mono);
    mono->trigger();
    settleViews();
    EXPECT_EQ(settings.settings().headerIconStyle, "monoAmber");
    EXPECT_EQ(t.reload().headerIconStyle, "monoAmber") << "saved";
    EXPECT_EQ(style(strip), "monoAmber") << "live on the strip";
    auto *candles = strip.control("headerCandles")->findChild<QQuickItem *>("layerIcon");
    ASSERT_TRUE(candles);
    EXPECT_EQ(candles->property("source").toString(), ":/header-icons/mono/candles.svg");
    EXPECT_EQ(candles->property("tint").value<QColor>(), QColor("#F2A33A"));
    EXPECT_EQ(checkedStyle(), QStringList{"monoAmber"});
    ASSERT_TRUE(settings.apply({{"headerIconStyle", "allColor"}}).isEmpty());
    settleViews();
    EXPECT_EQ(style(strip), "allColor");
    EXPECT_EQ(checkedStyle(), QStringList{"allColor"});
    EXPECT_FALSE(settings.apply({{"headerIconStyle", "rainbow"}}).isEmpty()) << "unknown style refused";
    EXPECT_FALSE(settings.apply({{"headerIconStyle", true}}).isEmpty()) << "wrong type refused";
    settleViews();
    EXPECT_EQ(style(strip), "allColor");
    // Restart: a new model over the same saved settings, a new strip.
    QSettings again(t.path, QSettings::IniFormat);
    HeatmapSettingsStore store(again);
    HeatmapSettingsModel restarted(store, "main", t.config);
    EXPECT_EQ(restarted.settings().headerIconStyle, "allColor");
    StripView second(1920);
    HeatmapChartControls secondControls(&restarted);
    secondControls.setHeader(&second.model);
    settleViews();
    EXPECT_EQ(style(second), "allColor");
}

// MP's options menu: the Squares, Session and Naked levels headings carry the set's colour
// icons (Measure has none in the set); the disabled headings keep the icons' colours.
TEST(ChartHeader, MpMenuSectionsCarryTheOwnersIcons) {
    HeaderStripModel model;
    QMenu *menu = model.profileMenu();
    ASSERT_TRUE(menu);
    QMap<QString, QAction *> headings;
    for (auto *a : menu->actions())
        if (a->objectName() == "headerProfileMenuSection") headings[a->text()] = a;
    ASSERT_EQ(headings.keys(), (QStringList{"Measure", "Naked levels", "Session", "Squares"}));
    EXPECT_TRUE(headings["Measure"]->icon().isNull());
    // Each icon's most saturated pixel, as the disabled heading draws it.
    const auto saturation = [](const QIcon &icon) {
        const QImage image = icon.pixmap(QSize(32, 32), QIcon::Disabled).toImage();
        int best = 0;
        for (int y = 0; y < image.height(); ++y)
            for (int x = 0; x < image.width(); ++x)
                if (qAlpha(image.pixel(x, y)) > 200) best = std::max(best, QColor(image.pixel(x, y)).hsvSaturation());
        return best;
    };
    for (const char *name : {"Squares", "Session", "Naked levels"}) {
        SCOPED_TRACE(name);
        QAction *heading = headings[name];
        ASSERT_FALSE(heading->icon().isNull());
        EXPECT_FALSE(heading->isEnabled());
        EXPECT_TRUE(heading->isIconVisibleInMenu());
        EXPECT_GT(saturation(heading->icon()), 120) << "colour, not a greyed disabled icon";
    }
}

// Evidence shots, only with SENTINEL_HEADER_SHOT_DIR (skipped otherwise): the strip in each
// icon style from its window, and MP's options menu open (QMenu::grab, the platform's own
// menu painting; run with QT_QPA_PLATFORM=cocoa for the macOS look).
TEST(ChartHeader, IconShotsForReview) {
    const QString dir = qEnvironmentVariable("SENTINEL_HEADER_SHOT_DIR");
    if (dir.isEmpty()) GTEST_SKIP() << "set SENTINEL_HEADER_SHOT_DIR to save the shots";
    StripView strip(1280);
    strip.model.setChartAttached(true);
    strip.model.setModeState({true, false, true});
    strip.model.setProfileState(true, "time");
    strip.model.setLiquidityRange(0.01, 100, 0.05, 50);
    settleViews();
    for (const char *style : {"colorWhenOn", "monoAmber", "allColor"}) {
        strip.model.setHeaderIconStyle(style);
        settleViews();
        const QImage shot = strip.view.grabWindow();
        ASSERT_FALSE(shot.isNull());
        EXPECT_TRUE(shot.save(QDir(dir).filePath(QString("strip-%1-dpr%2.png").arg(style).arg(shot.devicePixelRatio()))));
    }
    strip.model.setHeaderIconStyle("colorWhenOn");
    strip.click("headerProfileMenu");
    QMenu *menu = strip.model.profileMenu();
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->isVisible(); }, kHangMs));
    const QPixmap open = menu->grab();
    EXPECT_TRUE(open.save(QDir(dir).filePath(QString("mp-menu-dpr%1.png").arg(open.devicePixelRatio()))));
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
    const QStringList expected{"headerSymbol", "headerCandles", "headerHeatmap", "headerHeatmapExtend", "headerFootprint",
                               "headerProfiles", "headerTimeframe100", "headerTimeframe1000",
                               "headerTimeframe60000", "headerTimeframe300000", "headerTimeframe900000",
                               "headerTimeframe3600000", "headerTimeframe14400000", "headerTimeframe86400000",
                               "headerTick", "headerCandleStyle", "headerLiquidityRange", "headerLayouts",
                               "headerScreenshot", "headerFullscreen", "headerSettings"};
    EXPECT_EQ(order, expected);
    QSignalSpy heatmap(&strip.model, &HeaderStripModel::heatmapToggled);
    strip.control("headerHeatmap")->forceActiveFocus();
    QTest::keyClick(&strip.view, Qt::Key_Space);
    QTest::keyClick(&strip.view, Qt::Key_Return);
    EXPECT_EQ(heatmap.size(), 2);
    strip.control("headerTick")->forceActiveFocus();
    QTest::keyClick(&strip.view, Qt::Key_Space);
    EXPECT_TRUE(strip.model.tickMenu()->isVisible()) << "Space opens the tick menu";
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
            name == "headerSymbolField" || name == "headerLiquidityText")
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
    for (const char *name : {"headerCandles", "headerHeatmap", "headerTimeframe60000", "headerTick", "headerCandleStyle",
                             "headerLiquidityRange", "headerProfiles", "headerScreenshot"}) {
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
            else if (!action->isSeparator()) action->trigger();
        }
    };
    triggerAll(model.controlsMenu());
    model.setOverflow(true, true);
    triggerAll(model.overflowMenu());
    quiet("a menu entry");
    // The invokables refuse too.
    model.toggleLayer("heatmap", false);
    model.selectTimeframe(60000);
    model.liquidityPress(0, 0.5);
    model.liquidityRelease(0.6);
    model.liquidityStep(0, 1, false);
    model.requestScreenshot();
    model.openMenu("tick", nullptr);
    EXPECT_FALSE(model.tickMenu()->isVisible());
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
    EXPECT_EQ(focusedName(), "headerCandles") << "Tab walks the strip";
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
    StripView strip(790); // inside the offscreen screen (no menu is moved to fit), every fixed control shown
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
        {"headerTick", strip.model.tickMenu(), false},
        {"headerTimeframeMenu", strip.model.controlsMenu()->findChild<QMenu *>("controlsTimeframes"), false},
        {"headerMore", strip.model.overflowMenu(), false},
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
        EXPECT_EQ(menu->geometry().top(), at.bottom() + 1);
        const QRect screen = menu->screen()->availableGeometry();
        if (right) EXPECT_EQ(menu->geometry().right(), at.right());
        else if (at.left() + menu->width() - 1 <= screen.right()) EXPECT_EQ(menu->geometry().left(), at.left());
        else EXPECT_EQ(menu->geometry().right(), screen.right()) << "Qt keeps a menu on the screen";
        closeMenus();
    }
}

// The fit (TOKENS.md) at the widths the brief names: timeframes shorten first, candle style
// is kept first while it fits, and ">>" lists exactly what left, in strip order.
// With the icon layers (148 px) the levels at the owner's widths: 1146 keeps every group on
// the strip (timeframes as one drop-down); 1100 (the first width with ">>", the four favourite
// timeframes back in the room it leaves) and 900 move only the liquidity range behind ">>".
// At 1280 the four favourites show with nothing behind ">>".
TEST(ChartHeader, OverflowLevelsAt1920And1146And900) {
    StripView strip(1920);
    strip.model.setLiquidityRange(0.01, 100, 0.05, 50);
    settleViews();
    struct Level {
        int width;
        bool all, some, style, specific;
    };
    for (const Level level : {Level{1920, true, false, true, true}, Level{1280, false, true, true, true},
                              Level{1146, false, false, true, true}, Level{1100, false, true, true, false},
                              Level{900, false, false, true, false}}) {
        SCOPED_TRACE(level.width);
        strip.resize(level.width);
        EXPECT_EQ(strip.flag("showTfAll"), level.all);
        EXPECT_EQ(strip.flag("showTfSome"), level.some);
        EXPECT_EQ(strip.flag("showStyle"), level.style);
        EXPECT_EQ(strip.flag("showSpecific"), level.specific);
        EXPECT_EQ(bool(strip.control("headerMore")), !level.style || !level.specific);
        EXPECT_EQ(strip.model.candleStyleInOverflow(), !level.style);
        EXPECT_EQ(strip.model.modeSpecificInOverflow(), !level.specific);
        QStringList expected;
        if (!level.style) expected << "Candle style";
        if (!level.specific) expected << (expected.isEmpty() ? QStringList{} : QStringList{"|"}) << "Liquidity range";
        EXPECT_EQ(menuEntries(strip.model.overflowMenu()), expected);
        // Symbol, layers, timeframe and tick never leave.
        for (const char *name : {"headerSymbol", "headerCandles", "headerProfiles", "headerTimeframeMenu", "headerTick"})
            if (level.width < 1920 || QString(name) != "headerTimeframeMenu") EXPECT_TRUE(strip.control(name)) << name;
    }
}

// The widest strip that shows ">>" (the fit is monotonic in width).
int lastOverflowWidth(StripView &strip) {
    int fits = 3200, overflows = 200;
    strip.resize(fits);
    EXPECT_TRUE(strip.flag("noOverflow"));
    while (fits - overflows > 1) {
        const int mid = (fits + overflows) / 2;
        strip.resize(mid);
        (strip.flag("noOverflow") ? fits : overflows) = mid;
    }
    strip.resize(overflows);
    return overflows;
}

// The layer icons (5 x 28 px + 4 x 2 px gaps) against the words they replaced, measured on
// the same strip with the words put back (HButton segments with text, the old buttons):
// 148 px instead of 332, so ">>" first shows 184 px narrower (heatmap modes 1284 -> 1100 px,
// footprint only 906 -> 722 px). Owner's widths, heatmap and candles on, Extend shown:
//   width  words (base c7a3b3b5)                   icons
//   1920   everything                              everything
//   1280   one timeframe drop-down, style in >>    four favourites, nothing in >>
//   1146   four favourites, liquidity in >>        one drop-down, nothing in >>
//   1100   liquidity in >>                         four favourites, liquidity in >>
//   900    one drop-down, style and liquidity >>   one drop-down, liquidity in >>
// (IconStripHidesNothingTheWordStripKeptAtAnyWidth sweeps every width.)
TEST(ChartHeader, IconLayersAreNarrowerThanTheWordsAndTheStripFitsMore) {
    StripView strip(1920);
    strip.model.setLiquidityRange(0.01, 100, 0.05, 50);
    settleViews();
    auto *layers = strip.control("headerCandles")->parentItem();
    ASSERT_TRUE(layers);
    struct Fit { int width; bool all, some, style, specific; };
    const auto expectFits = [&](const std::vector<Fit> &fits) {
        for (const Fit &f : fits) {
            SCOPED_TRACE(f.width);
            strip.resize(f.width);
            EXPECT_EQ(strip.flag("showTfAll"), f.all);
            EXPECT_EQ(strip.flag("showTfSome"), f.some);
            EXPECT_EQ(strip.flag("showStyle"), f.style);
            EXPECT_EQ(strip.flag("showSpecific"), f.specific);
        }
    };
    const auto firstOverflow = [&](Mode mode) {
        strip.model.setModeState(mode);
        const int width = lastOverflowWidth(strip);
        strip.model.setModeState({true, false, true});
        strip.resize(1920);
        return width;
    };
    EXPECT_EQ(layers->width(), 148);
    EXPECT_EQ(firstOverflow({true, false, true}), 1100);
    EXPECT_EQ(firstOverflow({false, true, false}), 722);
    expectFits({{1920, true, false, true, true}, {1280, false, true, true, true},
                {1146, false, false, true, true}, {900, false, false, true, false}});
    for (const auto &[name, word] : std::vector<std::pair<const char *, const char *>>{
             {"headerCandles", "Candles"}, {"headerHeatmap", "Heatmap"}, {"headerHeatmapExtend", "Extend"},
             {"headerFootprint", "Footprint"}, {"headerProfiles", "MP"}}) {
        strip.control(name)->setProperty("layerIcon", "");
        strip.control(name)->setProperty("text", word);
    }
    strip.resize(1920);
    EXPECT_EQ(layers->width(), 332) << "the words";
    EXPECT_EQ(firstOverflow({true, false, true}), 1284);
    EXPECT_EQ(firstOverflow({false, true, false}), 906);
}

// Nothing new collapses: at every width from 700 to 1920 px (step 20), in every layer mode
// and with MP off and on, what the icon strip puts behind ">>" is a subset of what the word
// strip put there at base c7a3b3b5 (measured with that commit's HeaderStrip.qml and the words
// on the layer buttons; the words strip with today's fit rule would not be the base).
TEST(ChartHeader, IconStripHidesNothingTheWordStripKeptAtAnyWidth) {
    // The base word strip: below `both` style and the liquidity range were behind ">>", below
    // `specific` the liquidity range, below `style` candle style alone (heatmap modes; without
    // the heatmap there is no range and candle style left below `both`). MP adds 20 px.
    const auto baseHidden = [](const Mode &mode, bool mp, int width) {
        const int extra = mp ? 20 : 0;
        if (!mode.heatmap) return std::pair{width <= 900 + extra, false};
        if (width <= 920 + extra) return std::pair{true, true};
        if (width <= 1160 + 2 * extra) return std::pair{false, true};
        if (width <= 1280 + extra) return std::pair{true, false};
        return std::pair{false, false};
    };
    StripView icons(1920);
    icons.model.setLiquidityRange(0.01, 100, 0.05, 50);
    int compared = 0, baseUsedMore = 0;
    for (const Mode mode : {Mode{true, false, true}, Mode{true, true, true}, Mode{false, true, false}, Mode{false, false, true}})
        for (const bool mp : {false, true}) {
            icons.model.setModeState(mode);
            icons.model.setProfileState(mp, "time");
            for (int width = 700; width <= 1920; width += 20) {
                SCOPED_TRACE(::testing::Message() << "width " << width << " heatmap=" << mode.heatmap
                                                  << " footprint=" << mode.footprint << " candles=" << mode.candles
                                                  << " mp=" << mp);
                icons.resize(width);
                const auto [baseStyle, baseSpecific] = baseHidden(mode, mp, width);
                const bool style = icons.model.candleStyleInOverflow(), specific = icons.model.modeSpecificInOverflow();
                EXPECT_TRUE(!style || baseStyle) << "candle style newly behind >>";
                EXPECT_TRUE(!specific || baseSpecific) << "liquidity range newly behind >>";
                ++compared;
                baseUsedMore += (baseStyle && !style) || (baseSpecific && !specific);
            }
        }
    EXPECT_EQ(compared, 8 * 62);
    EXPECT_GT(baseUsedMore, 0) << "the icons keep groups on the strip that the words sent behind >>";
}

// ">>" appears exactly where the strip stops fitting, and lists something.
TEST(ChartHeader, OverflowAppearsOnlyBelowTheExactFitBoundary) {
    StripView strip(3200);
    for (const Mode mode : {Mode{}, Mode{true, true, true}, Mode{false, true, false}}) {
        strip.model.setModeState(mode);
        const int boundary = lastOverflowWidth(strip);
        SCOPED_TRACE(::testing::Message() << "first width with >>: " << boundary);
        ASSERT_FALSE(strip.flag("noOverflow"));
        EXPECT_TRUE(strip.control("headerMore"));
        EXPECT_FALSE(strip.model.overflowMenu()->isEmpty());
        strip.resize(boundary + 1);
        EXPECT_TRUE(strip.flag("noOverflow"));
        EXPECT_FALSE(strip.control("headerMore"));
        EXPECT_TRUE(strip.model.overflowMenu()->isEmpty());
    }
}

// The first group to leave is the only overflow entry; widening brings it back, per strip.
TEST(ChartHeader, OneHiddenGroupIsTheOnlyOverflowEntryAndWideningRestoresIt) {
    StripView narrow(3200), wide(1920);
    lastOverflowWidth(narrow);
    const QStringList entries = menuEntries(narrow.model.overflowMenu());
    ASSERT_EQ(entries.size(), 1) << entries.join(",").toStdString();
    EXPECT_EQ(entries.first(), narrow.flag("showSpecific") ? "Candle style" : "Liquidity range")
        << "candle style is kept first while it fits";
    EXPECT_TRUE(wide.flag("noOverflow"));
    narrow.resize(1920);
    EXPECT_TRUE(narrow.flag("noOverflow"));
    EXPECT_TRUE(narrow.model.overflowMenu()->isEmpty());
    EXPECT_TRUE(wide.model.overflowMenu()->isEmpty());
}

// Everything that can leave, in strip order and groups.
TEST(ChartHeader, AllHiddenControlsKeepStripOrderAndSeparatorGroups) {
    StripView strip(640);
    strip.model.setModeState({true, true, true});
    settleViews();
    EXPECT_EQ(menuEntries(strip.model.overflowMenu()), (QStringList{"Candle style", "|", "Liquidity range"}));
}

// Fixed slots in a fixed order. Switching modes moves nothing outside the
// mode-specific slot, and the actions stay pinned right.
TEST(ChartHeader, ModeSwitchesNeverMoveTheSharedSlots) {
    StripView strip(3200);
    strip.model.setTickSelectorState({true, {}, 10, 10, {10, 20}, 100, {}});
    const QStringList shared{"headerTimeframe100", "headerTick", "headerCandleStyle", "headerFullscreen", "headerSettings"};
    auto x = [&](const QString &name) { return strip.control(name)->mapToScene(QPointF(0, 0)).x(); };
    std::optional<QList<double>> first;
    for (const Mode mode : {Mode{}, Mode{false, false, true}, Mode{false, true, true},
                           Mode{false, false, false}, Mode{true, true, true}, Mode{false, true, false}}) {
        SCOPED_TRACE(::testing::Message() << "heatmap=" << mode.heatmap << " footprint=" << mode.footprint
                                          << " candles=" << mode.candles);
        strip.model.setModeState(mode);
        settleViews();
        ASSERT_TRUE(strip.flag("noOverflow"));
        QList<double> at;
        for (const auto &name : shared) {
            ASSERT_TRUE(strip.control(name)) << name.toStdString();
            at << x(name);
        }
        if (!first) first = at;
        EXPECT_EQ(at, *first);
        // symbol, modes, timeframe, tick, style, mode-specific, actions
        EXPECT_LT(x("headerSymbol"), x("headerCandles"));
        EXPECT_LT(x("headerProfiles"), x("headerTimeframe100"));
        EXPECT_LT(x("headerTimeframe86400000"), x("headerTick"));
        EXPECT_LT(x("headerTick"), x("headerCandleStyle"));
        if (strip.control("headerLiquidityRange")) {
            EXPECT_GT(x("headerLiquidityRange"), x("headerCandleStyle"));
            EXPECT_LT(x("headerLiquidityRange"), x("headerLayouts"));
        }
    }
}

// The gear stays rightmost and ">>" sits left of the actions at every width; the gear
// owns the workspace commands.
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
        if (width < 1920) {
            auto *more = strip.control("headerMore");
            ASSERT_TRUE(more) << "something left for >>";
            EXPECT_LT(strip.globalRect(more).right(), strip.globalRect(strip.control("headerLayouts")).left());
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
    EXPECT_FALSE(named(strip.model.overflowMenu()->actions()));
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

// Captions name values that do not explain themselves (BARS: "Candle" alone reads as the
// layer); the timeframe does. They draw in capitals.
TEST(ChartHeader, CaptionsLabelTickAndBarsOnly) {
    StripView strip(3200);
    strip.model.setModeState({true, false, true});
    strip.model.setProfileState(true, "time");
    settleViews();
    EXPECT_EQ(strip.control("headerTick")->property("caption").toString(), "Tick");
    ASSERT_TRUE(strip.control("headerProfileMenu"));
    EXPECT_TRUE(strip.control("headerProfileMenu")->property("caption").toString().isEmpty()) << "a chevron, no caption";
    EXPECT_TRUE(strip.control("headerTimeframe60000")->property("caption").toString().isEmpty());
    EXPECT_EQ(strip.control("headerCandleStyle")->property("caption").toString(), "Bars");
    for (auto *text : strip.control("headerTick")->findChildren<QQuickItem *>()) {
        if (text->property("text").toString() != "Tick") continue;
        EXPECT_EQ(text->property("font").value<QFont>().capitalization(), QFont::AllUppercase);
    }
}

// Appearance (palette, label visibility and currency) stays in the gear; fullscreen
// follows the window and says what a click does.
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
// resolution warning; the strip marks the warning and the complete menu says why the
// tick is off.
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
        EXPECT_EQ(strip.control("headerTick")->property("warnText").toString(), "!");
        EXPECT_EQ(strip.control("headerTick")->property("tag").toString(), "");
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
    EXPECT_TRUE(strip.control("headerTick")->property("warnText").toString().isEmpty());

    // No chart, then no tick layer: disabled, with the reason.
    model.setTickSelectorState({false, "No chart is attached", 0, 0, {}, 100, {}});
    settleViews();
    EXPECT_FALSE(strip.control("headerTick")->isEnabled());
    EXPECT_TRUE(model.tickToolTip().contains("No chart"));
    model.setModeState({false, false, true});
    emit model.controlsMenu()->aboutToShow();
    EXPECT_FALSE(tickMenu->menuAction()->isEnabled());
    EXPECT_TRUE(tickMenu->menuAction()->toolTip().contains("Enable the heatmap"));
}

// Quiet, the tick tooltip keeps the veil warning only; the preset explanation is
// learning-mode help. A layer that is off says why in both.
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
    EXPECT_EQ(model.tickToolTip(), "$0.1\nLocked tick $0.1. Presets: what some loaded data can build.");
    help.setExplanatory(false);
    state.indicator = "Drawn tick $0.1: columns are veiled";
    model.setTickSelectorState(state);
    EXPECT_EQ(model.tickToolTip(), "Drawn tick $0.1: columns are veiled");
    model.setModeState({false, false, false}); // no heatmap or footprint
    EXPECT_EQ(model.tickToolTip(), "Enable the heatmap or footprint layer to change its tick");
    help.setExplanatory(true);
    EXPECT_EQ(model.tickToolTip(), "Enable the heatmap or footprint layer to change its tick");
}

// The search field: the symbol button opens it focused with its text selected; Enter
// submits the trimmed upper-case text; Escape closes it without submitting.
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

TEST(ChartHeader, OpenOverflowEditorSurvivesFitChangesAndRebuildsAfterHide) {
    HeaderStripModel model;
    model.setOverflow(false, true);
    model.openMenu("overflow", nullptr);
    auto *menu = model.overflowMenu();
    ASSERT_TRUE(menu->isVisible());
    auto *entry = qobject_cast<QWidgetAction *>(menuAction(menu, "overflowLiquidityRange"));
    ASSERT_TRUE(entry);
    QPointer<QWidget> editor = entry->defaultWidget();
    ASSERT_TRUE(editor);
    const auto before = menuEntries(menu);
    model.setModeState({false, true, true}); // footprint: no heatmap controls
    model.setOverflow(true, true);
    QTest::qWait(20);
    EXPECT_TRUE(menu->isVisible());
    ASSERT_TRUE(editor) << "a fit change must not delete the open QWidgetAction editor";
    EXPECT_EQ(menuEntries(menu), before) << "membership changes wait until the popup closes";
    menu->hide();
    QTest::qWait(20); // aboutToHide rebuild happens after Qt marks it hidden
    EXPECT_FALSE(editor) << "the closed popup must rebuild the old editor";
    EXPECT_EQ(menuEntries(menu), QStringList{"Candle style"});
    EXPECT_FALSE(menu->findChild<LiquidityRangeSlider *>("overflowRangeSlider"));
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
    EXPECT_NE(header->controlsMenu(), header->overflowMenu());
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

TEST(ChartHeader, OverflowKeyboardFocusArrowsWasdAndEditorTyping) {
    HeaderStripModel model;
    model.setModeState({true, false, true});
    model.setOverflow(true, true);
    model.openMenu("overflow", nullptr);
    auto *menu = model.overflowMenu();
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
    auto *slider = menu->findChild<LiquidityRangeSlider *>("overflowRangeSlider");
    ASSERT_TRUE(slider);
    slider->setFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return slider->hasFocus(); }, kHangMs));
    auto *active = menu->activeAction();
    QTest::keyClick(slider, Qt::Key_D);
    EXPECT_TRUE(slider->hasFocus());
    EXPECT_EQ(menu->activeAction(), active) << "WASD must not redirect an editor's ignored keys";
    menu->setFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, kHangMs));
    menu->setActiveAction(menu->actions().first());
    active = menu->activeAction();
    // Reproduce mismatched popup/application focus even offscreen: an ignored key
    // originating at an editor must not use the menu's focus.
    QTest::keyClick(slider, Qt::Key_S);
    EXPECT_EQ(menu->activeAction(), active) << "Use the editor receiver, not platform focus";
    QTest::keyClick(menu, Qt::Key_S, Qt::ControlModifier);
    EXPECT_EQ(menu->activeAction(), active);
    ASSERT_TRUE(QApplication::focusWidget());
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Escape);
    EXPECT_FALSE(menu->isVisible());
    // Arrows and WASD walk the overflow's submenus like the complete menu's.
    model.openMenu("overflow", nullptr);
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, kHangMs));
    menu->setActiveAction(menu->actions().first());
    QTest::keyClick(menu->windowHandle(), Qt::Key_D);
    auto *styles = menu->findChild<QMenu *>("controlsCandleStyles");
    ASSERT_TRUE(styles);
    EXPECT_TRUE(QTest::qWaitFor([&] { return styles->isVisible(); }, kHangMs));
    closeMenus();
}

TEST(ChartHeader, OverflowDownTraversesSliderRowsWithoutEditingAndEscapeCloses) {
    HeaderStripModel model;
    model.setModeState({true, false, true});
    model.setOverflow(false, true); // only the slider row: Down never edits it
    model.openMenu("overflow", nullptr);
    auto *menu = model.overflowMenu();
    ASSERT_TRUE(QTest::qWaitFor([&] { return menu->hasFocus(); }, kHangMs));
    auto *range = menu->findChild<LiquidityRangeSlider *>("overflowRangeSlider");
    ASSERT_TRUE(range);
    const double low = range->low();
    const double high = range->high();
    QList<QAction *> entries;
    for (auto *action : menu->actions())
        if (action->isVisible() && action->isEnabled() && !action->isSeparator()) entries << action;
    ASSERT_EQ(entries.size(), 1) << "the liquidity range is the mode-specific group's only entry";
    menu->setActiveAction(entries.first());
    for (int i = 0; i < 3; ++i) QTest::keyClick(menu->windowHandle(), Qt::Key_Down);
    EXPECT_EQ(menu->activeAction(), entries.first());
    EXPECT_DOUBLE_EQ(range->low(), low);
    EXPECT_DOUBLE_EQ(range->high(), high);
    QTest::keyClick(menu->windowHandle(), Qt::Key_Escape);
    EXPECT_FALSE(menu->isVisible());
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

// The header strip on the GPU in each icon style at 1x and 2x: every layer icon is
// rasterised at device pixels and lands 1:1 on the frame (each opaque icon pixel equals the
// SVG rendered at that pixel size, so nothing was scaled). SENTINEL_HEADER_SHOT_DIR saves
// each frame as header-<style>-dpr<n>.png.
TEST(ChartHeaderGpu, LayerIconsDrawAtDevicePixelsInEveryStyleAt1xAnd2x) {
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
    model.setHeatmapExtend(false);
    model.setLiquidityRange(0.01, 100, 0.05, 50);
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
        for (const char *style : {"colorWhenOn", "monoAmber", "allColor"}) {
            SCOPED_TRACE(::testing::Message() << style << " dpr " << dpr);
            model.setHeaderIconStyle(style);
            const QImage frame = render();
            ASSERT_FALSE(frame.isNull()) << error.toStdString();
            ASSERT_EQ(frame.width(), int(logical.width() * dpr));
            if (!shots.isEmpty())
                frame.save(QDir(shots).filePath(QString("header-%1-dpr%2.png").arg(style).arg(int(dpr))));
            for (const char *name : {"headerCandles", "headerHeatmap", "headerHeatmapExtend", "headerFootprint", "headerProfiles"}) {
                SCOPED_TRACE(name);
                auto *button = model.control(name);
                ASSERT_TRUE(button);
                auto *icon = button->findChild<QQuickItem *>("layerIcon");
                ASSERT_TRUE(icon);
                const int px = int(20 * dpr);
                ASSERT_EQ(icon->property("rasterSize").toSize(), QSize(px, px)) << "rasterised at device pixels";
                const QPointF at = icon->mapToScene(QPointF(0, 0)) * dpr;
                ASSERT_EQ(at, QPointF(std::round(at.x()), std::round(at.y()))) << "on whole device pixels";
                const QImage want = HeaderSvgIcon::rasterize(
                    icon->property("source").toString(), QSize(px, px),
                    icon->property("tinted").toBool() ? icon->property("tint").value<QColor>() : QColor());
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
                EXPECT_GE(opaque, 5 * dpr * dpr) << "the icon has solid pixels";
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

// Short price labels (whole dollars at a wide price span) measure a price axis narrower
// than the corner's P/L/M buttons: the column widens to hold them, inside the corner.
TEST_F(LadderShellGpu, TheCornerButtonsFitInsideTheAxisColumnAtANarrowAxis) {
    heatmap::HeatmapChartSettings settings;
    settings.showLabels = false;
    ugr->setHeatmapChartSettings(settings, true); // Manual floor: a wide span is allowed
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
    EXPECT_DOUBLE_EQ(ugr->x() + ugr->width(), column.left()) << "the plot gives up the extra width";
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
    QQuickItem *slider() const { return strip->control("headerLiquidityRange"); }
    // The strip slider's x (scene) of a 0..1 track position (HRangeSlider: 6 px insets).
    QPoint sliderPoint(double position) const {
        auto *s = slider();
        return s->mapToScene(QPointF(6 + position * (s->width() - 12), s->height() / 2)).toPoint();
    }
};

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

TEST_F(ChartControls, RangeSliderDragAppliesLiveAndPersistsOnRelease) {
    ASSERT_TRUE(slider());
    const double before = model->settings().sensitivityMin;
    const QPoint low = sliderPoint(header->liqLow());
    QTest::mousePress(&strip->view, Qt::LeftButton, {}, low);
    QTest::mouseMove(&strip->view, low + QPoint(15, 0));
    QTest::mouseMove(&strip->view, low + QPoint(30, 0));
    EXPECT_GT(model->settings().sensitivityMin, before) << "applied while dragging";
    EXPECT_FALSE(t.reloadSensitivity("BTC-USD")) << "not persisted while dragging";
    QTest::mouseRelease(&strip->view, Qt::LeftButton, {}, low + QPoint(30, 0));
    const double after = model->settings().sensitivityMin;
    EXPECT_GT(after, before);
    ASSERT_TRUE(t.reloadSensitivity("BTC-USD"));
    EXPECT_EQ(t.reloadSensitivity("BTC-USD")->min, after) << "persisted on release";
    EXPECT_FALSE(t.settings.contains("heatmap/main/sensitivityMin"));
    EXPECT_FALSE(t.settings.contains("heatmap/main/sensitivityMax"));
    EXPECT_LT(model->settings().sensitivityMin, model->settings().sensitivityMax);
    // The model (API, dialog) moves the handles.
    ASSERT_TRUE(model->apply({{"sensitivityMin", 0.2}, {"sensitivityMax", 20.0}}).isEmpty());
    EXPECT_DOUBLE_EQ(header->liquidityRange().low(), 0.2);
    EXPECT_DOUBLE_EQ(header->liquidityRange().high(), 20.0);
    QCoreApplication::processEvents();
    EXPECT_DOUBLE_EQ(slider()->property("low").toDouble(), header->liqLow());
    EXPECT_TRUE(header->liqText().contains(QStringLiteral("0.2 – 20")));
}

// A drag Qt cancels (the slider hides under the pointer when the layers change) commits
// the value shown so far as the final, persisted edit and ends the drag: later chart
// syncs, presses and keys reach the range again.
TEST_F(ChartControls, ACancelledRangeDragCommitsWhatItShowsAndEndsTheDrag) {
    ASSERT_TRUE(slider());
    QSignalSpy edits(header, &HeaderStripModel::liquidityRangeEdited);
    const QPoint low = sliderPoint(header->liqLow());
    QTest::mousePress(&strip->view, Qt::LeftButton, {}, low);
    QTest::mouseMove(&strip->view, low + QPoint(15, 0));
    QTest::mouseMove(&strip->view, low + QPoint(30, 0));
    ASSERT_TRUE(header->liquidityRange().dragging());
    const double shown = header->liquidityRange().low();
    EXPECT_FALSE(t.reloadSensitivity("BTC-USD")) << "not persisted while dragging";
    chart->layers()->setFootprintEnabled(true); // a mode change: the heatmap goes off, the range hides
    chart->layers()->setHeatmapEnabled(false);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !strip->control("headerLiquidityRange"); }, kHangMs));
    EXPECT_FALSE(header->liquidityRange().dragging()) << "the cancelled drag ended";
    ASSERT_FALSE(edits.isEmpty());
    EXPECT_TRUE(edits.last()[2].toBool()) << "committed as final";
    EXPECT_DOUBLE_EQ(edits.last()[0].toDouble(), shown);
    ASSERT_TRUE(t.reloadSensitivity("BTC-USD"));
    EXPECT_DOUBLE_EQ(t.reloadSensitivity("BTC-USD")->min, shown) << "persisted";
    QTest::mouseRelease(&strip->view, Qt::LeftButton, {}, low + QPoint(30, 0));
    // The range follows the chart again, and a key edit goes through.
    header->setLiquidityRange(0.01, 100, 0.2, 20);
    EXPECT_DOUBLE_EQ(header->liquidityRange().low(), 0.2);
    const int before = edits.size();
    header->liquidityStep(0, 1, false);
    EXPECT_EQ(edits.size(), before + 1);
}

// The low handle never passes the high one, and the ends always contain both.
// The range text sits in a fixed slot, and a drag holds the fit: near a fit boundary a
// drag across values whose text grows or shrinks moves nothing, the handle stays under
// the pointer. (Before, the fit flipped mid-drag and the strip jumped.)
TEST_F(ChartControls, ADragNearAFitBoundaryMovesNothing) {
    header->setLiquidityRange(0.01, 100000, 0.05, 50);
    settleViews();
    // The narrowest width that still shows the range inline.
    int fits = 2400, hides = 300;
    while (fits - hides > 1) {
        const int mid = (fits + hides) / 2;
        strip->resize(mid);
        (strip->flag("showSpecific") ? fits : hides) = mid;
    }
    strip->resize(fits);
    ASSERT_TRUE(strip->flag("showSpecific"));
    auto *label = strip->control("headerLiquidityText");
    ASSERT_TRUE(label);
    // The slot: the label's width does not follow the value's text.
    const double slot = label->width();
    header->setLiquidityRange(0.01, 100000, 0.0000123, 50);
    settleViews();
    EXPECT_EQ(label->width(), slot) << header->liqText().toStdString();
    header->setLiquidityRange(0.01, 100000, 0.05, 50);
    settleViews();
    auto state = [&] {
        return std::tuple{strip->flag("showTfAll"), strip->flag("showTfSome"), strip->flag("showStyle"),
                          strip->flag("showSpecific"), slider()->mapToScene(QPointF(0, 0)).x()};
    };
    const auto before = state();
    QSignalSpy edits(header, &HeaderStripModel::liquidityRangeEdited);
    const QPoint high = sliderPoint(header->liqHigh());
    QTest::mousePress(&strip->view, Qt::LeftButton, {}, high);
    int moves = 0;
    QSet<int> lengths;
    for (int dx = 1; dx <= 40; ++dx, ++moves) { // the high end's text: "50", "61.2", "1,240", ...
        QTest::mouseMove(&strip->view, high + QPoint(dx, 0));
        settleViews();
        lengths << int(header->liqText().size());
        EXPECT_EQ(state(), before) << "dx=" << dx << " text=" << header->liqText().toStdString();
    }
    for (int dx = 40; dx >= -60; --dx, ++moves) {
        QTest::mouseMove(&strip->view, high + QPoint(dx, 0));
        settleViews();
        lengths << int(header->liqText().size());
        EXPECT_EQ(state(), before) << "dx=" << dx << " text=" << header->liqText().toStdString();
    }
    EXPECT_GT(lengths.size(), 1) << "the drag crossed texts of different lengths";
    header->setBaseAssetSymbol("FARTCOIN-USD"); // the slot widens mid-drag: the fit still holds
    settleViews();
    EXPECT_EQ(state(), before) << "the fit holds until the drag ends";
    strip->resize(fits + 300); // a resize mid-drag: still held
    EXPECT_EQ(state(), before) << "the fit holds through a resize";
    auto shown = [&] {
        return std::tuple{strip->flag("noOverflow"), strip->flag("showTfAll"), strip->flag("showTfSome"),
                          strip->flag("showStyle"), strip->flag("showSpecific")};
    };
    auto live = [&] {
        return std::tuple{strip->flag("noOverflowLive"), strip->flag("fitsAll"), strip->flag("showTfSomeLive"),
                          strip->flag("showStyleLive"), strip->flag("showSpecificLive")};
    };
    EXPECT_NE(shown(), live()) << "the wider strip would fit differently";
    QTest::mouseRelease(&strip->view, Qt::LeftButton, {}, high + QPoint(-60, 0));
    settleViews();
    EXPECT_FALSE(header->liquidityDragging());
    EXPECT_EQ(shown(), live()) << "the fit catches up after the release";
    const auto inlineEdits = edits.size();
    // The overflow menu's slider holds the fit too, and frees it on release and on detach.
    strip->resize(900);
    ASSERT_TRUE(header->modeSpecificInOverflow());
    header->openMenu("overflow", strip->control("headerMore"));
    auto *menuSlider = header->overflowMenu()->findChild<LiquidityRangeSlider *>("overflowRangeSlider");
    ASSERT_TRUE(menuSlider);
    auto dragMenuSlider = [&](int dx) {
        const QPoint from(int(menuSlider->xOf(menuSlider->high())), menuSlider->height() / 2);
        QTest::mousePress(menuSlider, Qt::LeftButton, {}, from);
        QMouseEvent move(QEvent::MouseMove, QPointF(from + QPoint(dx, 0)), menuSlider->mapToGlobal(QPointF(from + QPoint(dx, 0))),
                         Qt::NoButton, Qt::LeftButton, {});
        QApplication::sendEvent(menuSlider, &move);
        settleViews();
        return from + QPoint(dx, 0);
    };
    QPoint at = dragMenuSlider(-15);
    ASSERT_TRUE(header->liquidityDragging()) << "an overflow drag counts";
    const auto held = shown();
    strip->resize(2400);
    EXPECT_EQ(shown(), held) << "held during an overflow drag";
    QTest::mouseRelease(menuSlider, Qt::LeftButton, {}, at);
    settleViews();
    EXPECT_FALSE(header->liquidityDragging());
    EXPECT_EQ(shown(), live()) << "free after the overflow release";
    strip->resize(900);
    if (!header->overflowMenu()->isVisible()) header->openMenu("overflow", strip->control("headerMore"));
    at = dragMenuSlider(-15);
    ASSERT_TRUE(header->liquidityDragging());
    strip->resize(2400);
    controls->setRenderer(nullptr); // the detach snap-back frees it too
    settleViews();
    EXPECT_FALSE(header->liquidityDragging());
    EXPECT_EQ(shown(), live()) << "free after the detach";
    QTest::mouseRelease(menuSlider, Qt::LeftButton, {}, at);
    controls->setRenderer(chart.get());
    closeMenus();
    // At most one process-only edit per pointer move, one final at the release.
    int finals = 0;
    for (qsizetype i = 0; i < inlineEdits; ++i) finals += edits[i][2].toBool();
    EXPECT_EQ(finals, 1);
    EXPECT_LE(inlineEdits - finals, moves);
    std::cout << "[header-drag] moves=" << moves << " liveEdits=" << inlineEdits - finals << " finals=" << finals << std::endl;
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

// The strip slider takes Tab focus; Home/End pick a handle, arrows step it in base-asset
// values and persist each step.
TEST_F(ChartControls, RangeSliderKeyboardEditsBaseAssetValuesAndPersists) {
    header->setBaseAssetSymbol("ETH-USD");
    EXPECT_TRUE(header->liqToolTip().contains("ETH per cell"));
    EXPECT_TRUE(header->liqText().endsWith(" ETH"));
    EXPECT_TRUE(slider()->activeFocusOnTab());
    QSignalSpy edits(header, &HeaderStripModel::liquidityRangeEdited);
    const double before = header->liquidityRange().low();
    strip->activate();
    slider()->forceActiveFocus();
    QTest::keyClick(&strip->view, Qt::Key_Home);
    QTest::keyClick(&strip->view, Qt::Key_Right);
    ASSERT_EQ(edits.size(), 1);
    EXPECT_GT(header->liquidityRange().low(), before);
    EXPECT_TRUE(edits.at(0).at(2).toBool());
    ASSERT_TRUE(t.reloadSensitivity("BTC-USD"));
    EXPECT_EQ(t.reloadSensitivity("BTC-USD")->min, header->liquidityRange().low());
    const double highBefore = header->liquidityRange().high();
    QTest::keyClick(&strip->view, Qt::Key_End);
    QTest::keyClick(&strip->view, Qt::Key_Left);
    EXPECT_LT(header->liquidityRange().high(), highBefore);
    EXPECT_GE(header->liquidityRange().high() / header->liquidityRange().low(), LiquidityRangeScale::kMinRatio);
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
    EXPECT_EQ(header->profileSquaresText(), "30m");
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
    EXPECT_EQ(header->profileSquaresText(), "30m");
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

// Candle style behind ">>" reaches the chart, and follows it.
TEST_F(ChartControls, HiddenChoicesRoundTripOverflowAndChartState) {
    UnifiedGridRenderer renderer;
    controls->setRenderer(&renderer);
    strip->resize(640);
    ASSERT_TRUE(header->candleStyleInOverflow());
    ASSERT_TRUE(header->modeSpecificInOverflow());
    QSignalSpy styles(header, &HeaderStripModel::candleStyleSelected);
    strip->click("headerMore");
    auto *menu = header->overflowMenu();
    ASSERT_TRUE(menu->isVisible());
    auto *stylesMenu = menu->findChild<QMenu *>("controlsCandleStyles");
    ASSERT_TRUE(stylesMenu);
    EXPECT_TRUE(stylesMenu->actions()[header->candleStyle()]->isChecked());
    clickSubmenuEntry(menu, stylesMenu, stylesMenu->actions()[1]);
    closeMenus();
    EXPECT_EQ(styles.size(), 1);
    EXPECT_EQ(header->candleStyle(), 1);
    EXPECT_EQ(renderer.candles()->candleStyle(), 1);
    renderer.candles()->setCandleStyle(0);
    controls->syncNow();
    EXPECT_EQ(header->candleStyle(), 0);
    emit menu->aboutToShow();
    EXPECT_TRUE(menu->findChild<QMenu *>("controlsCandleStyles")->actions()[0]->isChecked());
    EXPECT_EQ(styles.size(), 1) << "chart synchronization must not emit user choices";
}

TEST_F(ChartControls, OverflowSliderDragsAndSharesTheStripsAndTheChartsState) {
    strip->resize(640);
    ASSERT_TRUE(header->modeSpecificInOverflow());
    QSignalSpy ranges(header, &HeaderStripModel::liquidityRangeEdited);
    header->openMenu("overflow", strip->control("headerMore"));
    auto *menu = header->overflowMenu();
    QPointer<LiquidityRangeSlider> slider = menu->findChild<LiquidityRangeSlider *>("overflowRangeSlider");
    auto *label = menu->findChild<QLabel *>("overflowRangeLabel");
    ASSERT_TRUE(slider && label);
    EXPECT_TRUE(menu->findChildren<QDoubleSpinBox *>().isEmpty());
    EXPECT_EQ(label->text(), header->liqText());
    EXPECT_DOUBLE_EQ(slider->low(), header->liquidityRange().low());
    EXPECT_DOUBLE_EQ(slider->high(), header->liquidityRange().high());
    EXPECT_DOUBLE_EQ(slider->endLo(), header->liquidityRange().endLo());
    EXPECT_DOUBLE_EQ(slider->endHi(), header->liquidityRange().endHi());
    const auto previous = t.reloadSensitivity("BTC-USD");
    const QPoint start(int(slider->xOf(slider->low())), slider->height() / 2);
    const QPoint target = start + QPoint(30, 0);
    QTest::mousePress(slider, Qt::LeftButton, {}, start);
    ASSERT_TRUE(slider->dragging());
    QMouseEvent move(QEvent::MouseMove, QPointF(target), slider->mapToGlobal(QPointF(target)), Qt::NoButton,
                     Qt::LeftButton, {});
    QApplication::sendEvent(slider, &move);
    QTest::qWait(20);
    ASSERT_TRUE(slider) << "updates during a live drag must keep the editor";
    EXPECT_TRUE(menu->isVisible()) << "the QWidgetAction must allow mouse dragging";
    EXPECT_GT(model->settings().sensitivityMin, previous ? previous->min : 0.05);
    EXPECT_EQ(bool(t.reloadSensitivity("BTC-USD")), bool(previous)) << "drag is process-only until release";
    EXPECT_DOUBLE_EQ(header->liquidityRange().low(), slider->low());
    EXPECT_EQ(label->text(), header->liqText());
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
    EXPECT_EQ(label->text(), header->liqText());
    EXPECT_EQ(ranges.size(), edits) << "model synchronization must not emit user edits";
    header->liquidityStep(0, 1, false); // a strip edit moves the menu's slider too
    EXPECT_DOUBLE_EQ(slider->low(), header->liquidityRange().low());
    EXPECT_DOUBLE_EQ(model->settings().sensitivityMin, header->liquidityRange().low());
    header->setBaseAssetSymbol("ETH-USD");
    EXPECT_EQ(label->text(), header->liqText());
    EXPECT_TRUE(label->text().endsWith(" ETH"));
    EXPECT_TRUE(slider->toolTip().contains("ETH per cell"));
    // The chart detaching mid-drag (owner decision): the drag is ignored, the range snaps
    // back to its value at the drag's start, nothing is committed or persisted, the slider
    // is blocked, a late release does nothing, and a sync after reattaching is accepted.
    const double startLow = slider->low(), startHigh = slider->high();
    const auto stored = t.reloadSensitivity("BTC-USD");
    ASSERT_TRUE(stored);
    const QPoint from(int(slider->xOf(slider->low())), slider->height() / 2);
    QTest::mousePress(slider, Qt::LeftButton, {}, from);
    QMouseEvent drag(QEvent::MouseMove, QPointF(from + QPoint(20, 0)), slider->mapToGlobal(QPointF(from + QPoint(20, 0))),
                     Qt::NoButton, Qt::LeftButton, {});
    QApplication::sendEvent(slider, &drag);
    ASSERT_TRUE(slider->dragging());
    ASSERT_NE(slider->low(), startLow);
    const int beforeDetach = ranges.size();
    controls->setRenderer(nullptr);
    EXPECT_FALSE(slider->dragging());
    EXPECT_FALSE(slider->isEnabled()) << "blocked while detached";
    EXPECT_DOUBLE_EQ(slider->low(), startLow);
    EXPECT_DOUBLE_EQ(slider->high(), startHigh);
    EXPECT_DOUBLE_EQ(header->liquidityRange().low(), startLow);
    EXPECT_DOUBLE_EQ(model->settings().sensitivityMin, startLow) << "the chart's range is back too";
    for (int i = beforeDetach; i < ranges.size(); ++i) EXPECT_FALSE(ranges[i][2].toBool()) << "no final edit";
    EXPECT_DOUBLE_EQ(t.reloadSensitivity("BTC-USD")->min, stored->min) << "nothing persisted";
    const int afterDetach = ranges.size();
    QTest::mouseRelease(slider, Qt::LeftButton, {}, from + QPoint(20, 0));
    EXPECT_EQ(ranges.size(), afterDetach) << "the late release is ignored";
    EXPECT_DOUBLE_EQ(slider->low(), startLow);
    controls->setRenderer(chart.get());
    header->setLiquidityRange(0.01, 100, 0.25, 25);
    EXPECT_DOUBLE_EQ(header->liquidityRange().low(), 0.25) << "a chart sync is accepted after reattaching";
    EXPECT_DOUBLE_EQ(slider->low(), 0.25);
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
        EXPECT_EQ(entries.count("Quick Search"), 1);
        EXPECT_EQ(entries.count("Screenshot"), 1);
        EXPECT_FALSE(entries.contains("Save chart screenshot"));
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
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(shot).center());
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

TEST_F(ChartControls, CandleStyleMenuReachesTheExistingRenderer) {
    UnifiedGridRenderer renderer;
    controls->setRenderer(&renderer);
    strip->click("headerCandleStyle");
    auto *styles = header->controlsMenu()->findChild<QMenu *>("controlsCandleStyles");
    ASSERT_TRUE(styles);
    ASSERT_TRUE(styles->isVisible()) << "the strip opens the candle style list";
    styles->actions().at(1)->trigger();
    closeMenus();
    EXPECT_EQ(renderer.candles()->candleStyle(), 1);
    EXPECT_EQ(header->candleStyle(), 1);
    QCoreApplication::processEvents();
    EXPECT_EQ(strip->control("headerCandleStyle")->property("text").toString(), "Hollow");
    styles->actions().at(2)->trigger();
    EXPECT_EQ(renderer.candles()->candleStyle(), 2);
    renderer.candles()->setCandleStyle(0);
    QCoreApplication::processEvents();
    EXPECT_EQ(header->candleStyle(), 0);
    controls->setRenderer(nullptr);
    emit header->controlsMenu()->aboutToShow();
    EXPECT_FALSE(styles->menuAction()->isEnabled());
    QCoreApplication::processEvents();
    EXPECT_FALSE(strip->control("headerCandleStyle")->isEnabled());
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
    auto *gear = header->chartMenu();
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

// MENU-2: one gear entry opens the settings dialog (it was two names for one
// dialog on different tabs).
TEST_F(ChartControls, GearHasOneSettingsDialogEntry) {
    QStringList opened;
    HeatmapChartControls::MenuHooks hooks;
    hooks.openSettings = [&](const QString &tab) { opened << tab; };
    controls->setMenuHooks(hooks);
    emit header->chartMenu()->aboutToShow();
    const auto entries = menuEntries(header->chartMenu());
    EXPECT_EQ(entries.filter(QRegularExpression("settings\\.\\.\\.$", QRegularExpression::CaseInsensitiveOption)),
              QStringList{"Chart settings..."});
    for (auto *action : header->chartMenu()->actions())
        if (!action->menu() && !action->isSeparator() && action->text().endsWith("settings...")) action->trigger();
    EXPECT_EQ(opened, QStringList{"Chart"});
}

// MENU-4: each overlay switch sits in one group with its parameters, set apart
// by a separator on both sides.
TEST_F(ChartControls, GearGroupsEachOverlaySwitchWithItsParameters) {
    controls->setMenuHooks({});
    emit header->chartMenu()->aboutToShow();
    QList<QAction *> shown;
    for (auto *action : header->chartMenu()->actions()) if (action->isVisible()) shown << action;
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
    EXPECT_FALSE(header->modeState().tickLayerOn()) << "disabled while the heatmap and the footprint are off";
    EXPECT_TRUE(header->tickToolTip().contains("Enable the heatmap or footprint layer"));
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
    emit header->chartMenu()->aboutToShow();
    menuAction(header->chartMenu(), "chartMenuCandleStylePreset", 1)->trigger();
    EXPECT_FALSE(menuAction(header->chartMenu(), "chartMenuCandleStylePreset", 1)->isEnabled()) << "no chart";
    emit header->controlsMenu()->aboutToShow();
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
    qml_register_types_Sentinel_Charts();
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
    EXPECT_EQ(layers->cvdStripPx(), 0); EXPECT_EQ(layers->cvdReset(), "day"); EXPECT_EQ(layers->cvdStyle(), "line");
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
    EXPECT_EQ(store.reload().cvdReset, "day");
    for (const auto* removed : {"utcDay", "tpoSession", "none"}) {
        store.settings.setValue("heatmap/main/cvdReset", removed);
        EXPECT_EQ(store.reload().cvdReset, "day");
        store.settings.setValue("layouts/lab/heatmap/main/cvdReset", removed);
        EXPECT_EQ(store.store.restoreLayout("lab", "main", store.config).cvdReset, "day");
    }
    HeatmapSettingsModel model(store.store, "main", store.config);
    UnifiedGridRenderer renderer;
    HeatmapChartControls controls(&model); controls.setRenderer(&renderer);
    EXPECT_EQ(renderer.layers()->cvdReset(), "day");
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
    EXPECT_EQ(renderer.agentPort().footprintSettings()["flowFooter"], true);
    ASSERT_TRUE(model.apply(ChartAgentPort::footprintPatch({{"flowFooter", false}}), false).isEmpty()); controls.syncNow();
    EXPECT_FALSE(renderer.layers()->flowFooter()); EXPECT_TRUE(store.reload().flowFooter);
    HeatmapSettingsModel restarted(store.store, "main", store.config);
    UnifiedGridRenderer second;
    HeatmapChartControls restored(&restarted); restored.setRenderer(&second);
    EXPECT_TRUE(second.layers()->flowFooter());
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
    EXPECT_EQ(footer->height(), chart::FlowFooterLayout::height);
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
    EXPECT_EQ(divider->width(), renderer->width()) << "both pane dividers span the price canvas";
    renderer->layers()->setCvdStripPx(0); renderer->layers()->setFlowFooter(false);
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
