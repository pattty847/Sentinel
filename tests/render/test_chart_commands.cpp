// Real chart scene and event delivery, with no network, recording or system clipboard.
#include "../support/TestPaths.hpp"
#include "GoldenFlowSource.hpp"
#include "MainWindowGpu.h"
#include "UnifiedGridRenderer.h"
#include "config/GuiConfigStore.hpp"
#include "drawing/DrawingEditor.hpp"
#include "heatmap/HeatmapChartSettings.hpp"
#include "mainwindow/MainChartPreferences.hpp"
#include "mainwindow/HeatmapChartControls.hpp"
#include "mainwindow/QmlSceneController.h"
#include "models/ChartInstrument.hpp"
#include "models/PriceAxisModel.hpp"
#include "models/TimeAxisModel.hpp"
#include "render/ChartPaneItem.hpp"
#include "render/PaneRenderSource.hpp"
#include "render/PaperTradeOverlayModel.hpp"
#include "themes/FontManager.hpp"
#include "themes/HeaderMenuStyle.hpp"
#include "themes/ThemeManager.hpp"
#include "widgets/ChartDock.hpp"
#include "widgets/HeaderStripModel.hpp"
#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QQmlContext>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTimeZone>
#include <QWheelEvent>
#include <gtest/gtest.h>
#include <cmath>
#include <memory>
#include <optional>
#include <vector>

struct MainWindowSymbolLifecyclePeer {
    static void prepareCapture(MainWindowGPU& window) {
        // This fixture places the chart itself. Avoid the delayed workspace restore
        // moving it during input. A plain symbol makes the filename valid on Windows.
        window.m_firstShow = false;
        window.m_currentSymbol = "BTC-USD";
    }
    static QString saveOnly(MainWindowGPU& window) { return window.saveChartScreenshot(); }
};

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

    void key(Qt::Key code, Qt::KeyboardModifiers mods = {}) { QTest::keyClick(view, code, mods); }
    QQuickItem* entry() const { return root->findChild<QQuickItem*>("intervalField"); }
    bool editing() const { return entry() && entry()->hasActiveFocus(); }
};

// A focused plot with held candles and an injected frame clock. Keys go through the window.
class ChartNavigation : public ChartKeys {
protected:
    static constexpr qint64 minute = 60'000, origin = 1'700'000'040'000;
    CandleSeriesBuffer buffer;
    UnifiedGridRenderer* canvas = nullptr;
    chart::ChartViewQml* camera = nullptr;
    qint64 now = 1000;

    void SetUp() override {
        ChartKeys::SetUp();
        if (HasFatalFailure()) return;
        canvas = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
        ASSERT_TRUE(canvas);
        camera = canvas->view();
        canvas->setZoomClockForTest([this] { return now; });
        // The older candles trade ten times higher than the newest 130.
        std::vector<CandleSeriesBuffer::CandleBar> bars;
        for (int i = 0; i < 300; ++i) {
            const auto t = origin + i * minute;
            const double base = i < 170 ? 1000 : 100;
            bars.push_back({t, t + minute, base, base + 5, base - 5, base + 1, 1.0});
        }
        buffer.applyHistory("BTC-USD", minute, bars);
        canvas->setActiveSymbol("BTC-USD");
        camera->setTimeframe(minute);
        canvas->setCandleBuffer(&buffer);
        place();
        ASSERT_TRUE(QTest::qWaitFor([&] { return canvas->currentTimeAxisMapping().valid; }));
    }
    void TearDown() override {
        if (!canvas) return;
        canvas->setCandleBuffer(nullptr);
        canvas->setZoomClockForTest({});
    }
    // A detached view of old candles with a manual price.
    void place() {
        camera->setAutoPriceScale(false);
        camera->enableAutoScroll(false);
        camera->setViewport(origin + 20 * minute, origin + 120 * minute, 900, 1100);
    }
    qint64 moved() const { return camera->getVisibleTimeStart() - (origin + 20 * minute); }
    void frame(qint64 ms) {
        now += ms;
        canvas->ensurePolished();
    }
    void frames(qint64 ms) {
        frame(0);
        for (qint64 t = 0; t < ms; t += 10) frame(10);
    }
    void send(QEvent::Type type, int code, Qt::KeyboardModifiers mods = {}, bool repeat = false) {
        QKeyEvent event(type, code, mods, QString(), repeat);
        QCoreApplication::sendEvent(view, &event);
    }
    // The shared time cursor reads the column of scene point `at`: the move has arrived.
    bool pointsAt(QPoint at) const {
        const auto read = camera->readout().pointedPosition();
        const auto cam = canvas->rasterCameraNow();
        return read && std::abs(cam.xDev(*read) / cam.dpr - canvas->mapFromScene(at).x()) <= 3;
    }
    // One real move each, from the price plot to the CVD title, each awaited and never repeated:
    // the pointer then rests. Returns where, or nothing when a move did not arrive.
    std::optional<QPoint> restOnCvdTitle(const QQuickItem* pane, const QObject* tip) {
        const auto over = [tip] { return tip->property("pointerItem").value<QQuickItem*>() != nullptr; };
        const auto outside = canvas->mapToScene({200, 120}).toPoint(), at = pane->mapToScene({20, 12}).toPoint();
        QTest::mouseMove(view, outside);
        if (!QTest::qWaitFor([&] { return pointsAt(outside) && !over(); })) return std::nullopt;
        QTest::mouseMove(view, at);
        if (!QTest::qWaitFor([&] { return pointsAt(at) && over(); })) return std::nullopt;
        return at;
    }
    // The view keys do nothing, whatever owns the keyboard now.
    void expectNoViewKeys(const char* owner) {
        SCOPED_TRACE(owner);
        const bool follow = camera->autoScrollEnabled(), automatic = camera->autoPriceScale();
        const auto start = camera->getVisibleTimeStart(), end = camera->getVisibleTimeEnd();
        for (int code : {Qt::Key_F, Qt::Key_Left, Qt::Key_Right}) {
            QTest::keyPress(view, Qt::Key(code));
            frames(400);
            QTest::keyRelease(view, Qt::Key(code));
        }
        QTest::keyPress(view, Qt::Key_A, Qt::ShiftModifier);
        frames(400);
        QTest::keyRelease(view, Qt::Key_A, Qt::ShiftModifier);
        EXPECT_EQ(camera->getVisibleTimeStart(), start);
        EXPECT_EQ(camera->getVisibleTimeEnd(), end);
        EXPECT_EQ(camera->autoScrollEnabled(), follow);
        EXPECT_EQ(camera->autoPriceScale(), automatic);
    }
};

// The chart as QML wires it: the candle toggle and the candle style reach the time guide.
TEST_F(ChartNavigation, TheTimeGuideReadsTheHoveredCandlesStartWhileCandlesAreDrawn) {
    canvas->candles()->setCrosshair(heatmap::HeatmapChartSettings{});
    const auto start = origin + 60 * minute;
    const auto guide = [&] { return canvas->paneRenderSource()->crosshairTime; };
    const auto onCandle = [&] { return guide().shown && qint64(guide().timeMs) == start; };
    const auto free = [&] { return guide().shown && guide().timeMs > double(start) && guide().timeMs < double(start + minute); };
    // The middle of the candle, again until the plot has its final width.
    ASSERT_TRUE(QTest::qWaitFor([&] {
        const auto cam = canvas->currentFrameContext().raster;
        const double x = cam.xDev(double(start) + 0.5 * double(minute)) / cam.dpr;
        QTest::mouseMove(view, canvas->mapToScene({x, 120}).toPoint());
        return onCandle();
    }));
    EXPECT_TRUE(camera->readout().hasBar());
    ASSERT_TRUE(root->setProperty("candlesEnabled", false));
    EXPECT_TRUE(QTest::qWaitFor(free)) << "nothing drawn to stand on";
    ASSERT_TRUE(root->setProperty("candlesEnabled", true));
    EXPECT_TRUE(QTest::qWaitFor(onCandle));
    canvas->candles()->setCandleStyle(2);
    EXPECT_TRUE(QTest::qWaitFor(free)) << "a line has no wick";
    canvas->candles()->setCandleStyle(0);
    EXPECT_TRUE(QTest::qWaitFor(onCandle));
}

// The axis as QML binds it: a switch to a small price on the daily chart, with no heatmap tick.
TEST_F(ChartNavigation, TheBoundPriceAxisLabelsASmallPriceAfterASwitchAndAZoom) {
    constexpr qint64 day = 86'400'000, first = origin / day * day;
    CandleSeriesBuffer daily;
    for (const auto& [symbol, price] : {std::pair<QString, double>{"ETH-USD", 1614}, {"FARTCOIN-USD", .0715}}) {
        std::vector<CandleSeriesBuffer::CandleBar> bars;
        for (int i = 0; i < 120; ++i)
            bars.push_back({first + i * day, first + (i + 1) * day, price * .98, price * 1.03, price * .96, price, 780});
        daily.applyHistory(symbol, day, bars);
    }
    const auto detach = qScopeGuard([&] { canvas->setCandleBuffer(nullptr); });
    canvas->setCandleBuffer(&daily);
    const auto show = [&](const QString& symbol, double lo, double hi) {
        root->setProperty("symbol", symbol);
        canvas->setActiveSymbol(symbol);
        camera->setTimeframe(day);
        camera->setAutoPriceScale(false);
        camera->enableAutoScroll(false);
        camera->setViewport(first, first + 130 * day, lo, hi);
        frame(0);
    };
    const auto labels = [&] {
        std::vector<AxisModel::TickSnapshot> ticks;
        qobject_cast<PriceAxisModel*>(canvas->priceAxisSource())->copyTicks(ticks);
        return ticks;
    };
    ASSERT_TRUE(qobject_cast<PriceAxisModel*>(canvas->priceAxisSource()));
    show("ETH-USD", 1150, 2120);
    EXPECT_GE(labels().size(), 2u);
    for (const auto& [lo, hi] : {std::pair{.0265, .1157}, {.0337504, .096495}, {.069, .073}}) {
        SCOPED_TRACE(testing::Message() << lo << " to " << hi);
        show("FARTCOIN-USD", lo, hi);
        ASSERT_EQ(camera->heatmapTickSize(), 0) << "nothing supplies a tick here";
        const auto ticks = labels();
        ASSERT_GE(ticks.size(), 2u);
        const auto cam = canvas->rasterCameraNow();
        for (const auto& tick : ticks) {
            EXPECT_GE(tick.value, cam.drawnMinPrice - cam.tick);
            EXPECT_LE(tick.value, cam.drawnMaxPrice + cam.tick);
            EXPECT_NEAR(tick.position, cam.yDev(tick.value) / cam.dpr, 1) << "the shared camera's row";
        }
    }
}

TEST_F(ChartNavigation, FFramesTheRecentCandlesOnBothAxes) {
    key(Qt::Key_F, Qt::ShiftModifier);
    key(Qt::Key_F, Qt::ControlModifier);
    EXPECT_EQ(moved(), 0);
    key(Qt::Key_F);
    const auto start = camera->getVisibleTimeStart(), end = camera->getVisibleTimeEnd(), newest = origin + 300 * minute;
    EXPECT_NEAR(double(start), double(origin + 200 * minute), double(minute));
    EXPECT_GE(end, newest + minute) << "the usual right padding";
    EXPECT_LE(end, newest + 10 * minute);
    EXPECT_LT(camera->getMinPrice(), 95);
    EXPECT_GT(camera->getMaxPrice(), 105);
    EXPECT_LT(camera->getMaxPrice(), 200);
    EXPECT_TRUE(camera->autoPriceScale());
    EXPECT_FALSE(camera->autoScrollEnabled());
}

