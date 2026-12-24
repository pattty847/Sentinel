// The offline tick-candle replay in the real window: MainWindowGPU with the replay feed,
// its own DepthChartView scene drawn by the production scene graph into an offscreen GPU
// target, driven with window events. A synthetic input by default.
//   SENTINEL_EVENT_REPLAY_DAY=<dir>    draws the real corrected day instead
//   SENTINEL_EVENT_REPLAY_SHOTS=<dir>  saves the frames the test looked at
#include "../support/ExecutionTapeFile.hpp"
#include "ConfigLoader.hpp"
#include "MainWindowGpu.h"
#include "UnifiedGridRenderer.h"
#include "chart/core/ExecutionAxis.hpp"
#include "config/GuiConfigStore.hpp"
#include "datasources/EventReplayFeed.hpp"
#include "lab/OffscreenQuick.hpp"
#include "models/PriceAxisModel.hpp"
#include "models/TimeAxisModel.hpp"
#include "render/AlgoOverlayRenderer.hpp"
#include "render/CandlestickOverlayItem.hpp"
#include "render/PaneRenderSource.hpp"
#include "render/PaperTradeOverlayModel.hpp"
#include "render/PaperTradeOverlayRenderer.hpp"
#include "themes/FontManager.hpp"
#include "themes/ThemeManager.hpp"
#include "widgets/ChartDock.hpp"
#include "widgets/HeaderStripModel.hpp"
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QHoverEvent>
#include <QQuickView>
#include <QQuickWindow>
#include <QSettings>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QtQml/qqml.h>
#include <gtest/gtest.h>
#include <iostream>