TEST_F(ChartNavigation, FWithoutCandlesLeavesTheViewAlone) {
    canvas->setCandleBuffer(nullptr);
    const auto version = canvas->getViewState()->getViewportVersion();
    key(Qt::Key_F);
    EXPECT_EQ(canvas->getViewState()->getViewportVersion(), version);
    EXPECT_FALSE(camera->autoPriceScale());
}

TEST_F(ChartNavigation, FCountsStockCandlesAcrossAWeekend) {
    constexpr qint64 quarter = 900'000, day = 86'400'000;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int date = 0; date < 58; ++date) // Monday to Friday, ending on a Tuesday
        for (int i = 0; date % 7 < 5 && i < 26; ++i) {
            const qint64 t = 20'000 * day + date * day + (58 + i) * quarter;
            bars.push_back({t, t + quarter, 100, 105, 95, 101, 1.0});
        }
    const qint64 newest = bars.back().timeEndMs, first = bars[bars.size() - 100].timeStartMs;
    buffer.replaceObserved("EQ:ABC", quarter, bars);
    root->setProperty("symbol", "EQ:ABC");
    canvas->setActiveSymbol("EQ:ABC");
    camera->setTimeframe(quarter);
    camera->setViewport(newest - 2000 * quarter, newest - 1900 * quarter, 50, 150);
    key(Qt::Key_F);
    EXPECT_NEAR(double(camera->getVisibleTimeStart()), double(first), double(quarter));
    EXPECT_GT(camera->getVisibleTimeEnd(), newest);
    EXPECT_GT(newest - first, 400 * quarter) << "the fixture spans a weekend";
    const auto start = camera->getVisibleTimeStart();
    key(Qt::Key_Left);
    EXPECT_LT(camera->getVisibleTimeStart(), start) << "stock charts pan too";
}

TEST_F(ChartNavigation, ArrowsAndShiftWasdTapOneStep) {
    struct { Qt::Key code; Qt::KeyboardModifiers mods; int bars; int rise; } taps[] = {
        {Qt::Key_Left, {}, -1, 0},                {Qt::Key_Right, {}, 1, 0},
        {Qt::Key_Up, {}, 0, 1},                   {Qt::Key_Down, {}, 0, -1},
        {Qt::Key_Left, Qt::KeypadModifier, -1, 0}, {Qt::Key_A, Qt::ShiftModifier, -1, 0},
        {Qt::Key_D, Qt::ShiftModifier, 1, 0},     {Qt::Key_W, Qt::ShiftModifier, 0, 1},
        {Qt::Key_S, Qt::ShiftModifier, 0, -1}};
    for (const auto& tap : taps) {
        SCOPED_TRACE(tap.code);
        place();
        camera->enableAutoScroll(true); // no live anchor: the view stays
        ASSERT_EQ(moved(), 0);
        key(tap.code, tap.mods);
        frames(500);
        EXPECT_EQ(moved(), tap.bars * minute);
        EXPECT_NEAR(camera->getMinPrice(), 900 + tap.rise * 10, 1) << "about 5% of the height";
        EXPECT_EQ(camera->autoScrollEnabled(), tap.bars == 0) << "a time move sticks";
    }
}

TEST_F(ChartNavigation, AVerticalTapTakesPriceFromTheAutoScaleAndTheMidLock) {
    camera->setAutoPriceScale(true);
    key(Qt::Key_Up);
    EXPECT_FALSE(camera->autoPriceScale());
    camera->setLockToMid(true);
    key(Qt::Key_S, Qt::ShiftModifier);
    EXPECT_FALSE(camera->lockToMid());
}

TEST_F(ChartNavigation, AHoldFlowsAndStopsOnRelease) {
    QTest::keyPress(view, Qt::Key_Right);
    frames(150);
    EXPECT_EQ(moved(), minute) << "still the tap";
    frames(300);
    const auto early = moved();
    EXPECT_GT(early, minute);
    for (int i = 0; i < 20; ++i) send(QEvent::KeyPress, Qt::Key_Right, {}, true);
    EXPECT_EQ(moved(), early) << "key repeat adds nothing";
    frames(300);
    EXPECT_GT(moved(), early);
    QTest::keyRelease(view, Qt::Key_Right);
    const auto stopped = moved();
    frames(500);
    EXPECT_EQ(moved(), stopped);
}

TEST_F(ChartNavigation, ShiftAPansWhilePlainAAndLStillToggleFollow) {
    for (auto code : {Qt::Key_A, Qt::Key_L}) {
        key(code);
        EXPECT_TRUE(camera->autoScrollEnabled());
        key(code);
        EXPECT_FALSE(camera->autoScrollEnabled());
    }
    EXPECT_EQ(moved(), 0);
    // Shift comes up first, so the held A repeats without it.
    send(QEvent::KeyPress, Qt::Key_Shift, Qt::ShiftModifier);
    send(QEvent::KeyPress, Qt::Key_A, Qt::ShiftModifier);
    send(QEvent::KeyRelease, Qt::Key_Shift);
    for (int i = 0; i < 3; ++i) send(QEvent::KeyPress, Qt::Key_A, {}, true);
    frames(500);
    send(QEvent::KeyRelease, Qt::Key_A);
    EXPECT_FALSE(camera->autoScrollEnabled());
    EXPECT_EQ(moved(), -minute);
}

TEST_F(ChartNavigation, AFocusChangeStopsAHoldAndItsRepeatsDoNotResumeIt) {
    auto* axis = root->findChild<QQuickItem*>("priceAxisControl");
    ASSERT_TRUE(axis);
    QTest::keyPress(view, Qt::Key_Right);
    frames(400);
    const auto stopped = moved();
    axis->forceActiveFocus();
    root->forceActiveFocus(); // back before any frame ran
    send(QEvent::KeyPress, Qt::Key_Right, {}, true);
    frames(400);
    EXPECT_EQ(moved(), stopped);
    QTest::keyRelease(view, Qt::Key_Right);

    // Another window takes the keyboard, and the release with it.
    QTest::keyPress(view, Qt::Key_D, Qt::ShiftModifier);
    frames(400);
    const auto left = moved();
    EXPECT_GT(left, stopped);
    QDialog dialog(&host);
    QLineEdit text(&dialog);
    dialog.open();
    text.setFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return text.hasFocus(); }));
    frames(400);
    EXPECT_EQ(moved(), left);
    dialog.reject();
    host.activateWindow();
    view->requestActivate();
    root->forceActiveFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return view->isActive() && root->hasActiveFocus(); }));
    send(QEvent::KeyPress, Qt::Key_D, Qt::ShiftModifier, true);
    frames(400);
    EXPECT_EQ(moved(), left);
}

TEST_F(ChartNavigation, OtherOwnersKeepTheirKeys) {
    for (const char* name : {"priceAxisControl", "followLiveButton"}) {
        auto* item = root->findChild<QQuickItem*>(name);
        ASSERT_TRUE(item);
        item->forceActiveFocus();
        expectNoViewKeys(name);
    }
    auto* time = root->findChild<QQuickItem*>("timeAxisControl");
    ASSERT_TRUE(time);
    time->forceActiveFocus();
    const auto price = camera->getMinPrice();
    key(Qt::Key_Up);
    EXPECT_EQ(camera->getMinPrice(), price) << "the time axis has no vertical key";
    const auto span = camera->getVisibleTimeEnd() - camera->getVisibleTimeStart();
    key(Qt::Key_Right);
    EXPECT_LT(camera->getVisibleTimeEnd() - camera->getVisibleTimeStart(), span) << "its arrows still zoom";

    root->forceActiveFocus();
    auto* editor = qobject_cast<chart::DrawingEditor*>(camera->drawings());
    ASSERT_TRUE(editor);
    editor->pointer(true);
    expectNoViewKeys("a press or a stroke in progress");
    editor->pointer(false);

    key(Qt::Key_1);
    ASSERT_TRUE(editing());
    expectNoViewKeys("interval entry");
    key(Qt::Key_Escape);
    key(Qt::Key_Slash);
    ASSERT_TRUE(model->searchOpen());
    key(Qt::Key_F);
    key(Qt::Key_A, Qt::ShiftModifier);
    EXPECT_EQ(model->control("headerSymbolField")->property("text").toString().toLower(), "fa");
    expectNoViewKeys("search");
    key(Qt::Key_Escape);

    auto* menu = model->chartMenu();
    model->openMenu("chart", model->control("headerSettings"));
    ASSERT_TRUE(QTest::qWaitFor([&] { return QApplication::activePopupWidget() == menu; }));
    expectNoViewKeys("a menu");
    menu->close();
}

TEST_F(ChartNavigation, APressOnThePlotOrALowerPaneReturnsTheKeys) {
    canvas->layers()->writeFlowFooter(true);
    auto* pane = root->findChild<QQuickItem*>("flowFooterPane");
    auto* axis = root->findChild<QQuickItem*>("priceAxisControl");
    ASSERT_TRUE(pane && axis);
    ASSERT_TRUE(QTest::qWaitFor([&] { return pane->isVisible(); }));
    const auto inPane = pane->mapToScene({200, pane->height() / 2}).toPoint();
    for (const auto at : {canvas->mapToScene({200, 200}).toPoint(), inPane}) {
        axis->forceActiveFocus();
        QTest::mouseClick(view, Qt::LeftButton, {}, at);
        EXPECT_TRUE(root->hasActiveFocus());
        const auto before = moved();
        key(Qt::Key_Left);
        EXPECT_EQ(moved(), before - minute);
    }
}

// The production paper overlay with a simulated long position at $100. Nothing here can place
// an order: the model has no trading client, and a request would show in `requests`.
class RiskDrag : public ChartNavigation {
protected:
    PaperTradeOverlayModel* paper = nullptr;
    std::unique_ptr<QSignalSpy> requests;

    void SetUp() override {
        ChartNavigation::SetUp();
        if (HasFatalFailure()) return;
        paper = root->findChild<PaperTradeOverlayModel*>("paperTradeOverlayModel");
        ASSERT_TRUE(paper);
        requests = std::make_unique<QSignalSpy>(paper, &PaperTradeOverlayModel::applyAttachedRiskRequested);
        paper->onPositionUpdated({"BTC-USD", 0.3, 100.0, 0.0, 0.0});
    }
    // A resting chart. The overlay re-reads the scale when the view changes, which is before the
    // changed view is drawn, and on each live tick after that. This fixture has no feed, so it
    // sends the one tick that brings the overlay to rest on the drawn frame.
    void reset() {
        paper->discardStagedRisk();
        camera->setAutoPriceScale(false);
        camera->enableAutoScroll(false);
        camera->setViewport(origin + 20 * minute, origin + 120 * minute, 90, 110);
        root->forceActiveFocus();
        ASSERT_TRUE(drawn());
        emit canvas->liveRenderTick();
    }
    // Lets the window draw until its published frame shows the stored view.
    bool drawn() {
        return QTest::qWaitFor([&] {
            const auto frame = canvas->currentFrameContext();
            return frame.viewportTimeStart == camera->getVisibleTimeStart() &&
                   frame.viewportTimeEnd == camera->getVisibleTimeEnd() &&
                   frame.viewportMinPrice == camera->getMinPrice() && frame.viewportMaxPrice == camera->getMaxPrice();
        });
    }
    // A held key as the app sees it: each step of the pan is drawn before the next one.
    void drawnFrames(qint64 ms) {
        frame(0);
        for (qint64 t = 0; t < ms; t += 20) {
            frame(20);
            ASSERT_TRUE(drawn());
        }
    }
    static QQuickItem* visual(QQuickItem* parent, const QString& name) {
        if (parent->objectName() == name) return parent;
        for (auto* child : parent->childItems())
            if (auto* found = visual(child, name)) return found;
        return nullptr;
    }
    QString leg() const { return paper->riskState()["draggingLeg"].toString(); }
    double staged(const QString& wanted) const {
        return paper->riskState()[wanted == "tp" ? "takeProfitPrice" : "stopLossPrice"].toDouble();
    }
    // Presses the TP or SL launcher where it is on screen now.
    void grab(const QString& wanted, QPoint& at) {
        auto* row = visual(root, "positionActionRow");
        ASSERT_TRUE(row && row->isVisible());
        at = row->mapToScene({wanted == "tp" ? 8 : row->width() - 8, row->height() / 2}).toPoint();
        QTest::mousePress(view, Qt::LeftButton, {}, at);
        ASSERT_EQ(leg(), wanted);
        ASSERT_TRUE(root->hasActiveFocus()) << "the drag leaves the plot focused";
    }
    // Moves the grabbed leg to its own side of the entry price.
    void pull(const QString& wanted, QPoint& at, double& price) {
        at += QPoint(0, wanted == "tp" ? -60 : 60);
        QTest::mouseMove(view, at);
        price = staged(wanted);
        ASSERT_TRUE(wanted == "tp" ? price > 100 : price > 0 && price < 100) << price;
    }
    std::vector<double> bounds() const {
        return {double(camera->getVisibleTimeStart()), double(camera->getVisibleTimeEnd()), camera->getMinPrice(),
                camera->getMaxPrice()};
    }
};

TEST_F(RiskDrag, ADragThatIsUnderWayWithholdsTheViewKeys) {
    for (const QString& wanted : {QString("tp"), QString("sl")}) {
        SCOPED_TRACE(wanted.toStdString());
        ASSERT_NO_FATAL_FAILURE(reset());
        QPoint at;
        double price = 0;
        ASSERT_NO_FATAL_FAILURE(grab(wanted, at));
        ASSERT_NO_FATAL_FAILURE(pull(wanted, at, price));
        const auto before = bounds();
        expectNoViewKeys("a risk drag");
        for (auto code : {Qt::Key_W, Qt::Key_S, Qt::Key_D}) key(code, Qt::ShiftModifier);
        key(Qt::Key_Up);
        // A held Shift+A that loses Shift: no pan, and no follow from its plain repeats.
        send(QEvent::KeyPress, Qt::Key_A, Qt::ShiftModifier);
        send(QEvent::KeyRelease, Qt::Key_Shift);
        for (int i = 0; i < 3; ++i) send(QEvent::KeyPress, Qt::Key_A, {}, true);
        EXPECT_FALSE(camera->autoScrollEnabled());
        send(QEvent::KeyRelease, Qt::Key_A);
        // This one stays down past the end of the drag.
        send(QEvent::KeyPress, Qt::Key_Up);
        frames(400);
        EXPECT_EQ(bounds(), before);
        ASSERT_TRUE(drawn()); // the price is read from the drawn scale
        QTest::mouseMove(view, at + QPoint(5, 0));
        EXPECT_DOUBLE_EQ(staged(wanted), price) << "the same height is still the same price";

        QTest::mouseRelease(view, Qt::LeftButton, {}, at + QPoint(5, 0));
        EXPECT_TRUE(leg().isEmpty());
        EXPECT_TRUE(paper->riskConfirmVisible()) << "still waits for Confirm";
        EXPECT_EQ(requests->count(), 0);
        send(QEvent::KeyPress, Qt::Key_Up, {}, true);
        frames(400);
        EXPECT_EQ(bounds(), before) << "a repeat is not a new press";
        send(QEvent::KeyRelease, Qt::Key_Up);
        key(Qt::Key_Left);
        EXPECT_EQ(moved(), -minute);
        key(Qt::Key_F);
        EXPECT_TRUE(camera->autoPriceScale());
    }
}

TEST_F(RiskDrag, ADragThatBeginsStopsAHeldPan) {
    struct { Qt::Key code; Qt::KeyboardModifiers mods; const char* leg; } holds[] = {
        {Qt::Key_Right, {}, "tp"}, {Qt::Key_W, Qt::ShiftModifier, "tp"},
        {Qt::Key_Right, {}, "sl"}, {Qt::Key_W, Qt::ShiftModifier, "sl"}};
    for (const auto& hold : holds) {
        SCOPED_TRACE(testing::Message() << hold.leg << " key=" << int(hold.code));
        ASSERT_NO_FATAL_FAILURE(reset());
        QTest::keyPress(view, hold.code, hold.mods);
        const auto tapped = bounds();
        ASSERT_NO_FATAL_FAILURE(drawnFrames(400));
        ASSERT_NE(bounds(), tapped) << "the pan flows";
        QPoint at;
        double price = 0;
        ASSERT_NO_FATAL_FAILURE(grab(hold.leg, at));
        const auto stopped = bounds();
        ASSERT_NO_FATAL_FAILURE(pull(hold.leg, at, price));
        frames(400);
        send(QEvent::KeyPress, hold.code, hold.mods, true);
        frames(400);
        EXPECT_EQ(bounds(), stopped);
        ASSERT_TRUE(drawn());
        at += QPoint(5, 0);
        QTest::mouseMove(view, at);
        EXPECT_DOUBLE_EQ(staged(hold.leg), price) << "the same height is still the same price";
        QTest::mouseRelease(view, Qt::LeftButton, {}, at);
        EXPECT_TRUE(leg().isEmpty());
        send(QEvent::KeyPress, hold.code, hold.mods, true);
        frames(400);
        EXPECT_EQ(bounds(), stopped) << "ending the drag does not resume the hold";
        QTest::keyRelease(view, hold.code, hold.mods);
        QTest::keyPress(view, hold.code, hold.mods);
        frames(400);
        EXPECT_NE(bounds(), stopped) << "a new press pans again";
        QTest::keyRelease(view, hold.code, hold.mods);
        EXPECT_EQ(requests->count(), 0);
    }
}

TEST_F(ChartNavigation, AnExecutionAxisKeepsItsArrowStepsAndHasNoFit) {
    root->setProperty("symbol", "TICK:BTC-USD");
    canvas->setActiveSymbol("TICK:BTC-USD");
    camera->setAutoPriceScale(false);
    camera->setViewport(0, 100'000, 50, 150);
    key(Qt::Key_F);
    key(Qt::Key_D, Qt::ShiftModifier);
    EXPECT_EQ(camera->getVisibleTimeStart(), 0);
    key(Qt::Key_Right);
    EXPECT_EQ(camera->getVisibleTimeStart(), 10'000);
    key(Qt::Key_Up);
    EXPECT_NEAR(camera->getMinPrice(), 60, 1e-9);
}

TEST_F(ChartKeys, SlashReusesSearchWithSelectionAndDoesNotReopenWhileTyping) {
    key(Qt::Key_Slash);
    ASSERT_TRUE(model->searchOpen());
    auto* search = model->control("headerSymbolField");
    ASSERT_TRUE(search && search->hasActiveFocus());
    EXPECT_EQ(search->property("selectedText").toString(), model->symbol());
    capture("search", view->grabWindow());
    key(Qt::Key_1);
    key(Qt::Key_Slash);
    key(Qt::Key_5);
    key(Qt::Key_F12);
    EXPECT_EQ(search->property("text").toString(), "1/5");
    EXPECT_FALSE(editing());
    EXPECT_FALSE(QApplication::activeModalWidget());
    key(Qt::Key_Escape);
    EXPECT_TRUE(root->hasActiveFocus());
    EXPECT_FALSE(model->searchOpen());
    QSignalSpy submitted(model, &HeaderStripModel::symbolSubmitted);
    key(Qt::Key_Slash);
    for (char ch : QByteArray("eth-usd")) QTest::keyClick(view, ch);
    key(Qt::Key_Return);
    ASSERT_EQ(submitted.size(), 1);
    EXPECT_EQ(submitted.front().front().toString(), "ETH-USD");
    EXPECT_TRUE(root->hasActiveFocus());
}

TEST_F(ChartKeys, TranslatedSlashIsACommandOnlyWhenItProducesASlash) {
    auto press = [&](int code, Qt::KeyboardModifiers mods, const QString& text) {
        QKeyEvent event(QEvent::KeyPress, code, mods, text);
        QCoreApplication::sendEvent(view, &event);
    };
    press(Qt::Key_Slash, Qt::ShiftModifier, "?");
    press(Qt::Key_Slash, Qt::NoModifier, "-");
    press(Qt::Key_7, Qt::ControlModifier | Qt::ShiftModifier, "/");
    press(Qt::Key_7, Qt::AltModifier | Qt::ShiftModifier, "/");
    press(Qt::Key_7, Qt::MetaModifier | Qt::ShiftModifier, "/");
    EXPECT_FALSE(model->searchOpen());
    press(Qt::Key_7, Qt::ShiftModifier, "/");
    ASSERT_TRUE(model->searchOpen());
    EXPECT_FALSE(editing());
    auto* search = model->control("headerSymbolField");
    ASSERT_TRUE(search && search->hasActiveFocus());
    press(Qt::Key_7, Qt::ShiftModifier, "/");
    EXPECT_EQ(search->property("text").toString(), "/");
    key(Qt::Key_Escape);
    press(Qt::Key_Slash, Qt::ShiftModifier, "/");
    EXPECT_TRUE(model->searchOpen());
    key(Qt::Key_Escape);
    press(Qt::Key_Slash, Qt::KeypadModifier, "/");
    EXPECT_TRUE(model->searchOpen());
}

TEST_F(ChartKeys, MenuOwnsInputWhenOpenAndSymbolSwitchCancelsInterval) {
    auto* menu = model->chartMenu();
    model->openMenu("chart", model->control("headerSettings"));
    ASSERT_TRUE(QTest::qWaitFor([&] { return QApplication::activePopupWidget() == menu; }));
    EXPECT_FALSE(model->acceptsChartKeys());
    key(Qt::Key_1);
    key(Qt::Key_Slash);
    key(Qt::Key_F12);
    EXPECT_FALSE(model->searchOpen());
    EXPECT_FALSE(editing());
    EXPECT_FALSE(QApplication::activeModalWidget());
    menu->close();
    host.activateWindow();
    view->requestActivate();
    root->forceActiveFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return root->hasActiveFocus() && model->acceptsChartKeys(); }));
    key(Qt::Key_1);
    ASSERT_TRUE(editing());
    root->setProperty("symbol", "ETH-USD");
    EXPECT_FALSE(editing());
    EXPECT_TRUE(root->hasActiveFocus());
}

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
    // A style is only a style: the hidden footer stays hidden.
    adaptive->trigger();
    EXPECT_EQ(layers->footerMode(), "adaptive");
    EXPECT_FALSE(layers->flowFooter());
    cells->trigger();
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
    EXPECT_FALSE(layers->flowFooter());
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
    for (auto* action : all->actions()) count += headerMenuLabel(action) == "Order flow";
    EXPECT_EQ(count, 1);
    controls.setRenderer(nullptr);
}