namespace {
using Axis = chart::ExecutionAxis;
constexpr QSize kSize{1600, 900};

struct Input {
    EventReplayOptions options;
    bool real = false;
};
// Two hundred closed candles of 1000 need 200,000 executions before the start.
Input makeInput(const QTemporaryDir& dir, double speed) {
    const QString day = qEnvironmentVariable("SENTINEL_EVENT_REPLAY_DAY");
    if (!day.isEmpty())
        return {{day + "/input.bin",
                 {QByteArray::fromHex("dfa1a683f660caaaaadc56e1b77df4879b8e46b5bd256096d6461c588c571367"), 1191892826, 10000037},
                 1'797'552'000'000 + 6 * 3'600'000, speed}, true};
    const auto bytes = tapefile::encode(tapefile::dense(400'000));
    const QString path = dir.filePath("input.bin");
    EXPECT_TRUE(tapefile::write(path, bytes));
    return {{path, tapefile::identity(bytes), qint64(tapefile::kStart) + 2'600'000, speed}, false};
}

class ReplayChart : public testing::Test {
protected:
    QTemporaryDir dir;
    lab::OffscreenQuick scene;
    std::unique_ptr<MainWindowGPU> window;
    QQuickItem* root = nullptr;
    QQuickItem* home = nullptr;
    UnifiedGridRenderer* chart = nullptr;
    HeaderStripModel* header = nullptr;
    bool ready = false;

    void open(double speed) {
        if (const auto why = lab::gpuUnavailableReason(); !why.isEmpty())
            GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
        QString error;
        ASSERT_TRUE(scene.create(kSize, &error)) << error.toStdString();
        // QQuickRenderControl omits the window loop's afterSynchronizing signal.
        auto* target = scene.window();
        QObject::connect(target, &QQuickWindow::beforeRendering, target,
                         [target] { target->afterSynchronizing(); }, Qt::DirectConnection);
        window = std::make_unique<MainWindowGPU>(nullptr, 4800, makeEventReplayFeed(makeInput(dir, speed).options));
        auto* dock = window->findChild<ChartDock*>();
        ASSERT_TRUE(dock && dock->qquickView() && dock->qquickView()->rootObject());
        header = dock->header();
        root = dock->qquickView()->rootObject();
        home = root->parentItem();
        root->setParentItem(target->contentItem());
        root->setSize(kSize);
        chart = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
        ASSERT_TRUE(chart);
        ASSERT_TRUE(until([&] { return !candles().empty(); })) << status().toStdString();
        settle();
        ready = true;
    }
    void TearDown() override {
        if (root && home) root->setParentItem(home);
        window.reset();
    }
    void frame() {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QString error;
        ASSERT_TRUE(scene.renderFrameOnly(&error)) << error.toStdString();
    }
    void settle() { for (int i = 0; i < 40; ++i) frame(); }
    bool until(const std::function<bool()>& done, int ms = 60'000) {
        QElapsedTimer hang;
        hang.start();
        while (!done() && hang.elapsed() < ms) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QString error;
            if (!scene.renderFrameOnly(&error)) return false;
        }
        return done();
    }
    QImage shot(const char* name) {
        QString error;
        const QImage image = scene.renderFrame(&error).convertToFormat(QImage::Format_RGB32);
        EXPECT_FALSE(image.isNull()) << error.toStdString();
        const QString out = qEnvironmentVariable("SENTINEL_EVENT_REPLAY_SHOTS");
        if (!out.isEmpty()) EXPECT_TRUE(QDir().mkpath(out) && image.save(QDir(out).filePath(QString(name) + ".png")));
        return image;
    }
    QString status() const { return header ? header->equityStatus() : QString(); }
    int64_t interval() const { return chart->view()->getCurrentTimeframe(); }
    std::vector<CandleSeriesBuffer::CandleBar> candles() const {
        std::vector<CandleSeriesBuffer::CandleBar> out;
        auto* buffer = qobject_cast<CandleSeriesBuffer*>(chart->candleBuffer());
        if (buffer) buffer->getVisibleSlice(kEventReplaySymbol, interval(), 0, INT64_MAX, out);
        return out;
    }
    chart_raster::RasterCamera camera() const { return chart->currentFrameContext().raster; }
    int64_t start() const { return chart->view()->getVisibleTimeStart(); }
    int64_t end() const { return chart->view()->getVisibleTimeEnd(); }
    std::vector<TimeAxisText::Tick> labels() const { return chart->paneRenderSource()->timeText->ticks; }
    QPointF inChart(double x, double y) const { return chart->mapToScene(QPointF(x, y)); }
    void mouse(QEvent::Type type, QPointF at, Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, at, at, at, button, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(scene.window(), &event);
    }
    void drag(QPointF from, QPointF to) {
        mouse(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
        for (int i = 1; i <= 8; ++i) {
            mouse(QEvent::MouseMove, from + (to - from) * i / 8, Qt::NoButton, Qt::LeftButton);
            frame();
        }
        mouse(QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
        settle();
    }
    void wheel(QPointF at, int delta) {
        QWheelEvent event(at, at, {}, QPoint(0, delta), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(scene.window(), &event);
        settle();
        QElapsedTimer glide;
        glide.start();
        while (chart->zoomGliding() && glide.elapsed() < 5000) frame();
    }
    void hover(double x, double y) {
        QHoverEvent event(QEvent::HoverMove, QPointF(x, y), inChart(x, y), QPointF(x - 1, y));
        QCoreApplication::sendEvent(chart, &event);
        settle();
    }
    // Pixels of the candle colours in the price plot between two chart x.
    int candleInk(const QImage& image, double from, double to) const {
        const QColor inks[] = {chart->candles()->property("candleUpColor").value<QColor>(),
                               chart->candles()->property("candleDownColor").value<QColor>()};
        const QRectF plot = chart->mapRectToScene(QRectF(from, 0, to - from, chart->height()));
        int count = 0;
        for (int y = int(plot.top()); y < int(plot.bottom()); ++y)
            for (int x = int(plot.left()); x < int(plot.right()); ++x)
                for (const auto& ink : inks) count += (image.pixel(x, y) & 0xffffff) == (ink.rgb() & 0xffffff);
        return count;
    }
};

TEST_F(ReplayChart, OpensAsTickCandlesWithNothingDrawnAgainstTime) {
    ASSERT_NO_FATAL_FAILURE(open(0.1));
    if (!ready) return;
    EXPECT_EQ(chart->view()->controller().session().symbol, kEventReplaySymbol);
    EXPECT_EQ(header->symbol(), kEventReplaySymbol);
    EXPECT_EQ(header->timeframes(), (QVariantList{100000., 250000., 1000000.}));
    auto* strip = header->strip();
    const auto label = [&](double ms) {
        QVariant text;
        QMetaObject::invokeMethod(strip, "timeframeLabel", Q_RETURN_ARG(QVariant, text), Q_ARG(QVariant, ms));
        return text.toString();
    };
    EXPECT_EQ(label(100000), "100T");
    EXPECT_EQ(label(1000000), "1000T");
    EXPECT_TRUE(status().contains("Closed candles verified")) << status().toStdString();
    EXPECT_TRUE(status().contains("experimental rank origin"));

    for (const double size : {100., 250., 1000.}) {
        SCOPED_TRACE(size);
        header->selectTimeframe(size * 1000);
        ASSERT_TRUE(until([&] { return interval() == int64_t(size * 1000) && !candles().empty(); }));
        settle();
        const auto image = shot(qPrintable(QString("ticks-%1T").arg(size)));
        const auto all = candles();
        const auto cam = camera();
        ASSERT_TRUE(cam.valid);
        // The newest candle is forming, with 200 closed ones before it in the plot.
        EXPECT_FALSE(all.back().isClosed);
        const auto shownFrom = std::count_if(all.begin(), all.end(), [&](const auto& c) {
            return double(c.timeStartMs) >= cam.drawnStartMs - 1 && c.isClosed;
        });
        EXPECT_GE(shownFrom, 200);
        EXPECT_LE(shownFrom, 260);
        const double edge = cam.xDev(double(all.back().timeEndMs)) / cam.dpr;
        EXPECT_LT(edge, chart->width());
        EXPECT_GT(edge, chart->width() * 0.85);
        EXPECT_GT(candleInk(image, 0, edge), 2000);
        EXPECT_EQ(candleInk(image, edge + 1, chart->width()), 0) << "nothing after the newest candle";
        // Labels name real exchange times of real candles, and none lies in the future.
        const auto ticks = labels();
        ASSERT_GE(ticks.size(), 3u);
        EXPECT_TRUE(ticks.front().label.contains(' ')) << "the first label has the date: " << ticks.front().label.toStdString();
        for (const auto& tick : ticks) {
            EXPECT_LT(tick.position, edge);
            const double position = cam.timeAtXDev(tick.position * cam.dpr + 0.5);
            const auto at = std::find_if(all.begin(), all.end(), [&](const auto& c) {
                return position >= double(c.timeStartMs) && position < double(c.timeEndMs);
            });
            ASSERT_NE(at, all.end());
            EXPECT_TRUE(tick.label.contains(QDateTime::fromMSecsSinceEpoch(at->exchangeMs, QTimeZone::UTC).toString("HH:mm:ss")))
                << tick.label.toStdString();
        }
    }
    // Layers against time are off or hidden, whatever the saved settings ask for.
    chart->layers()->setHeatmapEnabled(true);
    chart->layers()->setFootprintEnabled(true);
    chart->layers()->setProfilesEnabled(true);
    chart->layers()->setLadderEnabled(true);
    chart->layers()->setCvdStripPx(96);
    chart->layers()->setFlowFooter(true);
    heatmap::HeatmapChartSettings look;
    look.showVolumeBars = true;
    for (const char* placement : {"overlay", "pane"}) {
        look.volumePlacement = placement;
        chart->candles()->setCandleAppearance(look);
        settle();
        for (const char* name : {"volumeBarOverlay", "volumePane", "volumeLegend", "cvdPane", "flowFooterPane",
                                 "tradeBubbleOverlay", "algoOverlayRenderer", "paperTradeOverlayRenderer"}) {
            auto* item = root->findChild<QQuickItem*>(name);
            ASSERT_TRUE(item) << name;
            EXPECT_FALSE(item->isVisible()) << name << ' ' << placement;
        }
    }
    EXPECT_FALSE(chart->layers()->heatmapEnabled());
    EXPECT_FALSE(chart->layers()->footprintEnabled());
    EXPECT_FALSE(chart->layers()->profilesEnabled());
    EXPECT_FALSE(chart->layers()->ladderEnabled());
}

TEST_F(ReplayChart, PanZoomAndSizeChangesKeepTheirExecutionsWhileCandlesArrive) {
    ASSERT_NO_FATAL_FAILURE(open(300));
    if (!ready) return;
    ASSERT_TRUE(chart->view()->autoScrollEnabled());
    const auto following = end();
    const auto count = candles().size();
    ASSERT_TRUE(until([&] { return candles().size() >= count + 3; })) << status().toStdString();
    settle();
    EXPECT_GT(end(), following) << "follows the newest candle";
    EXPECT_GT(end(), candles().back().timeEndMs);

    drag(inChart(400, 300), inChart(1100, 300));
    EXPECT_FALSE(chart->view()->autoScrollEnabled());
    const auto from = start(), to = end();
    const auto cam = camera();
    // The candle under a fixed pixel, and everything about it, while later ones arrive.
    const double pixel = chart->width() * 0.4;
    const auto under = [&] {
        const double position = camera().timeAtXDev(pixel * camera().dpr);
        const auto all = candles();
        const auto at = std::find_if(all.begin(), all.end(), [&](const auto& c) {
            return position >= double(c.timeStartMs) && position < double(c.timeEndMs);
        });
        EXPECT_NE(at, all.end());
        return at == all.end() ? CandleSeriesBuffer::CandleBar{} : *at;
    };
    const auto anchor = under();
    const auto detachedCount = candles().size();
    ASSERT_TRUE(until([&] { return candles().size() >= detachedCount + 5; }));
    settle();
    EXPECT_EQ(start(), from);
    EXPECT_EQ(end(), to);
    EXPECT_EQ(camera().drawnStartMs, cam.drawnStartMs);
    EXPECT_EQ(under().timeStartMs, anchor.timeStartMs);
    EXPECT_EQ(under().exchangeMs, anchor.exchangeMs);
    EXPECT_EQ(under().close, anchor.close);
    shot("detached-100T");

    // A wheel click zooms about the pointer: the execution under it stays there.
    const double before = camera().timeAtXDev(pixel * camera().dpr);
    const double wide = camera().colPxF;
    wheel(inChart(pixel, 300), 120);
    EXPECT_GT(camera().colPxF, wide);
    EXPECT_NEAR(camera().timeAtXDev(pixel * camera().dpr), before, double(interval()) / camera().colPxF);
    wheel(inChart(pixel, 300), -120);
    wheel(inChart(pixel, 300), -120);
    EXPECT_LT(camera().colPxF, wide);
    EXPECT_NEAR(camera().timeAtXDev(pixel * camera().dpr), before, 2 * double(interval()) / camera().colPxF);

    // Another candle size: the right edge stays on its execution.
    const auto edge = end();
    header->selectTimeframe(250000);
    ASSERT_TRUE(until([&] { return interval() == 250000 && !candles().empty(); }));
    settle();
    EXPECT_EQ(end(), edge);
    EXPECT_FALSE(chart->view()->autoScrollEnabled());
    shot("detached-250T");

    // Back to the first candles of the input, then to the latest one.
    const auto oldest = candles().front().timeStartMs;
    const auto span = end() - start();
    chart->getViewState()->setViewport(oldest - span / 4, oldest + 3 * span / 4, chart->view()->getMinPrice(), chart->view()->getMaxPrice());
    settle();
    const double left = camera().xDev(double(oldest)) / camera().dpr;
    EXPECT_GT(left, 100);
    const auto image = shot("start-of-input-250T");
    EXPECT_EQ(candleInk(image, 0, left - 2), 0) << "no candle before the input";
    for (const auto& tick : labels()) EXPECT_GE(tick.position, left - 1);
    chart->view()->enableAutoScroll(true);
    settle();
    EXPECT_TRUE(chart->view()->autoScrollEnabled());
    EXPECT_GT(end(), candles().back().timeEndMs);
    EXPECT_LT(end() - candles().back().timeEndMs, (end() - start()) / 5);
    const auto returned = end();
    const auto newest = candles().size();
    ASSERT_TRUE(until([&] { return candles().size() > newest; }));
    settle();
    EXPECT_GT(end(), returned);
}

TEST_F(ReplayChart, TheCrosshairReadsTheCandlesExchangeTimeAndNothingWhereThereIsNone) {
    ASSERT_NO_FATAL_FAILURE(open(0.1));
    if (!ready) return;
    const auto all = candles();
    const auto cam = camera();
    const auto& target = all[all.size() - 60];
    const auto centre = [&](const auto& c) {
        return (cam.xDev(double(c.timeStartMs)) + cam.xDev(double(c.timeEndMs))) * 0.5 / cam.dpr;
    };
    hover(centre(target), 300);
    const auto readout = chart->paneRenderSource()->crosshairTime;
    ASSERT_TRUE(readout.shown);
    EXPECT_EQ(qint64(readout.timeMs), target.exchangeMs);
    EXPECT_EQ(readout.offsetSeconds, 0) << "UTC";
    char text[chart::crosshair::kTextCap];
    chart::crosshair::formatTime(readout.timeMs, readout.timeframeMs, readout.offsetSeconds, text);
    EXPECT_EQ(QString(text), QDateTime::fromMSecsSinceEpoch(target.exchangeMs, QTimeZone::UTC).toString("yyyy-MM-dd HH:mm:ss.zzz"));
    shot("crosshair-100T");
    hover(cam.xDev(double(all.back().timeEndMs)) / cam.dpr + 20, 300);
    EXPECT_FALSE(chart->paneRenderSource()->crosshairTime.shown) << "no time after the newest candle";
    shot("crosshair-after-latest-100T");
    // Holding the button draws a time-anchored shape on a time axis; here it does not.
    const auto at = inChart(centre(target), 400);
    mouse(QEvent::MouseButtonPress, at, Qt::LeftButton, Qt::LeftButton);
    until([] { return false; }, 400);
    for (int i = 1; i < 10; ++i) mouse(QEvent::MouseMove, at + QPointF(12 * i, 5 * i), Qt::NoButton, Qt::LeftButton);
    mouse(QEvent::MouseButtonRelease, at + QPointF(120, 50), Qt::LeftButton, Qt::NoButton);
    settle();
    EXPECT_FALSE(chart->view()->drawings()->property("draftActive").toBool());
}

TEST_F(ReplayChart, OnlyTheReplayInstrumentIsServedAndNoConnectionIsOpened) {
    ASSERT_NO_FATAL_FAILURE(open(0.1));
    if (!ready) return;
    EXPECT_EQ(window->statusBar()->currentMessage(), "Offline replay: no server connection");
    for (const char* other : {"ETH-USD", "BTC-USD", "AAPL"}) {
        header->submitSearch(other);
        settle();
        EXPECT_EQ(chart->view()->controller().session().symbol, kEventReplaySymbol) << other;
        EXPECT_EQ(header->symbol(), kEventReplaySymbol) << other;
        EXPECT_TRUE(window->statusBar()->currentMessage().contains("Offline replay")) << other;
    }
    EXPECT_FALSE(candles().empty());
}

TEST(OrdinaryWindow, OffersNoTickCandles) {
    MainWindowGPU window; // the ordinary startup path
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_TRUE(dock && dock->header());
    auto* chart = dock->qquickView()->rootObject()->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
    ASSERT_TRUE(chart);
    EXPECT_EQ(dock->header()->symbol(), "BTC-USD");
    EXPECT_EQ(chart->view()->controller().session().symbol, "BTC-USD");
    EXPECT_EQ(dock->header()->timeframes().size(), 8);
    EXPECT_TRUE(chart->layers()->heatmapEnabled());
    EXPECT_FALSE(dock->header()->equity());
    EXPECT_TRUE(dock->header()->equityStatus().isEmpty());
}
} // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    QTemporaryDir settings;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settings.path());
    QSettings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal")
        .setValue("heatmap/main/timeZoneId", "UTC");
    lab::selectQuickSceneGraph(); // before any QQuickWindow
    ClientConfig client;
    client.gui.apiPort = 0;
    client.server.host = "127.0.0.1";
    client.server.port = "1"; // the ordinary-window case must not reach a real server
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
    qmlRegisterType<AlgoOverlayRenderer>("Sentinel", 1, 0, "AlgoOverlayRenderer");
    qmlRegisterType<PaperTradeOverlayModel>("Sentinel", 1, 0, "PaperTradeOverlayModel");
    qmlRegisterType<PaperTradeOverlayRenderer>("Sentinel", 1, 0, "PaperTradeOverlayRenderer");
    testing::InitGoogleTest(&argc, argv);
    std::cout << "[sentinel] " << lab::describeRhi().toStdString() << std::endl;
    return RUN_ALL_TESTS();
}