TEST_F(ChartKeys, CandleReadoutPassesHoverAndClicksThroughToThePlot) {
    auto* canvas = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    auto* legend = root->findChild<QQuickItem*>("candleReadout");
    ASSERT_TRUE(canvas && legend && legend->isVisible());
    constexpr qint64 start = 1'700'000'040'000, minute = 60'000;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int i = 0; i < 150; ++i) {
        const auto t = start + i * minute;
        bars.push_back({t, t + minute, 100, 105, 95, 101, 1.0 + i});
    }
    CandleSeriesBuffer buffer;
    buffer.applyHistory("BTC-USD", minute, bars);
    canvas->setActiveSymbol("BTC-USD");
    canvas->view()->setTimeframe(minute);
    canvas->setCandleBuffer(&buffer);
    const auto detach = qScopeGuard([&] { canvas->setCandleBuffer(nullptr); });
    canvas->view()->setViewport(start + 25 * minute, start + 125 * minute, 90, 110);
    ASSERT_TRUE(QTest::qWaitFor([&] { return canvas->currentTimeAxisMapping().valid; }));

    auto& readout = canvas->view()->readout();
    const auto at = [canvas](double x, double y) { return canvas->mapToScene({x, y}).toPoint(); };
    for (bool guides : {true, false}) {
        SCOPED_TRACE(guides ? "crosshair" : "arrow");
        heatmap::HeatmapChartSettings settings;
        settings.crosshair = guides;
        canvas->candles()->setCrosshair(settings);
        model->setCrosshair(guides);

        // Sample two different candles below the legend, then revisit each through its text.
        QTest::mouseMove(view, at(26, 80));
        ASSERT_TRUE(readout.hasBar());
        const auto left = readout.line();
        QTest::mouseMove(view, at(210, 80));
        ASSERT_TRUE(readout.hasBar());
        const auto right = readout.line();
        ASSERT_NE(left, right);
        ASSERT_GT(legend->width(), 210);
        ASSERT_GT(legend->height(), 11);

        // A spurious leave can collapse the legend and restore it within the same mouse move.
        int drops = 0;
        QObject observer;
        QObject::connect(&readout, &chart::CandleReadoutQml::changed, &observer, [&] {
            if (!readout.hasBar()) ++drops;
        });
        QTest::mouseMove(view, at(210, 11));
        EXPECT_EQ(readout.line(), right);
        QTest::mouseMove(view, at(26, 11));
        EXPECT_EQ(readout.line(), left);
        EXPECT_EQ(drops, 0);
        QTest::mouseMove(view, at(26, -10)); // leave the plot for the header
        EXPECT_EQ(readout.line(), readout.title());
        EXPECT_EQ(drops, 1);

        QTest::mousePress(view, Qt::LeftButton, {}, at(26, 11));
        EXPECT_EQ(view->mouseGrabberItem(), canvas);
        QTest::mouseRelease(view, Qt::LeftButton, {}, at(26, 11));
    }
}

// Time to come has the symbol and interval alone. A hole between candles still says so, and a
// candle's values return, in the drawn legend of a pair and of a stock.
TEST_F(ChartKeys, TheLegendIsQuietInTheFutureAndStillNamesAGap) {
    auto* canvas = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    auto* drawn = root->findChild<QQuickItem*>("candleReadoutFirst");
    ASSERT_TRUE(canvas && drawn);
    auto& readout = canvas->view()->readout();
    CandleSeriesBuffer buffer;
    const auto detach = qScopeGuard([&] { canvas->setCandleBuffer(nullptr); });
    for (const QString symbol : {"BTC-USD", "EQ:AAPL"}) {
        SCOPED_TRACE(symbol.toStdString());
        const qint64 tf = symbol.startsWith("EQ:") ? 14'400'000 : 86'400'000;
        const qint64 open = QDateTime::currentMSecsSinceEpoch() / tf * tf; // the forming candle
        std::vector<CandleSeriesBuffer::CandleBar> older, newer;
        for (int i = 30; i > 0; --i)
            if (i != 12) (i > 12 ? older : newer).push_back({open - i * tf, open - (i - 1) * tf, 100, 105, 95, 101, 2});
        const CandleSeriesBuffer::CandleBar forming{open, open + tf, 101, 104, 99, 102, 1};
        if (symbol.startsWith("EQ:")) {
            auto page = older;
            page.insert(page.end(), newer.begin(), newer.end());
            page.push_back(forming);
            buffer.replaceObserved(symbol, tf, page);
        } else {
            buffer.applyHistory(symbol, tf, older);
            buffer.applyHistory(symbol, tf, newer);
            buffer.applyUpdate(symbol, tf, forming, 1, false);
        }
        root->setProperty("symbol", symbol);
        canvas->setActiveSymbol(symbol);
        canvas->view()->setTimeframe(tf);
        canvas->setCandleBuffer(&buffer);
        canvas->view()->setAutoPriceScale(false);
        canvas->view()->enableAutoScroll(false);
        canvas->view()->setViewport(open - 25 * tf, open + 15 * tf, 90, 110);
        const auto reads = [&](double bars, const QString& expected) {
            return QTest::qWaitFor([&] {
                const auto cam = canvas->currentFrameContext().raster;
                if (!cam.valid) return false;
                const double x = cam.xDev(double(open) + bars * double(tf)) / cam.dpr;
                QTest::mouseMove(view, canvas->mapToScene({x, 150}).toPoint());
                return expected == "bar" ? readout.hasBar() : !readout.hasBar() && readout.note() == expected;
            });
        };
        ASSERT_TRUE(reads(-5.5, "bar")) << readout.line().toStdString();
        ASSERT_TRUE(reads(-11.5, "No candle data")) << readout.line().toStdString();
        EXPECT_TRUE(drawn->property("text").toString().endsWith("No candle data"));
        ASSERT_TRUE(reads(4.5, "")) << readout.line().toStdString();
        EXPECT_EQ(readout.line(), readout.title());
        EXPECT_EQ(drawn->property("text").toString(), readout.title());
        EXPECT_TRUE(readout.title().endsWith(tf == 86'400'000 ? "1D" : "4h"));
        ASSERT_TRUE(reads(-5.5, "bar")) << "and back to a candle";
    }
}

// The dot names the quote stream and the caution the candles: neither stands in for the other.
// A problem with loaded candles is the triangle and its hover. Without candles the chart says why.
TEST_F(ChartKeys, AStocksFeedShowsItsStreamAndNamesProblemsOnHover) {
    auto* canvas = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    auto* marks = root->findChild<QQuickItem*>("feedMarks");
    auto* line = root->findChild<QQuickItem*>("equityFeedStatus");
    auto* legend = root->findChild<QQuickItem*>("candleReadoutFirst");
    auto* tip = root->findChild<QObject*>("chartDetailToolTip");
    ASSERT_TRUE(canvas && marks && line && legend && tip);
    const double plain = legend->x();
    root->setProperty("symbol", "EQ:AAPL");
    const auto mark = [&](const char* name) {
        auto* item = marks->findChild<QQuickItem*>(name);
        return item && item->isVisible();
    };
    const auto stream = [&] {
        return mark("feedStream") ? marks->findChild<QQuickItem*>("feedStream")->property("text").toString() : QString();
    };
    const auto text = [&] { return line->isVisible() ? line->property("text").toString() : QString(); };
    const auto utc = [](int secondsAgo) {
        return QDateTime::currentDateTimeUtc().addSecs(-secondsAgo).toString("yyyy-MM-dd HH:mm 'UTC'");
    };
    const auto quote = [&](int secondsAgo) { return " · Last 271.34 · " + utc(secondsAgo); };
    const QString when = "source 2026-12-31 21:00 UTC · checked 2026-12-31 21:16 UTC";
    const QString regular = "Yahoo · Regular snapshot · " + when + " · available since 1970 or listing";
    const QString notes = " · 60d · close and volume may differ from daily · extended volume may be missing or zero";
    const QString extended = "Yahoo · 15m extended snapshot · " + when;
    const QString waiting = " · Waiting for first quote", offline = " · Quotes offline";
    struct Case { QString status; bool marked; QString stream, hover, shown; };
    const std::vector<Case> cases{
        {regular + quote(0), true, "LIVE", "", ""},
        {regular + quote(600), true, "", "", ""},   // an old quote
        {regular + quote(-600), true, "", "", ""},  // a time that cannot be
        {regular + " · Last 0 · " + utc(0), true, "", "", ""},
        {regular + waiting, true, "", "", ""},
        {"Yahoo · Regular snapshot · source " + utc(0) + " · checked " + utc(0) + waiting, true, "", "", ""}, // only history is new
        {regular + offline, true, "OFFLINE", "", ""},
        {"Yahoo · Loading…" + waiting, true, "", "", "Loading…"},
        {"Yahoo · Cached snapshot · " + when + " · limited history" + quote(0), true, "LIVE", "Cached\nLimited history", ""},
        {extended + " · gaps / unknown hours" + notes + " · stale / refresh failed" + offline, true, "OFFLINE",
         "Gaps or unknown hours\nStale, refresh failed", ""},
        {"Yahoo · Waiting for Yahoo’s 09:30 ET candle. Check again in a bit." + quote(0) + " · 15m extended snapshot · "
             + when + notes, true, "LIVE", "09:30 ET candle missing", ""},
        {"Yahoo · No supported history · stale / refresh failed" + waiting, true, "", "",
         "No supported history · Stale, refresh failed"},
        {"Yahoo · No supported history" + quote(0), true, "LIVE", "", "No supported history"},
        {"Equity feed stopped. Check the GUI log", true, "OFFLINE", "", "Equity feed stopped. Check the GUI log"},
        {regular + " · a new kind of problem" + quote(0), true, "LIVE", "a new kind of problem", ""},
        // The candles stay when their feed ends.
        {"Equity feed stopped. Check the GUI log", true, "OFFLINE", "Equity feed stopped. Check the GUI log", ""},
        // Not a stock feed's format: shown whole, as an execution notice is.
        {"Offline replay · GAP: executions 4 to 9 are missing", false, "", "", "Offline replay · GAP: executions 4 to 9 are missing"},
        {"Cached · stale · Last 103", false, "", "", "Cached · stale · Last 103"},
        {"", false, "", "", ""},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.status.toStdString());
        model->setEquityStatus(c.status);
        EXPECT_EQ(mark("feedDot"), c.marked);
        EXPECT_EQ(stream(), c.stream);
        EXPECT_EQ(text(), c.shown);
        EXPECT_EQ(marks->property("detail").toString(), c.hover);
        const auto problem = c.hover + c.shown;
        EXPECT_EQ(mark("feedCaution"), c.marked && !problem.isEmpty() && problem != "Loading…");
        if (!c.marked) EXPECT_EQ(legend->x(), plain);
        else EXPECT_GE(legend->x(), marks->x() + marks->width()) << "the marks sit before the title";
    }

    // Silence alone ends LIVE: no new status arrives.
    const auto minute = QDateTime::currentMSecsSinceEpoch() / 60'000 * 60'000;
    model->setEquityStatus(regular + " · Last 271.34 · " +
                           QDateTime::fromMSecsSinceEpoch(minute, QTimeZone::UTC).toString("yyyy-MM-dd HH:mm 'UTC'"));
    ASSERT_EQ(stream(), "LIVE");
    const auto fresh = marks->property("freshMs");
    marks->setProperty("freshMs", int(QDateTime::currentMSecsSinceEpoch() - minute + 1500));
    EXPECT_TRUE(QTest::qWaitFor([&] { return stream().isEmpty(); }, 20'000));
    EXPECT_TRUE(mark("feedDot")) << "a quiet dot, not an outage";
    marks->setProperty("freshMs", fresh);

    const QString healthy = regular + quote(0), problem = cases[9].status;
    // A problem's text on hover, with the plot below still in charge of the pointer. A healthy
    // feed has nothing to add.
    model->setEquityStatus(problem);
    canvas->view()->setTimeframe(86'400'000);
    canvas->view()->setViewport(1'700'000'000'000, 1'710'000'000'000, 90, 110);
    ASSERT_TRUE(QTest::qWaitFor([&] { return canvas->currentTimeAxisMapping().valid; }));
    const auto at = marks->mapToScene({marks->width() / 2, marks->height() / 2}).toPoint();
    const QPoint away = at + QPoint(300, 120);
    const auto shown = [&] { return tip->property("visible").toBool(); };
    auto& readout = canvas->view()->readout();
    // The time the plot reads at the pointer itself, not a position left from before.
    const auto follows = [&](QPoint to) {
        const auto cam = canvas->rasterCameraNow();
        const auto read = readout.pointedPosition();
        return read && std::abs(cam.xDev(*read) / cam.dpr - canvas->mapFromScene(to).x()) <= 1;
    };
    for (const bool guides : {false, true}) {
        SCOPED_TRACE(guides ? "crosshair" : "arrow");
        heatmap::HeatmapChartSettings settings;
        settings.crosshair = guides;
        canvas->candles()->setCrosshair(settings);
        model->setCrosshair(guides);
        QTest::mouseMove(view, away);
        EXPECT_TRUE(follows(away));
        EXPECT_TRUE(QTest::qWaitFor([&] { return !shown(); }));
        QTest::mouseMove(view, at);
        EXPECT_TRUE(follows(at)) << "the plot keeps its hover under the marks";
        ASSERT_TRUE(QTest::qWaitFor(shown));
        EXPECT_TRUE(follows(at)) << "and while the detail is open";
        EXPECT_EQ(tip->property("text").toString(), "Gaps or unknown hours\nStale, refresh failed");
        model->setEquityStatus(healthy); // under a still pointer
        EXPECT_TRUE(QTest::qWaitFor([&] { return !shown(); }));
        model->setEquityStatus(problem);
        EXPECT_TRUE(QTest::qWaitFor(shown));
        QTest::mouseMove(view, at + QPoint(0, -40)); // out of the plot, over the header
        EXPECT_FALSE(readout.pointedPosition());
        EXPECT_TRUE(QTest::qWaitFor([&] { return !shown(); })) << "no detail stays behind";
    }
    QTest::mouseMove(view, at);
    ASSERT_TRUE(QTest::qWaitFor(shown));
    capture("stock-feed-marks", view->grabWindow());
    QTest::mousePress(view, Qt::LeftButton, {}, at);
    EXPECT_EQ(view->mouseGrabberItem(), canvas);
    QTest::mouseRelease(view, Qt::LeftButton, {}, at);
    const auto version = canvas->getViewState()->getViewportVersion();
    QWheelEvent wheel(at, view->mapToGlobal(at), {}, {0, 120}, Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(view, &wheel);
    EXPECT_TRUE(QTest::qWaitFor([&] { return canvas->getViewState()->getViewportVersion() != version; })) << "the wheel zooms";
    QTest::mouseMove(view, away);
    EXPECT_TRUE(follows(away));
    EXPECT_TRUE(QTest::qWaitFor([&] { return !shown(); }));

    // Nothing repeats the problem under the legend. A pair has neither.
    EXPECT_EQ(text(), "");
    QTest::mouseMove(view, at);
    ASSERT_TRUE(QTest::qWaitFor(shown));
    capture("stock-feed-warning", view->grabWindow());
    root->setProperty("symbol", "BTC-USD");
    model->setEquityStatus({});
    EXPECT_TRUE(QTest::qWaitFor([&] { return !shown(); })) << "nor under a pointer that did not move";
    EXPECT_FALSE(mark("feedDot"));
    EXPECT_EQ(legend->x(), plain);
}

// The same passive hover over the CVD title: since when, without taking the pane's gestures.
TEST_F(ChartNavigation, TheCvdTitleTellsItsCoverageOnHoverAndLeavesThePaneItsInput) {
    GoldenFlowSource source;
    canvas->agentPort().bindFlowSource(source);
    canvas->layers()->setCvdReset("day");
    canvas->layers()->setCvdStripPx(96);
    auto* pane = root->findChild<QQuickItem*>("cvdPane");
    auto* tip = root->findChild<QObject*>("chartDetailToolTip");
    ASSERT_TRUE(pane && tip && QTest::qWaitFor([&] { return pane->isVisible() && pane->height() > 60; }));
    const auto rest = restOnCvdTitle(pane, tip);
    ASSERT_TRUE(rest);
    const QPoint at = *rest;
    EXPECT_FALSE(tip->property("visible").toBool()) << "no data, nothing to tell";
    EXPECT_EQ(tip->property("text").toString(), "");
    source.deliver(origin + 100 * minute, 10, 900, 1);
    ASSERT_TRUE(QTest::qWaitFor([&] { return tip->property("visible").toBool(); }));
    EXPECT_TRUE(tip->property("text").toString().startsWith("CVD day since "));
    EXPECT_TRUE(tip->property("text").toString().contains("Partial"));
    EXPECT_TRUE(pointsAt(at)) << "the pane still moves the shared time cursor, to where the pointer is";
    QTest::mouseMove(view, at + QPoint(0, 40)); // the same pane, off its title
    EXPECT_TRUE(QTest::qWaitFor([&] { return !tip->property("visible").toBool(); }));
    EXPECT_TRUE(pointsAt(at)) << "the same column";
    QTest::mouseMove(view, at);
    ASSERT_TRUE(QTest::qWaitFor([&] { return tip->property("pointerItem").value<QQuickItem*>() != nullptr; }));
    const auto start = camera->getVisibleTimeStart();
    QTest::mousePress(view, Qt::LeftButton, {}, at);
    QTest::mouseMove(view, at + QPoint(60, 0));
    QTest::mouseRelease(view, Qt::LeftButton, {}, at + QPoint(60, 0));
    EXPECT_NE(camera->getVisibleTimeStart(), start) << "a drag from the title pans";
    const auto span = camera->getVisibleTimeEnd() - camera->getVisibleTimeStart();
    QWheelEvent wheel(at, view->mapToGlobal(at), {}, {0, 120}, Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(view, &wheel);
    frames(400);
    EXPECT_NE(camera->getVisibleTimeEnd() - camera->getVisibleTimeStart(), span) << "and the wheel zooms time";
}

// History that loads, a new reset rule and another symbol all reach an open detail. The flow goes
// through the chart's real feed, and the pointer never moves once it rests on the title.
TEST_F(ChartNavigation, TheCvdDetailFollowsPublishedCoverageUnderAStillPointer) {
    GoldenFlowSource source;
    canvas->agentPort().bindFlowSource(source);
    canvas->layers()->setCvdReset("day");
    canvas->layers()->setCvdStripPx(96);
    auto* pane = root->findChild<ChartPaneItem*>("cvdPane");
    auto* tip = root->findChild<QObject*>("chartDetailToolTip");
    ASSERT_TRUE(pane && tip && QTest::qWaitFor([&] { return pane->isVisible() && pane->height() > 60; }));
    const auto text = [&] { return tip->property("text").toString(); };
    const auto shown = [&] { return tip->property("visible").toBool(); };
    const auto rest = restOnCvdTitle(pane, tip);
    ASSERT_TRUE(rest);
    EXPECT_EQ(text(), "") << "nothing is loaded";

    source.deliver(origin + 100 * minute, 10, 900, 1);
    ASSERT_TRUE(QTest::qWaitFor(shown)) << "the first data opens the detail";
    const auto late = text();
    EXPECT_TRUE(late.startsWith("CVD day since ")) << late.toStdString();
    EXPECT_TRUE(late.contains("Partial")) << late.toStdString();

    source.deliver(origin + 60 * minute, 40, 900, 1); // older history arrives
    ASSERT_TRUE(QTest::qWaitFor([&] { return pane->coverageDetail() != late; }));
    EXPECT_EQ(text(), pane->coverageDetail()) << "the published start, at once";
    EXPECT_TRUE(text().startsWith("CVD day since ")) << text().toStdString();
    EXPECT_TRUE(shown());

    canvas->layers()->setCvdReset("week");
    EXPECT_EQ(text(), "") << "the posted total still has the other rule";
    ASSERT_TRUE(QTest::qWaitFor([&] { return text().startsWith("CVD week since "); }));
    ASSERT_TRUE(QTest::qWaitFor(shown));

    canvas->setActiveSymbol("ETH-USD");
    EXPECT_EQ(text(), "") << "the old symbol's start never stays";
    EXPECT_TRUE(QTest::qWaitFor([&] { return !shown(); }));
    EXPECT_TRUE(pointsAt(*rest)) << "the pane kept its hover throughout";
}

TEST_F(ChartKeys, ScaleShowsOnlyEnabledDepthAndLeavesThePlotInteractive) {
    auto *canvas = root->findChild<UnifiedGridRenderer *>("unifiedGridRenderer");
    auto *scale = root->findChild<QQuickItem *>("layerReadout");
    auto *ohlc = root->findChild<QQuickItem *>("candleReadout");
    ASSERT_TRUE(canvas && scale && ohlc);
    model->setLayerToggleStates(false, false);
    EXPECT_FALSE(scale->isVisible());
    model->setLayerToggleStates(true, false);
    ASSERT_TRUE(QTest::qWaitFor([&] { return scale->isVisible() && scale->width() > 100; }));
    EXPECT_LE(scale->x() + scale->width(), canvas->width());
    EXPECT_TRUE(scale->x() >= ohlc->width() || scale->y() >= ohlc->height());
    const auto point = scale->mapToScene({scale->width() / 2, 10}).toPoint();
    QTest::mousePress(view, Qt::LeftButton, {}, point);
    EXPECT_EQ(view->mouseGrabberItem(), canvas);
    QTest::mouseRelease(view, Qt::LeftButton, {}, point);
    model->setChartAttached(false);
    EXPECT_FALSE(scale->isVisible());
}

// The candle values wrap to stay beside the key. The key drops below them only where two rows
// are too wide as well, and the two never overlap.
TEST_F(ChartKeys, TheLegendWrapsBesideTheKeyBeforeTheKeyDropsBelow) {
    auto* canvas = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    auto* key = root->findChild<QQuickItem*>("layerReadout");
    auto* legend = root->findChild<QQuickItem*>("candleReadout");
    auto* second = root->findChild<QQuickItem*>("candleReadoutSecond");
    ASSERT_TRUE(canvas && key && legend && second);
    constexpr qint64 start = 1'700'000'040'000, minute = 60'000;
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int i = 0; i < 150; ++i) {
        const auto t = start + i * minute;
        bars.push_back({t, t + minute, 100, 105, 95, 101, 123'456.78});
    }
    CandleSeriesBuffer buffer;
    buffer.applyHistory("BTC-USD", minute, bars);
    canvas->setActiveSymbol("BTC-USD");
    canvas->view()->setTimeframe(minute);
    canvas->setCandleBuffer(&buffer);
    const auto detach = qScopeGuard([&] { canvas->setCandleBuffer(nullptr); });
    canvas->view()->enableAutoScroll(false);
    canvas->view()->setAutoPriceScale(false);
    model->setLayerToggleStates(true, false);
    auto& readout = canvas->view()->readout();
    const double pad = key->property("pad").toDouble();
    double oneRow = 0, twoRows = 0;
    int beside = 0;
    const auto look = [&](double width) {
        SCOPED_TRACE(width);
        root->setWidth(width);
        canvas->view()->setViewport(start + 25 * minute, start + 125 * minute, 90, 110);
        ASSERT_TRUE(QTest::qWaitFor([&] {
            readout.pointAt(canvas->width() / 2, 200);
            return canvas->currentTimeAxisMapping().valid && readout.hasBar() && key->isVisible();
        }));
        const QRectF left(legend->x(), legend->y(), legend->width(), legend->height());
        const QRectF right(key->x(), key->y(), key->width(), key->height());
        EXPECT_FALSE(left.intersects(right));
        EXPECT_LE(right.right(), canvas->width());
        const double room = canvas->width() - key->width() - pad;
        if (!second->isVisible()) {
            oneRow = legend->width();
            if (key->y() > 0 && twoRows > 0) EXPECT_GT(twoRows + 6, room) << "two rows would have fitted";
        } else if (key->y() == 0) {
            ++beside;
            twoRows = legend->width();
            EXPECT_GT(oneRow + 6, room) << "one row still fitted";
            EXPECT_FALSE(root->findChild<QQuickItem*>("candleReadoutFirst")->property("truncated").toBool());
            EXPECT_FALSE(second->property("truncated").toBool());
        }
    };
    ASSERT_NO_FATAL_FAILURE(look(1800));
    EXPECT_FALSE(second->isVisible());
    EXPECT_EQ(key->y(), 0);
    for (double width = 1500; width >= 450; width -= 50) ASSERT_NO_FATAL_FAILURE(look(width));
    EXPECT_GT(beside, 0);
    EXPECT_TRUE(second->isVisible());
    EXPECT_GE(key->y(), legend->height()) << "stacked where nothing else fits";
    ASSERT_NO_FATAL_FAILURE(look(1800));
    EXPECT_FALSE(second->isVisible()) << "one row again";
    EXPECT_EQ(key->y(), 0);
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

TEST_F(ChartKeys, FirstDigitAndMinutesUseTheSameSelectionSignalAsTheStrip) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    QSettings settings(tmp.filePath("settings.ini"), QSettings::IniFormat);
    heatmap::HeatmapSettingsStore store(settings);
    auto* canvas = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    ASSERT_TRUE(canvas);
    QObject::connect(model, &HeaderStripModel::timeframeSelected, &settings, [&](qlonglong ms) {
        EXPECT_TRUE(mainchart::selectTimeframe(store, canvas->view()->controller(), int(ms)));
    });
    QSignalSpy selected(model, &HeaderStripModel::timeframeSelected);
    key(Qt::Key_1);
    ASSERT_TRUE(editing());
    EXPECT_EQ(entry()->property("text").toString(), "1");
    key(Qt::Key_5);
    EXPECT_EQ(entry()->property("text").toString(), "15");
    EXPECT_TRUE(selected.isEmpty());
    EXPECT_FALSE(store.loadTimeframe("main"));
    capture("interval", view->grabWindow());
    key(Qt::Key_Return);
    ASSERT_EQ(selected.size(), 1);
    EXPECT_EQ(selected.first().first().toLongLong(), 900000);
    EXPECT_TRUE(root->hasActiveFocus());
    key(Qt::Key_5);
    key(Qt::Key_Escape);
    EXPECT_EQ(model->timeframeMs(), 900000);
    EXPECT_TRUE(root->hasActiveFocus());
    key(Qt::Key_1);
    key(Qt::Key_5);
    key(Qt::Key_Enter);
    EXPECT_EQ(selected.size(), 1);
    EXPECT_EQ(store.loadTimeframe("main"), 900000);
    EXPECT_EQ(canvas->view()->getCurrentTimeframe(), 900000);
    EXPECT_FALSE(editing());
}

TEST_F(ChartKeys, ClickingTheChartRefocusesItAndClickingAwayDiscardsEntry) {
    auto* axis = root->findChild<QQuickItem*>("priceAxisControl");
    ASSERT_TRUE(axis);
    axis->forceActiveFocus();
    const QPoint body(200, 300);
    QTest::mouseClick(view, Qt::LeftButton, {}, body);
    key(Qt::Key_1);
    ASSERT_TRUE(editing());
    QTest::mouseClick(view, Qt::LeftButton, {}, entry()->mapToScene(entry()->boundingRect().center()).toPoint());
    ASSERT_TRUE(editing());
    key(Qt::Key_5);
    key(Qt::Key_Return, Qt::ControlModifier);
    EXPECT_TRUE(editing());
    QTest::mouseClick(view, Qt::LeftButton, {}, body);
    EXPECT_FALSE(editing());
    EXPECT_EQ(model->timeframeMs(), 1000);
}

TEST_F(ChartKeys, UnitsMustMatchCurrentChoicesAndDisabledChoicesStayDisabled) {
    auto type = [&](const QByteArray& text) {
        for (char ch : text) QTest::keyClick(view, ch);
        key(Qt::Key_Return);
    };
    for (auto [text, ms] : std::initializer_list<std::pair<const char*, qint64>>{
            {"100ms",100}, {"1s",1000}, {"1",60000}, {"5m",300000}, {"15m",900000},
            {"1h",3600000}, {"4h",14400000}, {"1d",86400000}}) {
        SCOPED_TRACE(text);
        type(text);
        EXPECT_FALSE(editing());
        ASSERT_EQ(model->timeframeMs(), ms);
    }
    host.resize(480, 320);
    QCoreApplication::processEvents();
    QSignalSpy selected(model, &HeaderStripModel::timeframeSelected);
    for (auto text : {"2", "100", "60", "0", "500ms", "5s", "15mx", "1w"}) {
        type(text);
        ASSERT_TRUE(editing()) << text;
        EXPECT_TRUE(selected.isEmpty());
        EXPECT_EQ(model->timeframeMs(), 86400000);
        key(Qt::Key_Escape);
    }
    model->setAvailableTimeframes({60000, 86400000});
    type("15");
    EXPECT_TRUE(editing());
    EXPECT_TRUE(selected.isEmpty());
    capture("unavailable", view->grabWindow());
    key(Qt::Key_Escape);
    model->setAvailableTimeframes({});
    model->setProfileState(true, "time");
    model->setProfileLook("30m", "month");
    type("100ms");
    EXPECT_TRUE(editing());
    EXPECT_TRUE(selected.isEmpty());
    key(Qt::Key_Escape);
    model->setAvailableTimeframes(instrument::equityIntervals, true);
    model->setSymbolText("EQ:ABC");
    root->setProperty("symbol", "EQ:ABC");
    type("15");
    EXPECT_FALSE(editing());
    EXPECT_EQ(model->timeframeMs(), 900000);
    type("4h");
    EXPECT_EQ(model->timeframeMs(), 14400000);
    type("1w");
    EXPECT_EQ(model->timeframeMs(), 604800000);
    key(Qt::Key_1);
    QTest::keyClick(view, 'M', Qt::ShiftModifier);
    key(Qt::Key_Return);
    EXPECT_EQ(model->timeframeMs(), 2592000000LL);
    type("1m");
    EXPECT_EQ(model->timeframeMs(), 2592000000LL);
    EXPECT_TRUE(editing());
    key(Qt::Key_Escape);
}

TEST_F(ChartKeys, OnlyAnIdleChartBodyTakesPlainCommands) {
    const auto commands = [&] {
        key(Qt::Key_Slash);
        key(Qt::Key_1);
        key(Qt::Key_F12);
        EXPECT_FALSE(model->searchOpen());
        EXPECT_FALSE(editing());
        EXPECT_FALSE(QApplication::activeModalWidget());
    };
    for (auto mod : {Qt::ShiftModifier, Qt::AltModifier, Qt::ControlModifier, Qt::MetaModifier}) {
        if (mod != Qt::ShiftModifier) key(Qt::Key_Slash, mod); // Shift may produce / on other layouts
        key(Qt::Key_1, mod);
        key(Qt::Key_F12, mod);
        EXPECT_FALSE(editing());
        EXPECT_FALSE(model->searchOpen());
        EXPECT_FALSE(QApplication::activeModalWidget());
    }
    auto* axis = root->findChild<QQuickItem*>("priceAxisControl");
    ASSERT_TRUE(axis);
    axis->forceActiveFocus();
    commands();
    root->forceActiveFocus();
    auto* canvas = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    ASSERT_TRUE(canvas);
    auto* editor = qobject_cast<chart::DrawingEditor*>(canvas->view()->drawings());
    ASSERT_TRUE(editor);
    editor->pointer(true); // router has a pending press or a stroke in progress
    commands();
    editor->pointer(false);
    key(Qt::Key_1);
    ASSERT_TRUE(editing());
    axis->forceActiveFocus();
    EXPECT_TRUE(axis->hasActiveFocus());
    EXPECT_FALSE(editing());
    root->forceActiveFocus();
    root->setProperty("symbol", "TICK:BTC-USD");
    key(Qt::Key_1);
    EXPECT_FALSE(editing());
    root->setProperty("symbol", "BTC-USD");
    key(Qt::Key_1, Qt::KeypadModifier);
    ASSERT_TRUE(editing());
    key(Qt::Key_5, Qt::KeypadModifier);
    key(Qt::Key_Enter, Qt::KeypadModifier);
    EXPECT_EQ(model->timeframeMs(), 900000);
    key(Qt::Key_G, Qt::ControlModifier);
    EXPECT_TRUE(root->property("showTimeGrid").toBool());
}

TEST_F(ChartKeys, StrokeAndDraftKeepTheDrawingKeys) {
    auto* canvas = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    ASSERT_TRUE(canvas);
    canvas->setActiveSymbol("BTC-USD");
    canvas->view()->setTimeframe(60000);
    canvas->view()->setViewport(1'000'000'000, 1'006'000'000, 100, 200);
    ASSERT_TRUE(QTest::qWaitFor([&] { return canvas->currentTimeAxisMapping().valid; }));
    auto mouse = [&](QEvent::Type type, QPointF point, quint64 time) {
        QMouseEvent event(type, point, point, type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                          type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
        event.setTimestamp(time);
        QCoreApplication::sendEvent(canvas, &event);
    };
    mouse(QEvent::MouseButtonPress, {140, 105}, 1000);
    mouse(QEvent::MouseMove, {220, 160}, 1320);
    key(Qt::Key_1);
    key(Qt::Key_Slash);
    ASSERT_TRUE(canvas->hasActiveFocus());
    mouse(QEvent::MouseButtonRelease, {335, 260}, 1360);
    ASSERT_TRUE(canvas->property("drawingDraftActive").toBool());
    key(Qt::Key_1);
    key(Qt::Key_Slash);
    key(Qt::Key_F12);
    EXPECT_TRUE(canvas->hasActiveFocus());
    EXPECT_FALSE(model->searchOpen());
    EXPECT_FALSE(editing());
    EXPECT_FALSE(QApplication::activeModalWidget());
    key(Qt::Key_Escape);
    EXPECT_FALSE(canvas->property("drawingDraftActive").toBool());
    key(Qt::Key_1);
    EXPECT_TRUE(editing());
}

// The pointer magnet's button: beside Drawings, one click or key per change, and nothing else.
TEST_F(ChartNavigation, TheMagnetButtonSwitchesOnlyTheMode) {
    model->setChartAttached(true);
    auto* editor = qobject_cast<chart::DrawingEditor*>(camera->drawings());
    auto* button = root->findChild<QQuickItem*>("headerMagnet");
    auto* drawings = root->findChild<QQuickItem*>("headerDrawings");
    auto* chevron = root->findChild<QQuickItem*>("headerMagnetMenu");
    ASSERT_TRUE(editor && button && drawings && chevron);
    ASSERT_TRUE(QTest::qWaitFor([&] { return button->isVisible() && button->isEnabled(); }));
    const auto edges = [](QQuickItem* item) { return item->mapRectToScene(item->boundingRect()); };
    const auto click = [&] { QTest::mouseClick(view, Qt::LeftButton, {}, edges(button).center().toPoint()); };
    const auto on = [&] { return editor->tools()["magnet"].toBool(); };
    const auto text = [&](const char* name) { return button->property(name).toString(); };
    EXPECT_FALSE(on());
    EXPECT_EQ(text("mark"), "");
    EXPECT_TRUE(text("tip").startsWith("Magnet: snap")) << text("tip").toStdString();
    EXPECT_EQ(text("accessibleName"), "Candle magnet, off");
    EXPECT_TRUE(text("text").isEmpty()) << "an icon";
    root->forceActiveFocus();
    click();
    EXPECT_TRUE(on());
    EXPECT_EQ(text("mark"), "layer") << "the strip's own on mark";
    EXPECT_EQ(text("accessibleName"), "Candle magnet, on");
    EXPECT_TRUE(text("tip").contains("Candle or Hollow")) << "this scene draws no candles";
    editor->setCandleSymbol("BTC-USD");
    EXPECT_TRUE(text("tip").contains("Weak") && text("tip").contains("within 9.5 px")) << text("tip").toStdString();
    EXPECT_TRUE(root->hasActiveFocus()) << "the plot keeps the keyboard";

    editor->invoke("level");
    ASSERT_TRUE(editor->levelArmed());
    const auto history = editor->tools();
    click();
    EXPECT_FALSE(on());
    EXPECT_TRUE(editor->levelArmed());
    EXPECT_EQ(editor->tools()["undo"].toBool(), history["undo"].toBool());
    EXPECT_EQ(editor->tools()["unlocked"].toInt(), history["unlocked"].toInt());
    editor->disarm();

    button->forceActiveFocus(Qt::TabFocusReason);
    for (const auto code : {Qt::Key_Space, Qt::Key_Return}) {
        const bool before = on();
        key(code);
        EXPECT_NE(on(), before);
        EXPECT_TRUE(button->hasActiveFocus());
    }

    auto* controls = root->findChild<QQuickItem*>("headerControls");
    auto* layouts = root->findChild<QQuickItem*>("headerLayouts");
    ASSERT_TRUE(controls && layouts);
    for (const int width : {1300, 700, 480}) {
        SCOPED_TRACE(width);
        host.resize(width, 460);
        QTest::qWait(50);
        const auto at = edges(button);
        EXPECT_EQ(at.size(), QSizeF(28, 28));
        EXPECT_DOUBLE_EQ(at.left() - edges(drawings).right(), 2);
        const auto arrow = edges(chevron);
        EXPECT_EQ(arrow, QRectF(at.right(), at.top(), 21, 28)) << "one control with the button";
        EXPECT_DOUBLE_EQ(edges(layouts).left() - arrow.right(), 2);
        EXPECT_LE(edges(controls).right() + 16, edges(drawings).left() + .5) << "the controls scroll clear of the actions";
        for (const char* command : {"magnet", "magnetStrong", "magnetWeak", "magnet"}) {
            editor->invoke(command); // whatever the state, nothing on the strip moves
            EXPECT_EQ(edges(button), at);
            EXPECT_EQ(edges(chevron), arrow);
        }
    }
    model->setChartAttached(false);
    EXPECT_FALSE(button->isEnabled());
    EXPECT_FALSE(chevron->isEnabled());
}

// The chevron's two choices, by pointer and by key, with the keyboard back where it was.
TEST_F(ChartNavigation, TheMagnetMenuPicksAStrengthAndGivesTheKeyboardBack) {
    model->setChartAttached(true);
    auto* editor = qobject_cast<chart::DrawingEditor*>(camera->drawings());
    auto* button = root->findChild<QQuickItem*>("headerMagnet");
    auto* chevron = root->findChild<QQuickItem*>("headerMagnetMenu");
    auto* menu = root->findChild<QObject*>("magnetMenu");
    auto* weak = root->findChild<QQuickItem*>("magnetWeak");
    auto* strong = root->findChild<QQuickItem*>("magnetStrong");
    ASSERT_TRUE(editor && button && chevron && menu && weak && strong);
    ASSERT_TRUE(QTest::qWaitFor([&] { return chevron->isVisible() && chevron->isEnabled(); }));
    editor->setCandleSymbol("BTC-USD");
    const auto state = [&] {
        const auto tools = editor->tools();
        return QString(tools["magnet"].toBool() ? "on" : "off") + (tools["magnetStrong"].toBool() ? " strong" : " weak");
    };
    const auto shown = [&] { return menu->property("visible").toBool(); };
    const auto click = [&](QQuickItem* item) {
        QTest::mouseClick(view, Qt::LeftButton, {}, item->mapToScene(item->boundingRect().center()).toPoint());
    };
    const auto open = [&] {
        click(chevron);
        return QTest::qWaitFor([&] { return menu->property("opened").toBool() && menu->property("activeFocus").toBool(); });
    };
    const auto closedTo = [&](QQuickItem* owner) {
        return QTest::qWaitFor([&] { return !shown() && owner->hasActiveFocus(); });
    };
    const auto marked = [&](QQuickItem* row) {
        auto* dot = row->findChild<QQuickItem*>("dot");
        return dot && dot->isVisible() && row->property("checked").toBool();
    };

    ASSERT_TRUE(open());
    EXPECT_EQ(state(), "off weak") << "opening decides nothing";
    EXPECT_TRUE(chevron->property("open").toBool());
    EXPECT_TRUE(marked(weak));
    EXPECT_FALSE(marked(strong));
    EXPECT_TRUE(strong->isVisible());
    capture("magnet-menu", view->grabWindow());
    key(Qt::Key_Slash);
    key(Qt::Key_1);
    expectNoViewKeys("the strength menu");
    EXPECT_FALSE(model->searchOpen() || editing());
    EXPECT_TRUE(shown());
    key(Qt::Key_Escape);
    ASSERT_TRUE(closedTo(root));
    EXPECT_EQ(state(), "off weak");
    ASSERT_TRUE(open());
    QTest::mouseClick(view, Qt::LeftButton, {}, QPoint(200, 300));
    ASSERT_TRUE(QTest::qWaitFor([&] { return !shown(); }));
    EXPECT_EQ(state(), "off weak") << "a click elsewhere only closes it";
    root->forceActiveFocus();

    ASSERT_TRUE(open());
    click(strong);
    ASSERT_TRUE(closedTo(root));
    EXPECT_EQ(state(), "on strong");
    EXPECT_TRUE(button->property("checked").toBool());
    for (auto* item : {button, chevron}) {
        const auto tip = item->property("tip").toString();
        EXPECT_TRUE(tip.contains("Strong") && tip.contains("within 14 px")) << tip.toStdString();
    }
    EXPECT_EQ(chevron->property("accessibleName").toString(), "Candle magnet strength, Strong");
    click(button);
    EXPECT_EQ(state(), "off strong");
    click(button);
    EXPECT_EQ(state(), "on strong") << "the last choice";
    ASSERT_TRUE(open());
    EXPECT_TRUE(marked(strong));
    EXPECT_FALSE(marked(weak));
    click(strong); // the current choice again stays chosen
    ASSERT_TRUE(closedTo(root));
    EXPECT_EQ(state(), "on strong");
    EXPECT_TRUE(strong->property("checked").toBool());

    // The plot's keys are back at once.
    key(Qt::Key_A, Qt::ShiftModifier);
    frames(500);
    EXPECT_EQ(moved(), -minute);
    key(Qt::Key_F);
    EXPECT_TRUE(camera->autoPriceScale());
    key(Qt::Key_Slash);
    EXPECT_TRUE(model->searchOpen());
    key(Qt::Key_Escape);
    ASSERT_TRUE(root->hasActiveFocus());

    // An armed level waits through the menu, and still goes when the keyboard moves on.
    editor->invoke("level");
    ASSERT_TRUE(editor->levelArmed());
    ASSERT_TRUE(open());
    click(weak);
    ASSERT_TRUE(closedTo(canvas));
    EXPECT_EQ(state(), "on weak");
    EXPECT_TRUE(editor->levelArmed());
    root->forceActiveFocus();
    EXPECT_FALSE(editor->levelArmed());

    // By key: the current row first, and the chevron has the keyboard again after it.
    editor->invoke("magnet");
    for (const auto code : {Qt::Key_Space, Qt::Key_Return}) {
        SCOPED_TRACE(code);
        const auto before = state();
        chevron->forceActiveFocus(Qt::TabFocusReason);
        key(code);
        auto* current = before.endsWith("strong") ? strong : weak;
        ASSERT_TRUE(QTest::qWaitFor([&] { return current->hasActiveFocus(); }));
        EXPECT_EQ(state(), before);
        key(Qt::Key_Escape);
        ASSERT_TRUE(closedTo(chevron));
        EXPECT_EQ(state(), before);
        key(code);
        ASSERT_TRUE(QTest::qWaitFor([&] { return current->hasActiveFocus(); }));
        key(current == weak ? Qt::Key_Down : Qt::Key_Up);
        key(code);
        ASSERT_TRUE(closedTo(chevron));
        EXPECT_EQ(state(), current == weak ? "on strong" : "on weak");
    }
    key(Qt::Key_Slash);
    EXPECT_TRUE(model->searchOpen()) << "a header button still starts the search";
    key(Qt::Key_Escape);

    ASSERT_TRUE(open());
    model->setChartAttached(false);
    EXPECT_TRUE(QTest::qWaitFor([&] { return !shown(); }));
}

// Opened by a key over a pointer at rest on the other row, the same key again keeps the strength.
TEST_F(ChartNavigation, AStillPointerDoesNotTakeTheRowOfAMagnetMenuOpenedByKey) {
    model->setChartAttached(true);
    auto* editor = qobject_cast<chart::DrawingEditor*>(camera->drawings());
    auto* chevron = root->findChild<QQuickItem*>("headerMagnetMenu");
    auto* menu = root->findChild<QObject*>("magnetMenu");
    auto* weak = root->findChild<QQuickItem*>("magnetWeak");
    auto* strong = root->findChild<QQuickItem*>("magnetStrong");
    ASSERT_TRUE(editor && chevron && menu && weak && strong);
    ASSERT_TRUE(QTest::qWaitFor([&] { return chevron->isVisible() && chevron->isEnabled(); }));
    const auto centre = [](QQuickItem* item) { return item->mapToScene(item->boundingRect().center()).toPoint(); };
    const auto lit = [](QQuickItem* row) { return row->property("highlighted").toBool(); };
    const auto isStrong = [&] { return editor->tools()["magnetStrong"].toBool(); };
    const auto settle = [&] { // several frames: Qt hovers what a frame brings under the pointer
        for (int i = 0; i < 5; ++i) {
            view->update();
            QTest::qWait(30);
        }
    };
    const auto closedTo = [&](QQuickItem* owner) {
        return QTest::qWaitFor([&] { return !menu->property("visible").toBool() && owner->hasActiveFocus(); });
    };
    // Opened by the pointer, the highlight follows it and picks nothing.
    const auto hoverRows = [&] {
        root->forceActiveFocus();
        QTest::mouseClick(view, Qt::LeftButton, {}, centre(chevron));
        settle();
        for (auto* row : {weak, strong, weak}) {
            QTest::mouseMove(view, centre(row));
            settle();
            EXPECT_TRUE(lit(row)) << row->objectName().toStdString();
        }
    };
    hoverRows();
    const QPoint weakAt = centre(weak), strongAt = centre(strong);
    key(Qt::Key_Escape);
    ASSERT_TRUE(closedTo(root));
    EXPECT_FALSE(editor->tools()["magnet"].toBool());

    for (const bool chosen : {false, true}) {
        SCOPED_TRACE(chosen ? "Strong, the pointer on Weak" : "Weak, the pointer on Strong");
        auto* current = chosen ? strong : weak;
        const QPoint other = chosen ? weakAt : strongAt;
        editor->invoke(chosen ? "magnetStrong" : "magnetWeak");
        QTest::mouseMove(view, other);
        settle();
        chevron->forceActiveFocus(Qt::TabFocusReason);
        for (const auto code : {Qt::Key_Space, Qt::Key_Return}) {
            SCOPED_TRACE(code);
            key(code);
            settle();
            EXPECT_TRUE(current->hasActiveFocus() && lit(current));
            key(code);
            ASSERT_TRUE(closedTo(chevron));
            EXPECT_EQ(isStrong(), chosen);
        }
        key(Qt::Key_Space);
        settle();
        QTest::mouseClick(view, Qt::LeftButton, {}, other);
        ASSERT_TRUE(closedTo(chevron));
        EXPECT_EQ(isStrong(), !chosen) << "a click picks the row under it";
    }
    hoverRows();
    EXPECT_FALSE(isStrong());
    key(Qt::Key_Escape);
    EXPECT_TRUE(closedTo(root));
}

TEST_F(ChartKeys, DialogAndTextEditorsKeepTheirInput) {
    key(Qt::Key_1);
    ASSERT_TRUE(editing());
    QDialog dialog(&host);
    QLineEdit text(&dialog);
    dialog.open();
    text.setFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return text.hasFocus(); }));
    QTest::keyClicks(&text, "15/");
    QTest::keyClick(&text, Qt::Key_F12);
    EXPECT_EQ(text.text(), "15/");
    EXPECT_EQ(QApplication::activeModalWidget(), &dialog);
    EXPECT_FALSE(model->searchOpen());
    EXPECT_FALSE(editing());
    dialog.reject();
    host.activateWindow();
    view->requestActivate();
    ASSERT_TRUE(QTest::qWaitFor([&] { return view->isActive(); }));
    key(Qt::Key_5);
    ASSERT_TRUE(editing());
    EXPECT_EQ(entry()->property("text").toString(), "5");
    EXPECT_TRUE(entry()->isVisible());
}

TEST_F(ChartKeys, ShortcutReferenceOpensByKeyboardAndBothMenus) {
    key(Qt::Key_F12);
    QPointer<QDialog> help = qobject_cast<QDialog*>(QApplication::activeModalWidget());
    ASSERT_TRUE(help);
    EXPECT_EQ(help->windowTitle(), "Keyboard Shortcuts");
    QStringList labels;
    for (const auto* label : help->findChildren<QLabel*>()) labels << label->text();
    EXPECT_TRUE(labels.contains("Quick Search"));
    EXPECT_TRUE(labels.contains("Timeframe"));
    EXPECT_TRUE(labels.contains("F12"));
    EXPECT_TRUE(labels.contains("Fit recent candles"));
    EXPECT_TRUE(labels.contains("Arrows or Shift+WASD"));
    EXPECT_FALSE(labels.contains("F2"));
    EXPECT_FALSE(labels.join(' ').contains("Buy"));
    capture("shortcuts", help->grab().toImage());
    QTest::keyClick(help, Qt::Key_Escape);
    EXPECT_TRUE(!help || !help->isVisible());
    auto* action = model->findChild<QAction*>("chartShortcutsAction");
    ASSERT_TRUE(action);
    EXPECT_TRUE(model->chartMenu()->actions().contains(action));
    EXPECT_TRUE(model->controlsMenu()->actions().contains(action));
    model->showControlsMenu();
    auto* controls = model->controlsMenu();
    ASSERT_TRUE(QTest::qWaitFor([&] { return controls->isVisible() && controls->hasFocus(); }));
    controls->setActiveAction(action);
    QTest::keyClick(controls, Qt::Key_Return);
    ASSERT_TRUE(QApplication::activeModalWidget());
    QApplication::activeModalWidget()->close();
}

// A replay feed with no I/O prevents live startup and supplies no recording.
class EmptyFeed final : public EquityFeed {
    struct Worker final : EquitySubscription { void run() override { emit snapshot({}); } };
    std::vector<int64_t> intervals() const override { return {100000}; }
    EquitySubscription* create(const QString&, int64_t) const override { return new Worker; }
};

TEST(ChartScreenshot, OnlySuccessfulCameraAndMenuCommandsCopyTheSavedPixels) {
    ASSERT_EQ(QGuiApplication::platformName(), "offscreen");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    qputenv("SENTINEL_GUI_SCREENSHOT_DIR", dir.path().toUtf8());
    MainWindowGPU window(nullptr, 4800, std::make_unique<EmptyFeed>());
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_TRUE(dock);
    MainWindowSymbolLifecyclePeer::prepareCapture(window);
    window.addDockWidget(Qt::LeftDockWidgetArea, dock);
    window.resize(960, 500);
    window.show();
    auto* view = dock->qquickView();
    auto* header = dock->header();
    ASSERT_TRUE(QTest::qWaitFor([&] { return view->isExposed() && header->control("headerScreenshot"); }));
    auto* camera = header->control("headerScreenshot");
    const auto point = camera->mapToScene(camera->boundingRect().center());
    auto* clipboard = QGuiApplication::clipboard();
    auto verify = [&](const QString& name, auto fire) {
        clipboard->setText("preserve");
        window.statusBar()->clearMessage();
        fire();
        const auto message = window.statusBar()->currentMessage();
        const auto file = message.mid(message.indexOf(dir.path()));
        ASSERT_TRUE(file.endsWith(".png")) << message.toStdString();
        QImage png(file);
        ASSERT_FALSE(png.isNull());
        ASSERT_FALSE(clipboard->image().isNull());
        EXPECT_EQ(clipboard->image().convertToFormat(QImage::Format_ARGB32), png.convertToFormat(QImage::Format_ARGB32));
        capture(name + "-saved", png);
        capture(name + "-copied", clipboard->image());
    };
    verify("camera", [&] { QTest::mouseClick(view, Qt::LeftButton, {}, point.toPoint()); });
    auto* menu = header->findChild<QAction*>("chartScreenshotAction");
    ASSERT_TRUE(menu);
    verify("menu", [&] { menu->trigger(); });
    clipboard->setText("preserve");
    window.statusBar()->clearMessage();
    AgentApi::InputDispatcher dispatcher;
    const auto local = header->strip()->mapFromScene(point);
    const auto result = dispatcher.apply(view, {0, 0, 100, 100}, {"click", "header", local.x(), local.y()});
    EXPECT_EQ(result.status, 200);
    EXPECT_TRUE(window.statusBar()->currentMessage().endsWith(".png"));
    EXPECT_EQ(clipboard->text(), "preserve");
    clipboard->setText("preserve");
    dispatcher.setDragTimeoutMs(1);
    window.statusBar()->clearMessage();
    ASSERT_EQ(dispatcher.apply(view, {0, 0, 100, 100}, {"dragStart", "header", local.x(), local.y()}).status, 200);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !dispatcher.dragActive(); }));
    EXPECT_TRUE(window.statusBar()->currentMessage().endsWith(".png"));
    EXPECT_EQ(clipboard->text(), "preserve");
    clipboard->setText("preserve");
    const auto path = MainWindowSymbolLifecyclePeer::saveOnly(window);
    EXPECT_TRUE(path.startsWith(dir.path()) && QFile::exists(path));
    EXPECT_EQ(clipboard->text(), "preserve");
    auto* hook = header->chartMenu()->findChild<QAction*>("chartMenuScreenshot");
    ASSERT_TRUE(hook);
    window.statusBar()->clearMessage();
    hook->trigger();
    EXPECT_TRUE(window.statusBar()->currentMessage().endsWith(".png"));
    EXPECT_EQ(clipboard->text(), "preserve");
    QFile file(dir.filePath("file"));
    ASSERT_TRUE(file.open(QFile::WriteOnly));
    file.close();
    qputenv("SENTINEL_GUI_SCREENSHOT_DIR", file.fileName().toUtf8());
    window.statusBar()->clearMessage();
    menu->trigger();
    EXPECT_TRUE(window.statusBar()->currentMessage().isEmpty());
    EXPECT_TRUE(MainWindowSymbolLifecyclePeer::saveOnly(window).isEmpty());
    EXPECT_EQ(clipboard->text(), "preserve");
}
} // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("SENTINEL_GUI_API_PORT", "0");
    qputenv("SENTINEL_QML_PATH", testpaths::qsource("libs/gui/qml/DepthChartView.qml").toUtf8());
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
