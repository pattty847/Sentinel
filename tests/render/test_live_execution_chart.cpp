// Synthetic GUI-thread input. The real feed, chart, window and Qt Quick renderer
// are exercised together, without a remote connection or a recording.
// SENTINEL_LIVE_TICK_SHOTS=<directory> saves synthetic readbacks only.
// SENTINEL_LIVE_TICK_COCOA=1 opts into a visible native menu/focus test on macOS.
#include "ConfigLoader.hpp"
#include "MainWindowGpu.h"
#include "UnifiedGridRenderer.h"
#include "chart/core/ExecutionAxis.hpp"
#include "chart/core/LiveTickPolicy.hpp"
#include "config/GuiConfigStore.hpp"
#include "datasources/CandleSeriesBuffer.hpp"
#include "datasources/LiveExecutionFeed.hpp"
#include "mainwindow/AgentApiCodec.hpp"
#include "mainwindow/LiveTickChart.hpp"
#include "models/ChartInstrument.hpp"
#include "widgets/PaperTradingDock.hpp"
#include <QAction>
#include <QJsonArray>
#include <QMenu>
#include <QSignalSpy>
#include <QTest>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <set>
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

struct LiveExecutionFeedTest {
    static void tick(LiveExecutionFeed& feed) { feed.onClock(); }
};

struct MainWindowSymbolLifecyclePeer {
    static auto make(std::unique_ptr<IGridDataSource> source, LiveExecutionFeed::Clock clock) {
        return std::unique_ptr<MainWindowGPU>(new MainWindowGPU(nullptr, 4800, {}, std::move(source), std::move(clock)));
    }
    static auto& api(MainWindowGPU& w) { return *w.m_agentApi; }
    static auto& settings(MainWindowGPU& w) { return *w.m_heatmapSettings; }
    static auto& adapter(MainWindowGPU& w) { return *w.m_liveTicks; }
    static auto& feed(MainWindowGPU& w) { return *adapter(w).feed_; }
    static auto pin(MainWindowGPU& w) { return adapter(w).status_.detached; }
    static auto& leases(MainWindowGPU& w) { return *w.m_symbolSwitch; }
    static void timeout(MainWindowGPU& w) {
        auto& timer = w.m_symbolSwitch->m_symbolSwitchTimer;
        timer.stop();
        QMetaObject::invokeMethod(&timer, "timeout", Qt::DirectConnection);
    }
    static void retry(MainWindowGPU& w) { w.m_symbolSwitch->retryHeldSymbol(); }
    static bool select(MainWindowGPU& w, const QString& product) { return w.subscribeSymbol(product); }
    static auto& series(MainWindowGPU& w) { return w.m_currentSymbol; }
    static void numeric(MainWindowGPU& w, int64_t ms) { w.selectTimeframe(ms); }
    static auto* paper(MainWindowGPU& w) { return w.m_paperTradingDock; }
};

namespace {
using Peer = MainWindowSymbolLifecyclePeer;
using Page = protocol::tradewire::Page;
using Row = protocol::tradewire::Row;
using Bar = CandleSeriesBuffer::CandleBar;
using Clock = std::chrono::steady_clock;
using Coverage = sentinel::marketdata::TickCoverage;
constexpr int64_t utc = 1'767'225'600'789;
constexpr uint64_t firstId = 4'700'000'000;
constexpr int64_t unit = instrument::unitsPerTradeId;
const QSize wide{1920, 960};
const QString& key = instrument::liveBtc;
const QString& btc = instrument::btc;

int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
bool until(auto predicate, int ms = 5000) {
    QElapsedTimer timeout;
    timeout.start();
    while (!predicate() && timeout.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::yieldCurrentThread();
    }
    return predicate();
}

// Consecutive IDs and plausible, varying cent/satoshi prices and sizes.
// Time can be inverted independently of ID order in a test.
Row row(uint64_t id, int64_t ms) {
    const auto offset = int64_t(id) - int64_t(firstId);
    const int64_t cents = 7'000'000 + std::llround(7200 * std::sin(offset * 0.00085) +
        2800 * std::sin(offset * 0.0023) + 1140 * std::sin(offset * 0.0141) + 257 * std::sin(offset * 0.071));
    return {std::to_string(id), ms, double(cents) / 100, double(1000 + id % 123) / 100'000'000,
            id % 2 ? AggressorSide::Sell : AggressorSide::Buy, 1};
}
Trade trade(const Row& fill) {
    return {std::chrono::system_clock::time_point{std::chrono::milliseconds(fill.exchangeMs)},
            "BTC-USD", fill.id, fill.side, fill.price, fill.size};
}

class SyntheticSource final : public IGridDataSource {
    Q_OBJECT
    Q_PROPERTY(QObject* candleBuffer READ bufferObject CONSTANT)
public:
    CandleSeriesBuffer candles;
    struct Demand {
        QString product;
        int64_t step;
        bool operator==(const Demand&) const = default;
    };
    std::vector<Page> requests;
    std::vector<Demand> history, flow;
    QStringList subscriptions, releases;
    std::set<quint64> requestIds;
    QObject* bufferObject() { return &candles; }
    void subscribe(const QString& product) override {
        EXPECT_FALSE(product.contains(':'));
        subscriptions.append(product);
    }
    void unsubscribe(const QString& product) override {
        EXPECT_FALSE(product.contains(':'));
        releases.append(product);
    }
    void setCandleHistoryViewport(const QString& product, int64_t step, qint64, qint64) override {
        EXPECT_FALSE(product.startsWith("TICK:"));
        history.push_back({product, step});
    }
    void subscribeFlowLive(const QString& product, int64_t step) override {
        EXPECT_FALSE(product.startsWith("TICK:"));
        flow.push_back({product, step});
    }
    void setFlowViewport(const QString& product, int64_t step, int64_t, int64_t, int64_t, bool) override {
        EXPECT_FALSE(product.startsWith("TICK:"));
        flow.push_back({product, step});
    }
    void sendTradeCommand(const trading::TradeCommand&) override { ADD_FAILURE() << "Unexpected paper order"; }
    void sendAlgoCommand(const std::string&, const std::string&, const std::string&,
                         const trading::AlgoParams&, const std::string&) override { ADD_FAILURE() << "Unexpected algo"; }
    const LiveOrderBook& getDirectLiveOrderBook(const std::string& product) const override {
        EXPECT_FALSE(product.starts_with("TICK:"));
        static const LiveOrderBook book;
        return book;
    }
    void requestTradeHistory(const QString& product, int64_t start, int64_t end, quint64 id) override {
        EXPECT_EQ(QThread::currentThread(), thread());
        EXPECT_TRUE(connectionState().value_or(false));
        EXPECT_EQ(product, btc);
        EXPECT_TRUE(requestIds.insert(id).second);
        EXPECT_GT(end, start);
        EXPECT_LE(end - start, 3'600'000);
        Page p;
        p.req = id;
        p.status = "complete";
        p.symbol = product.toStdString();
        p.startMs = p.coveredFromMs = start;
        p.endMs = p.coveredToMs = end;
        requests.push_back(std::move(p));
    }
    void answer(Page page) {
        emit tradeHistoryReceived(std::make_shared<const Page>(std::move(page)));
    }
    void live(Row fill) { emit tradeReceived(trade(fill)); }
    void confirmed() {
        emit connectionStatusChanged(true);
        emit subscriptionAcknowledged(btc);
    }
};

struct ChartTest : testing::Test {
    lab::OffscreenQuick scene;
    std::unique_ptr<MainWindowGPU> window;
    SyntheticSource* source = nullptr;
    HeaderStripModel* header = nullptr;
    QQuickItem *root = nullptr, *home = nullptr;
    UnifiedGridRenderer* chart = nullptr;
    int64_t steady = 0;
    size_t request = 0;
    std::shared_ptr<std::atomic<int64_t>> rendered = std::make_shared<std::atomic<int64_t>>(0);

    void SetUp() override {
        if (const auto why = lab::gpuUnavailableReason(); !why.isEmpty())
            GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
        QString error;
        ASSERT_TRUE(scene.create(wide, &error)) << error.toStdString();
        auto* target = scene.window();
        QObject::connect(target, &QQuickWindow::beforeRendering, target,
                         [target] { target->afterSynchronizing(); }, Qt::DirectConnection);
        QObject::connect(target, &QQuickWindow::afterRendering, target,
                         [stamp = rendered] { stamp->store(nowNs()); }, Qt::DirectConnection);
        auto fixture = std::make_unique<SyntheticSource>();
        source = fixture.get();
        window = Peer::make(std::move(fixture), {[] { return utc + 1; }, [this] { return steady; }});
        auto* dock = window->findChild<ChartDock*>();
        ASSERT_TRUE(dock && dock->qquickView() && dock->qquickView()->rootObject());
        header = dock->header();
        ASSERT_NE(header, nullptr);
        root = dock->qquickView()->rootObject();
        home = root->parentItem();
        root->setParentItem(target->contentItem());
        root->setSize(wide);
        chart = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
        ASSERT_NE(chart, nullptr);
        ASSERT_EQ(chart->candleBuffer(), &source->candles);
        ASSERT_EQ(api().port(), 0);
        settle();
    }

    void TearDown() override {
        if (auto* popup = QApplication::activePopupWidget()) popup->close();
        if (root && home) root->setParentItem(home);
        window.reset();
    }

    AgentApiFacade& api() { return Peer::api(*window); }
    chart::ChartViewController& view() const { return chart->view()->controller(); }
    int64_t step() const { return view().session().timeframeMs; }
    auto camera() const { return chart->currentFrameContext().raster; }
    auto& readout() const { return chart->view()->readout(); }
    const auto* projection() const { return source->candles.tickWindow(step()); }
    std::vector<Bar> bars() const {
        std::vector<Bar> out;
        source->candles.getVisibleSlice(key, step(), 0, INT64_MAX, out);
        return out;
    }
    std::optional<Bar> at(uint64_t id) const {
        const auto position = int64_t(id * unit) / step() * step();
        std::vector<Bar> out;
        source->candles.getVisibleSlice(key, step(), position, position + 1, out);
        return out.empty() ? std::nullopt : std::optional(out.front());
    }
    void settle(int count = 8) {
        for (int i = 0; i < count; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            QString error;
            ASSERT_TRUE(scene.renderFrameOnly(&error)) << error.toStdString();
        }
    }
    QImage image(const QString& name = {}) {
        QString error;
        auto frame = scene.renderFrame(&error).convertToFormat(QImage::Format_RGB32);
        EXPECT_FALSE(frame.isNull()) << error.toStdString();
        save(frame, name);
        return frame;
    }
    void save(const QImage& frame, const QString& name) const {
        const QString dir = qEnvironmentVariable("SENTINEL_LIVE_TICK_SHOTS");
        if (!name.isEmpty() && !dir.isEmpty()) {
            const auto width = qRound(root->width() * frame.width() / scene.window()->width());
            EXPECT_TRUE(QDir().mkpath(dir) && frame.copy(0, 0, width, frame.height())
                .save(QDir(dir).filePath("synthetic-" + name + ".png")));
        }
    }
    double x(uint64_t id) const { return camera().xDev(double(id * unit)) / camera().dpr; }
    QPointF point(double px) const { return chart->mapToScene({px, chart->height() * .55}); }
    void hover(uint64_t id) {
        const auto px = x(id);
        QHoverEvent event(QEvent::HoverMove, QPointF(px, chart->height() * .55), point(px), QPointF(px - 1, 0));
        QCoreApplication::sendEvent(chart, &event);
        settle();
    }
    int ink(const QImage& frame, double left, double right) const {
        const auto rect = chart->mapRectToScene(QRectF(left, 0, right - left, chart->height()));
        const double scale = double(frame.width()) / scene.window()->width();
        const QRect area = QRectF(rect.topLeft() * scale, rect.size() * scale).toAlignedRect().intersected(frame.rect());
        const auto up = chart->candles()->property("candleUpColor").value<QColor>().rgb() & 0xffffff;
        const auto down = chart->candles()->property("candleDownColor").value<QColor>().rgb() & 0xffffff;
        int n = 0;
        for (int y = area.top(); y <= area.bottom(); ++y)
            for (int x = area.left(); x <= area.right(); ++x) {
                const auto rgb = frame.pixel(x, y) & 0xffffff;
                n += rgb == up || rgb == down;
            }
        return n;
    }
    // What the last close draws at its price: the dotted guide in the plot's left half (clear
    // of the candles' newest edge and a long tag) and the filled tag in the price column.
    struct CloseMarks {
        int guide = 0, tag = 0;
    };
    CloseMarks closeMarks(const QImage& frame, double price) const {
        if (!camera().valid) return {};
        const auto row = chart->mapToScene({0, camera().yDev(price) / camera().dpr});
        const double scale = double(frame.width()) / scene.window()->width();
        const auto bright = [&](int x, int y, int least) {
            const QColor c = frame.pixelColor(x, y);
            return std::min({c.red(), c.green(), c.blue()}) >= least;
        };
        CloseMarks out;
        for (int y = qRound((row.y() - 3) * scale); y <= qRound((row.y() + 3) * scale); ++y) {
            if (y < 0 || y >= frame.height()) continue;
            for (int x = qRound(row.x() * scale); x < qRound((row.x() + chart->width() / 2) * scale); ++x)
                out.guide += bright(x, y, 140);
            for (int x = qRound((row.x() + chart->width()) * scale); x < qRound(root->width() * scale); ++x)
                out.tag += bright(x, y, 220);
        }
        return out;
    }
    void expectClose(double price, bool guide, bool tag, const QString& name = {}) {
        settle();
        const auto marks = closeMarks(image(name), price);
        if (guide) EXPECT_GT(marks.guide, 200) << price;
        else EXPECT_EQ(marks.guide, 0) << price;
        if (tag) EXPECT_GT(marks.tag, 100) << price;
        else EXPECT_EQ(marks.tag, 0) << price;
    }
    // Both switches, each alone, and both again.
    void expectIndependentSwitches(double price) {
        auto& settings = Peer::settings(*window);
        const auto line = [&](bool on) { ASSERT_TRUE(settings.apply({{"showPriceLine", on}}).isEmpty()); };
        expectClose(price, true, true);
        chart->layers()->setLastPrice(false);
        expectClose(price, true, false);
        line(false);
        expectClose(price, false, false);
        chart->layers()->setLastPrice(true);
        expectClose(price, false, true);
        line(true);
        expectClose(price, true, true);
    }
    void choose(int n) {
        const auto label = QString::number(n) + "T";
        ASSERT_TRUE(header->submitTimeframe(label).isEmpty()) << label.toStdString();
        ASSERT_EQ(header->liveInterval(), label);
        ASSERT_EQ(Peer::series(*window), key);
        ASSERT_EQ(view().session().symbol, key);
        ASSERT_EQ(step(), n * unit);
    }
    Page next() {
        const bool ok = until([&] { return source->requests.size() > request; });
        EXPECT_TRUE(ok) << "request " << request << " status " << header->equityStatus().toStdString();
        return ok ? source->requests[request++] : Page{};
    }
    // A synthetic TRD1 reply with a live overlap. The control and wire
    // request are always exercised first, including for a null page.
    void supply(uint64_t begin, uint64_t count, const std::function<bool(uint64_t)>& omit = {}) {
        const uint64_t last = begin + count - 1;
        source->live(row(last, utc));
        Page page = next();
        ASSERT_GT(page.endMs, utc);
        ASSERT_LE(count, 100'000u);
        page.rows.reserve(count);
        for (auto id = begin; id <= last; ++id) {
            if (omit && omit(id)) continue;
            page.rows.push_back(row(id, utc - int64_t(last - id)));
        }
        if (omit) page.status = "partial";
        source->answer(std::move(page));
        ASSERT_TRUE(until([&] { return projection() && projection()->stream == "live" && at(last); }))
            << header->equityStatus().toStdString();
    }
    void open(int n, uint64_t count, const std::function<bool(uint64_t)>& omit = {}) {
        source->confirmed();
        choose(n);
        ASSERT_NO_FATAL_FAILURE(supply(firstId, count, omit));
        settle();
    }
    void drag(QPointF from, QPointF to) {
        auto mouse = [&](QEvent::Type type, QPointF at, Qt::MouseButton button, Qt::MouseButtons buttons) {
            QMouseEvent event(type, at, at, at, button, buttons, Qt::NoModifier);
            QCoreApplication::sendEvent(scene.window(), &event);
        };
        mouse(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
        for (int i = 1; i <= 8; ++i) {
            mouse(QEvent::MouseMove, from + (to - from) * i / 8, Qt::NoButton, Qt::LeftButton);
            settle(1);
        }
        mouse(QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
        settle();
    }
    void wheel(QPointF at, int delta) {
        QWheelEvent event(at, at, {}, QPoint(0, delta), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(scene.window(), &event);
        settle();
        ASSERT_TRUE(until([&] { settle(1); return !chart->zoomGliding(); }));
    }
    void selectMenu(const QVariant& value) {
        auto* anchor = header->control("headerTimeframeMenu");
        ASSERT_NE(anchor, nullptr);
        header->openMenu("timeframes", anchor);
        auto* menu = header->controlsMenu()->findChild<QMenu*>("controlsTimeframes");
        ASSERT_TRUE(menu && until([&] { return menu->isVisible(); }));
        auto* selected = static_cast<QAction*>(nullptr);
        for (auto* action : menu->actions()) {
            if (action->data().metaType() == value.metaType() && action->data() == value) selected = action;
        }
        ASSERT_TRUE(selected && selected->isEnabled());
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(selected).center());
        ASSERT_TRUE(until([&] { return !menu->isVisible(); }));
        settle();
    }

};

TEST_F(ChartTest, ConfirmedLeaseTypedHeaderAndRealMenuKeepTimeAndPriceTicksSeparate) {
    ASSERT_EQ(header->timeframes().size(), 8);
    EXPECT_FALSE(header->submitTimeframe("10T").isEmpty());
    emit source->connectionStatusChanged(true);
    EXPECT_EQ(header->timeframes().size(), 8);
    emit source->subscriptionAcknowledged("ETH-USD");
    EXPECT_EQ(header->timeframes().size(), 8);
    emit source->subscriptionAcknowledged(btc);
    settle();
    // Every earlier choice in its place, then the one quantity (test_live_volume_chart.cpp).
    const QVariantList choices = header->timeframes();
    ASSERT_EQ(choices.size(), 12);
    const qint64 clocks[] = {100, 1000, 60000, 300000, 900000, 3600000, 14400000, 86400000};
    for (int i = 0; i < 8; ++i) EXPECT_EQ(choices[i].toLongLong(), clocks[i]) << i;
    EXPECT_EQ(choices[8].toString(), "10T");
    EXPECT_EQ(choices[9].toString(), "100T");
    EXPECT_EQ(choices[10].toString(), "1000T");
    EXPECT_EQ(choices[11].toString(), "1 BTC");
    EXPECT_TRUE(header->strip()->property("showTfAll").toBool());
    EXPECT_NE(header->control("headerTimeframe10T"), nullptr);
    header->selectTimeframe(10'000);
    header->selectTimeframe(100'000);
    EXPECT_TRUE(source->requests.empty());
    EXPECT_EQ(Peer::series(*window), btc);
    ASSERT_TRUE(header->submitTimeframe("5m").isEmpty());
    auto& store = Peer::settings(*window).store();
    const auto prior = store.loadTimeframe("main");
    ASSERT_EQ(prior, 300'000);
    view().livePlacement().setLiveBookTop(61'000, 61'001);
    view().livePlacement().onTrade("BTC-USD", 61'002, utc);
    const auto oldClock = view().snapshot();
    ASSERT_TRUE(oldClock.timeWindowValid);
    ASSERT_NO_FATAL_FAILURE(selectMenu(QString("10T")));
    EXPECT_EQ(header->liveInterval(), "10T");
    EXPECT_EQ(header->symbol(), btc);
    EXPECT_EQ(Peer::series(*window), key);
    EXPECT_EQ(root->property("symbol").toString(), key);
    EXPECT_EQ(header->strip()->property("venue").toString(), "");
    EXPECT_FALSE(view().session().bookMidValid);
    EXPECT_EQ(view().session().lastTradeMs, 0);
    EXPECT_FALSE(view().flags().priceKnown);
    EXPECT_EQ(source->history.back(), (SyntheticSource::Demand{{}, 0}));
    EXPECT_EQ(source->flow.back(), (SyntheticSource::Demand{{}, 0}));
    const auto history = source->history.size(), flow = source->flow.size();
    EXPECT_EQ(store.loadTimeframe("main"), prior);
    EXPECT_TRUE(header->equity());
    EXPECT_FALSE(Peer::paper(*window)->isEnabled());
    EXPECT_FALSE(chart->layers()->heatmapEnabled());
    EXPECT_FALSE(chart->layers()->footprintEnabled());
    EXPECT_FALSE(header->submitTimeframe("250T").isEmpty());
    EXPECT_FALSE(header->submitTimeframe("10").isEmpty());
    EXPECT_FALSE(header->submitTimeframe("10s").isEmpty());
    Peer::numeric(*window, 100'000);
    EXPECT_EQ(step(), 10'000);
    root->setWidth(480);
    settle();
    auto* button = header->control("headerTimeframeMenu");
    ASSERT_NE(button, nullptr);
    EXPECT_EQ(button->property("text").toString(), "10T");
    EXPECT_GE(button->mapToScene({0, 0}).x(), 0);
    EXPECT_LT(button->mapToScene({button->width(), 0}).x(), 480);
    ASSERT_NO_FATAL_FAILURE(selectMenu(QString("1000T")));
    EXPECT_EQ(step(), 1'000'000);
    EXPECT_EQ(button->property("text").toString(), "1000T");
    image("480-header");
    // At intermediate widths the active tagged interval joins the normal
    // clock favourites and still has a menu for the hidden choices.
    for (int width = 640; width < 1146; width += 32) {
        root->setWidth(width);
        settle(1);
        if (header->strip()->property("showTfSome").toBool()) break;
    }
    ASSERT_TRUE(header->strip()->property("showTfSome").toBool());
    auto* selected = header->control("headerTimeframe1000T");
    ASSERT_TRUE(selected && selected->property("checked").toBool());
    EXPECT_NE(header->control("headerTimeframeMenu"), nullptr);
    EXPECT_NE(header->control("headerTimeframe300000"), nullptr);
    image("favourites");
    root->setWidth(1146);
    settle();
    image("1146-header");
    root->setWidth(wide.width());
    settle();
    ASSERT_NO_FATAL_FAILURE(selectMenu(QString("100T")));
    EXPECT_EQ(step(), 100'000);
    EXPECT_EQ(store.loadTimeframe("main"), prior);
    EXPECT_EQ(source->history.size(), history);
    EXPECT_EQ(source->flow.size(), flow);
    ASSERT_NO_FATAL_FAILURE(selectMenu(QVariant::fromValue(qlonglong(300'000))));
    EXPECT_EQ(step(), 300'000);
    const auto restored = view().snapshot();
    EXPECT_EQ(restored.end - restored.start, oldClock.end - oldClock.start);
    EXPECT_EQ(header->liveInterval(), "");
    EXPECT_EQ(Peer::series(*window), btc);
    EXPECT_FALSE(header->equity());
    EXPECT_TRUE(Peer::paper(*window)->isEnabled());
    EXPECT_EQ(source->subscriptions, QStringList{btc});
    EXPECT_TRUE(source->releases.empty());
    EXPECT_EQ(source->history.back().product, btc);
    EXPECT_EQ(store.loadTimeframe("main"), prior);
}

TEST_F(ChartTest, PendingRefusedLostAndReconfirmedLeaseCannotReviveAnOldProjection) {
    ASSERT_NO_FATAL_FAILURE(open(10, 2204));
    const auto initial = projection()->generation;
    ASSERT_TRUE(Peer::select(*window, "ETH-USD"));
    EXPECT_FALSE(Peer::leases(*window).confirmedMain(btc));
    header->selectLiveInterval("100T");
    EXPECT_EQ(step(), 10'000);
    emit source->subscriptionRefused("ETH-USD", 8, "synthetic refusal");
    emit source->subscriptionAcknowledged("ETH-USD");
    EXPECT_EQ(Peer::series(*window), key);
    ASSERT_NE(projection(), nullptr);
    EXPECT_EQ(projection()->generation, initial);
    ASSERT_TRUE(Peer::select(*window, "SOL-USD"));
    Peer::timeout(*window);
    emit source->subscriptionAcknowledged("SOL-USD");
    EXPECT_TRUE(Peer::leases(*window).confirmedMain(btc));
    EXPECT_EQ(Peer::series(*window), key);
    emit source->connectionStatusChanged(false);
    settle();
    EXPECT_TRUE(bars().empty());
    EXPECT_FALSE(api().agentApiStateSnapshot().candlesReceivedAtMs);
    EXPECT_FALSE(api().chartAgentPort().snapshot().drawn);
    EXPECT_FALSE(view().flags().priceKnown);
    EXPECT_EQ(header->liveInterval(), "10T");
    EXPECT_TRUE(header->equityStatus().contains("disconnected"));
    const auto oldCount = source->requests.size();
    emit source->subscriptionAcknowledged(btc);
    emit source->connectionStatusChanged(true);
    emit source->subscriptionRefused(btc, 8, "synthetic refusal");
    emit source->subscriptionAcknowledged(btc);
    settle();
    EXPECT_EQ(source->requests.size(), oldCount);
    EXPECT_FALSE(Peer::leases(*window).subscribed());
    Peer::retry(*window);
    emit source->subscriptionAcknowledged(btc);
    ASSERT_TRUE(Peer::leases(*window).confirmedMain(btc));
    ASSERT_NO_FATAL_FAILURE(supply(firstId + 10000, 2100));
    ASSERT_NE(projection(), nullptr);
    EXPECT_GT(projection()->generation, initial);
    EXPECT_FALSE(at(firstId));
    EXPECT_EQ(header->liveInterval(), "10T");
    ASSERT_TRUE(Peer::select(*window, "ETH-USD"));
    emit source->subscriptionAcknowledged("ETH-USD");
    source->live(row(firstId, utc + 1));
    emit source->subscriptionAcknowledged(btc);
    settle();
    EXPECT_EQ(Peer::series(*window), "ETH-USD");
    EXPECT_FALSE(source->candles.tickWindow(10'000));
    EXPECT_EQ(header->timeframes().size(), 8);
    EXPECT_TRUE(header->liveInterval().isEmpty());
    EXPECT_TRUE(header->equityStatus().isEmpty());
    EXPECT_EQ(source->releases.count(btc), 1);
}

TEST_F(ChartTest, NormalFormingPrefixDrawsPricesAndReservesRightPaddingWithoutWarning) {
    ASSERT_NO_FATAL_FAILURE(open(100, 22'037));
    ASSERT_TRUE(camera().valid);
    const auto data = bars();
    ASSERT_EQ(data.size(), 221u);
    EXPECT_EQ(data.back().ticks.state, Coverage::Forming);
    EXPECT_EQ(data.back().ticks.observed, 37);
    EXPECT_TRUE(header->equityStatus().isEmpty()) << header->equityStatus().toStdString();
    EXPECT_GT(camera().drawnEndMs, data.back().timeEndMs);
    hover(firstId + 22030);
    EXPECT_EQ(readout().title(), "BTC-USD · 100T");
    EXPECT_EQ(readout().note(), "37/100 · Forming");
    EXPECT_TRUE(root->property("priced").toBool());
    EXPECT_NE(chart->priceAxisSource(), nullptr);
    const auto shot = image("100T-normal");
    EXPECT_GT(ink(shot, 0, chart->width()), 50);
    EXPECT_TRUE(chart->paneRenderSource()->timeText->ticks.size() > 1);
    EXPECT_TRUE(Peer::leases(*window).confirmedMain(btc));
}

TEST_F(ChartTest, TheNewestLiveCloseHasItsGuideAndTagAtEveryTickSizeAndUnderAnyPan) {
    uint64_t last = firstId + 12'005;
    ASSERT_NO_FATAL_FAILURE(open(10, last - firstId + 1));
    const auto closeOf = [](uint64_t id) { return row(id, utc).price; };
    const auto advance = [&] {
        source->live(row(++last, utc));
        return until([&] { return view().linePrice() == closeOf(last); });
    };
    for (const int n : {10, 100, 1000}) {
        SCOPED_TRACE(n);
        if (n != 10) {
            choose(n);
            EXPECT_EQ(view().linePrice(), 0) << "nothing is carried over from the other interval";
            ASSERT_TRUE(until([&] { return projection() && projection()->stream == "live" && at(last); }));
        }
        EXPECT_DOUBLE_EQ(view().linePrice(), closeOf(last));
        ASSERT_NO_FATAL_FAILURE(expectIndependentSwitches(closeOf(last)));
        // The open candle moves and both follow it.
        ASSERT_TRUE(advance());
        expectClose(closeOf(last), true, true, QString("%1T-last-close").arg(n));
    }
    EXPECT_EQ(bars().back().ticks.state, Coverage::Forming);
    EXPECT_FALSE(chart->layers()->barCountdown()) << "a trade count has no clock to count down";

    // Away from the newest candle, at the same prices.
    chart->view()->setAutoPriceScale(false);
    chart->view()->enableAutoScroll(false);
    const auto shown = view().snapshot();
    const auto span = shown.end - shown.start;
    view().viewPtr()->setViewport(shown.start - 3 * span, shown.end - 3 * span, shown.low, shown.high);
    settle();
    ASSERT_LT(camera().drawnEndMs, double(last * unit));
    expectClose(closeOf(last), true, true);
    ASSERT_TRUE(advance());
    expectClose(closeOf(last), true, true, "1000T-last-close-detached");

    const double gone = closeOf(last);
    emit source->connectionStatusChanged(false);
    ASSERT_TRUE(until([&] { return header->equityStatus().contains("disconnected"); }));
    EXPECT_EQ(view().linePrice(), 0);
    expectClose(gone, false, false);
}

TEST_F(ChartTest, ADisputedNewestTradeHidesTheCloseUntilATrustedOneFollows) {
    constexpr uint64_t last = firstId + 12'009; // closes its 10T slot
    ASSERT_NO_FATAL_FAILURE(open(10, last - firstId + 1));
    const double price = row(last, utc).price;
    ASSERT_DOUBLE_EQ(view().linePrice(), price);
    chart->view()->setAutoPriceScale(false);
    expectClose(price, true, true);
    auto mismatch = row(last, utc);
    mismatch.price += 1;
    source->live(mismatch);
    ASSERT_TRUE(until([&] { return at(last) && at(last)->ticks.state == Coverage::Conflict; }));
    EXPECT_EQ(view().linePrice(), 0) << "older candles are still priced and are not a stand-in";
    EXPECT_GT(bars().size(), 1000u);
    EXPECT_TRUE(root->property("priced").toBool());
    expectClose(price, false, false, "10T-last-close-disputed");
    source->live(row(last + 1, utc));
    ASSERT_TRUE(until([&] { return view().linePrice() == row(last + 1, utc).price; }));
    expectClose(row(last + 1, utc).price, true, true);
}

TEST_F(ChartTest, LeavingALiveTickChartNeverShowsItsCloseOnAnotherSeries) {
    ASSERT_NO_FATAL_FAILURE(open(100, 8'021));
    const double live = row(firstId + 8'020, utc).price;
    ASSERT_DOUBLE_EQ(view().linePrice(), live);
    ASSERT_TRUE(header->submitTimeframe("1m").isEmpty());
    EXPECT_NE(view().linePrice(), live);
    ASSERT_TRUE(header->submitTimeframe("100T").isEmpty());
    EXPECT_EQ(view().linePrice(), 0) << "no book, clock trade or earlier projection stands in";
}

TEST_F(ChartTest, MissingSlotHasNoInkOrClockAndRepairUpdatesTheStationaryHover) {
    constexpr uint64_t count = 22'037;
    constexpr auto gap = firstId + 12'000;
    constexpr auto left = gap - 200, right = gap + 200;
    constexpr auto older = firstId + 100;
    ASSERT_NO_FATAL_FAILURE(open(100, count, [](uint64_t id) {
        return id == older + 33 || id == left || (id >= gap && id < gap + 100) || id == right + 99;
    }));
    const auto timestamp = [](uint64_t id) { return utc - int64_t(firstId + count - 1 - id); };
    EXPECT_FALSE(at(gap));
    ASSERT_TRUE(at(left) && at(right));
    EXPECT_EQ(at(left)->ticks.observed, 99);
    EXPECT_FALSE(at(left)->ticks.firstPresent);
    EXPECT_EQ(at(left)->exchangeMs, timestamp(left + 1));
    EXPECT_FALSE(at(right)->ticks.lastPresent);
    EXPECT_EQ(header->equityStatus(), "Missing trades in view");
    // Restrict the viewport to a range containing the three gaps. The much
    // older damaged slot and uncertainty about the page remain after repair.
    const auto begin = int64_t((gap - 2800) * unit);
    view().livePlacement().enableAutoScroll(false);
    view().viewPtr()->setViewport(begin, begin + 5600 * unit, 69'000, 71'000);
    settle();
    ASSERT_GT(x(gap + 100) - x(gap), 8);
    // With the pointer outside the plot, only the candle layer can supply
    // candle-coloured body pixels in the tested columns.
    const auto hole = image("100T-gap");
    EXPECT_EQ(ink(hole, x(gap) + 2, x(gap + 100) - 2), 0);
    EXPECT_GT(ink(hole, x(gap - 100), x(gap)), 0);
    EXPECT_GT(ink(hole, x(gap + 100), x(gap + 200)), 0);
    EXPECT_GT(ink(hole, x(left), x(left + 100)), 0) << "99 known fills still draw a body";
    hover(left + 50);
    EXPECT_EQ(readout().note(), "99/100 · Partial · Provisional open");
    EXPECT_TRUE(readout().hasBar());
    const auto clock = chart->paneRenderSource()->crosshairTime;
    ASSERT_TRUE(clock.shown);
    EXPECT_EQ(qint64(clock.timeMs), timestamp(left + 1));
    EXPECT_EQ(clock.timeframeMs, 1);
    image("100T-provisional-open");
    hover(right + 50);
    EXPECT_EQ(readout().note(), "99/100 · Partial · Provisional close");
    hover(gap + 50);
    EXPECT_FALSE(readout().hasBar());
    EXPECT_TRUE(readout().prices().isEmpty());
    EXPECT_EQ(readout().note(), "0/100 · Missing trades");
    EXPECT_FALSE(chart->paneRenderSource()->crosshairTime.shown);
    image("100T-gap-hover");
    const auto detached = camera().drawnStartMs;
    source->live(row(left, timestamp(left)));
    source->live(row(right + 99, timestamp(right + 99)));
    // The earliest ID can arrive last, with a later exchange timestamp
    // than the next slot. Its ID still sets the open and the hover clock.
    for (auto id = gap + 1; id < gap + 100; ++id) source->live(row(id, timestamp(id)));
    const auto late = row(gap, timestamp(gap + 233));
    source->live(late);
    ASSERT_TRUE(until([&] { return at(gap) && at(gap)->isClosed; }));
    settle();
    EXPECT_EQ(camera().drawnStartMs, detached);
    EXPECT_EQ(readout().note(), "100/100 · Complete");
    EXPECT_TRUE(chart->paneRenderSource()->crosshairTime.shown);
    EXPECT_EQ(qint64(chart->paneRenderSource()->crosshairTime.timeMs), late.exchangeMs);
    EXPECT_EQ(at(gap)->open, late.price);
    EXPECT_EQ(at(gap)->close, row(gap + 99, timestamp(gap + 99)).price);
    ASSERT_TRUE(at(gap + 100));
    EXPECT_GT(at(gap)->exchangeMs, at(gap + 100)->exchangeMs);
    EXPECT_TRUE(header->equityStatus().isEmpty()) << header->equityStatus().toStdString();
    EXPECT_FALSE(at(older)->isClosed);
    EXPECT_GT(ink(image("100T-repaired"), x(gap) + 2, x(gap + 100) - 2), 0);
    auto disagreement = row(gap + 7, timestamp(gap + 7));
    disagreement.price += 5;
    source->live(disagreement);
    ASSERT_TRUE(until([&] { return at(gap) && at(gap)->ticks.conflicts == 1; }));
    settle();
    EXPECT_EQ(readout().note(), "99/100 · Conflict");
    EXPECT_EQ(header->equityStatus(), "Conflicting trades excluded");
    image("100T-conflict");
    const auto noConflict = begin - 4000 * unit;
    view().viewPtr()->setViewport(noConflict, noConflict + 1000 * unit, 69'000, 71'000);
    settle();
    EXPECT_TRUE(header->equityStatus().isEmpty());
}

TEST_F(ChartTest, AQuarantinedSingletonWithdrawsEveryTraceOfItsPriceWithoutMovingTheEdge) {
    constexpr auto id = firstId + 12'052;
    ASSERT_NO_FATAL_FAILURE(open(100, 22'025, [](auto i) {
        return i >= id - 52 && i < id + 48 && i != id;
    }));
    const auto end = view().snapshot().end;
    hover(id);
    ASSERT_TRUE(readout().hasBar());
    EXPECT_TRUE(readout().note().contains("Provisional open and close"));
    auto mismatch = row(id, at(id)->exchangeMs);
    mismatch.price += 1;
    source->live(mismatch);
    ASSERT_TRUE(until([&] { return !at(id); }));
    settle();
    EXPECT_EQ(readout().note(), "0/100 · Conflicting trades");
    EXPECT_FALSE(readout().hasBar());
    EXPECT_FALSE(chart->paneRenderSource()->crosshairTime.shown);
    EXPECT_EQ(view().snapshot().end, end);
    EXPECT_DOUBLE_EQ(view().linePrice(), row(firstId + 22'024, utc).price) << "an older slot never decides the close";
    EXPECT_EQ(header->equityStatus(), "Conflicting trades excluded");
}

TEST_F(ChartTest, LoadingBecomesPartialAtTheSamePriceVolumeAndPointer) {
    // 99 fills on the first slot. The earlier fetch is still pending.
    ASSERT_NO_FATAL_FAILURE(open(100, 8'021, [](auto id) { return id == firstId; }));
    ASSERT_TRUE(at(firstId));
    EXPECT_EQ(at(firstId)->ticks.state, Coverage::Loading);
    hover(firstId + 50);
    EXPECT_EQ(readout().note(), "99/100 · Loading · Provisional open");
    AgentApi::ValidationResult query;
    query.timeframeMs = step();
    query.startMs = int64_t(firstId * unit);
    query.endMs = query.startMs + step();
    query.limit = 1;
    const auto before = api().agentApiCandlesSnapshot(query);
    ASSERT_TRUE(before && before->bars.size() == 1 && before->meta.ticks);
    EXPECT_EQ(before->bars.front().ticks.state, Coverage::Loading);
    const auto ohlc = readout().prices(), volume = readout().volume();
    ASSERT_FALSE(ohlc.isEmpty());
    QSignalSpy changes(&readout(), &chart::CandleReadoutQml::changed);
    source->answer(next());
    source->answer(next());
    ASSERT_TRUE(until([&] { return at(firstId) && at(firstId)->ticks.state == Coverage::Incomplete; }));
    const auto after = api().agentApiCandlesSnapshot(query);
    ASSERT_TRUE(after && after->bars.size() == 1 && after->meta.ticks);
    EXPECT_EQ(after->meta.ticks->generation, before->meta.ticks->generation);
    EXPECT_GT(after->meta.ticks->revision, before->meta.ticks->revision);
    EXPECT_EQ(after->bars.front().ticks.state, Coverage::Incomplete);
    EXPECT_EQ(after->bars.front().volume, before->bars.front().volume);
    EXPECT_EQ(readout().prices(), ohlc);
    EXPECT_EQ(readout().volume(), volume);
    EXPECT_GT(changes.count(), 0);
    EXPECT_EQ(readout().note(), "99/100 · Partial · Provisional open");
    EXPECT_EQ(header->equityStatus(), "Missing trades in view");
}

TEST_F(ChartTest, ReadOnlyAxisMetadataIsNeverAnUpstreamSubscriptionOrNumericSelection) {
    ASSERT_NO_FATAL_FAILURE(open(10, 2'207, [](auto id) { return id == firstId + 1110; }));
    const auto state = api().agentApiStateSnapshot();
    EXPECT_EQ(state.meta.symbol, key);
    EXPECT_EQ(state.activeTimeframeMs, 10'000);
    EXPECT_EQ(state.servedTimeframesMs, (QList<qint64>{10'000, 100'000, 1'000'000}));
    EXPECT_TRUE(state.candlesReceivedAtMs);
    EXPECT_FALSE(state.tradesReceivedAtMs);
    const auto snapshot = api().chartAgentPort().snapshot(api().agentApiMetadata());
    const auto viewport = AgentApi::viewportJson(snapshot)["data"].toObject();
    EXPECT_EQ(viewport["axis"].toString(), "tradeIds");
    EXPECT_EQ(viewport["ticks"].toInt(), 10);
    EXPECT_EQ(viewport["product"].toString(), btc);
    EXPECT_FALSE(viewport.contains("unitsPerExecution"));
    EXPECT_TRUE(snapshot.drawn);
    EXPECT_FALSE(snapshot.heatmapTimeframeMs);
    AgentApi::ValidationResult query;
    query.timeframeMs = 10'000;
    query.startMs = int64_t(firstId + 1110) * unit;
    query.endMs = query.startMs + 4 * step();
    query.limit = 1;
    const auto data = api().agentApiCandlesSnapshot(query);
    ASSERT_TRUE(data && data->bars.size() == 1);
    EXPECT_EQ(data->nextStartMs, query.startMs + step());
    EXPECT_EQ(data->bars.front().ticks.observed, 9);
    EXPECT_FALSE(data->bars.front().ticks.firstPresent);
    ASSERT_TRUE(data->meta.ticks && snapshot.meta.ticks);
    EXPECT_EQ(data->meta.ticks->revision, snapshot.meta.ticks->revision);
    EXPECT_EQ(data->meta.ticks->generation, snapshot.meta.ticks->generation);
    EXPECT_EQ(data->meta.ticks->stream, "live");
    query.timeframeMs = 100'000;
    EXPECT_FALSE(api().agentApiCandlesSnapshot(query));
    AgentApi::ControlBody body;
    body.timeframeMs = 100'000;
    body.lockMid = true;
    body.layers = {{"footprintRowMode", "auto"}};
    for (const auto* kind : {"timeframe", "viewport", "layers", "heatmap/settings"})
        EXPECT_EQ(api().agentApiApplyControl(kind, body).status, 422) << kind;
    EXPECT_FALSE(Peer::select(*window, key));
    EXPECT_EQ(Peer::settings(*window).activeSymbol(), "BTC-USD");
    EXPECT_EQ(step(), 10'000);
    EXPECT_EQ(source->subscriptions, QStringList{btc});
    EXPECT_TRUE(source->releases.empty());
    EXPECT_TRUE(api().agentApiBookSnapshot(2).bids.empty());
    EXPECT_TRUE(api().agentApiHeatmapSnapshot()["tickUnits"].isNull());
}

TEST_F(ChartTest, WheelPanPrependRetuneAndFollowUseAbsoluteIds) {
    ASSERT_NO_FATAL_FAILURE(open(100, 22'037));
    const auto span = view().snapshot().end - view().snapshot().start;
    wheel(point(chart->width() / 2), 240);
    EXPECT_LT(view().snapshot().end - view().snapshot().start, span);
    drag(point(650), point(900));
    EXPECT_FALSE(view().snapshot().followLive);
    const auto before = camera();
    const auto old = chart::live_ticks::visible(before.drawnStartMs, before.drawnEndMs);
    ASSERT_TRUE(old);
    const auto anchor = source->candles.nearestObservedId(step(), *old);
    ASSERT_TRUE(anchor);
    const auto x0 = x(*anchor);
    const auto stored = view().snapshot();
    source->live(row(firstId - 999, utc - 100'000));
    source->live(row(firstId + 22'204, utc + 200));
    ASSERT_TRUE(until([&] { return at(firstId - 999) && at(firstId + 22'204); }));
    settle();
    EXPECT_NEAR(x(*anchor), x0, .01);
    EXPECT_EQ(view().snapshot().start, stored.start);
    EXPECT_EQ(view().snapshot().end, stored.end);
    image("100T-detached");
    const auto previous = projection()->generation;
    choose(1000);
    EXPECT_FALSE(projection());
    EXPECT_FALSE(view().flags().priceKnown);
    EXPECT_FALSE(api().agentApiStateSnapshot().candlesReceivedAtMs);
    EXPECT_FALSE(api().chartAgentPort().snapshot().drawn);
    ASSERT_TRUE(until([&] { return projection() && projection()->generation > previous && at(*anchor); }));
    settle();
    EXPECT_FALSE(view().snapshot().followLive);
    EXPECT_NEAR(x(*anchor), x0, 1.1);
    EXPECT_NEAR(camera().timeAtXDev(x(*anchor) * camera().dpr), double(*anchor * unit), .5);
    const auto last = view().snapshot().end;
    source->live(row(firstId + 33'000, utc + 8000));
    ASSERT_TRUE(until([&] { return at(firstId + 33'000).has_value(); }));
    settle();
    EXPECT_EQ(view().snapshot().end, last);
    view().livePlacement().enableAutoScroll(true);
    settle();
    EXPECT_TRUE(view().snapshot().followLive);
    EXPECT_GT(camera().drawnEndMs, double((firstId + 34'000) * unit));
    EXPECT_LT(camera().drawnEndMs, double((firstId + 100'000) * unit));
    EXPECT_TRUE(view().commands().fitView(true, true));
    EXPECT_TRUE(view().snapshot().autoScale);
    EXPECT_EQ(source->subscriptions, QStringList{btc});
}

TEST_F(ChartTest, OldWireReplyIsDrainedOnceAndExplicitReselectionRecoversAnEarlyFailure) {
    source->confirmed();
    choose(10);
    auto first = next();
    choose(100);
    choose(1000);
    settle();
    EXPECT_EQ(source->requests.size(), 1u);
    first.rows.push_back(row(firstId, utc));
    source->answer(first);
    auto second = next();
    EXPECT_FALSE(at(firstId));
    ASSERT_NE(first.req, second.req);
    second.status = "refused";
    second.reason = "unknown symbol";
    second.coveredToMs = second.startMs;
    source->answer(second);
    ASSERT_TRUE(until([&] { return header->equityStatus().contains("unavailable"); }));
    EXPECT_TRUE(bars().empty());
    EXPECT_FALSE(api().chartAgentPort().snapshot().drawn);
    emit source->subscriptionAcknowledged(btc);
    settle(12);
    EXPECT_EQ(source->requests.size(), 2u) << "no implicit retry per frame or duplicate ack";
    choose(1000);
    ASSERT_NO_FATAL_FAILURE(supply(firstId + 3000, 9000));
    EXPECT_FALSE(at(firstId));
    EXPECT_EQ(bars().size(), 9u);
    auto inFlight = next();
    settle();
    ASSERT_TRUE(api().chartAgentPort().snapshot().drawn);
    ASSERT_TRUE(header->submitTimeframe("1m").isEmpty());
    EXPECT_FALSE(api().chartAgentPort().snapshot().drawn);
    EXPECT_FALSE(api().agentApiStateSnapshot().candlesReceivedAtMs);
    ASSERT_EQ(Peer::series(*window), btc);
    inFlight.rows.push_back(row(firstId, inFlight.endMs - 1));
    source->answer(inFlight);
    source->live(row(firstId + 13'000, utc + 1));
    settle();
    EXPECT_FALSE(source->candles.tickWindow(1'000'000));
    EXPECT_TRUE(header->equityStatus().isEmpty());
    EXPECT_TRUE(header->liveInterval().isEmpty());
    EXPECT_EQ(source->subscriptions, QStringList{btc});
    EXPECT_TRUE(source->releases.empty());
}

TEST_F(ChartTest, EmptyPagesAreUnavailableAndNeverAcquireClockPrices) {
    source->confirmed();
    choose(100);
    source->answer(next());
    source->answer(next());
    ASSERT_TRUE(until([&] { return header->equityStatus().contains("No trade history"); }));
    EXPECT_EQ(source->requests.size(), 2u);
    EXPECT_TRUE(bars().empty());
    EXPECT_FALSE(view().flags().priceKnown);
    EXPECT_EQ(view().linePrice(), 0);
    EXPECT_FALSE(api().agentApiStateSnapshot().candlesReceivedAtMs);
    EXPECT_FALSE(api().chartAgentPort().snapshot().drawn);
    AgentApi::ValidationResult query;
    query.timeframeMs = step();
    query.startMs = firstId * unit;
    query.endMs = query.startMs + step();
    const auto data = api().agentApiCandlesSnapshot(query);
    ASSERT_TRUE(data);
    EXPECT_TRUE(data->bars.empty());
    EXPECT_EQ(data->timeframeMs, step());
    EXPECT_FALSE(root->property("priced").toBool());
    EXPECT_EQ(chart->priceAxisSource(), nullptr);
    image("100T-empty");
}

TEST_F(ChartTest, UpperBoundPriceAndExchangeTimeRemainUsableAtTwoDensities) {
    constexpr uint64_t end = chart::live_ticks::lastId;
    source->confirmed();
    choose(10);
    ASSERT_NO_FATAL_FAILURE(supply(end + 1 - 2200, 2200));
    settle();
    for (const int dpr : {1, 2}) {
        QString error;
        if (dpr == 2) {
            ASSERT_TRUE(scene.setDevicePixelRatio(dpr, &error)) << error.toStdString();
            scene.window()->screenChanged(scene.window()->screen());
            settle();
        }
        ASSERT_TRUE(camera().valid);
        EXPECT_EQ(camera().dpr, dpr);
        hover(end - 404);
        ASSERT_TRUE(readout().hasBar());
        EXPECT_EQ(readout().note(), "10/10 · Complete");
        const auto time = chart->paneRenderSource()->crosshairTime;
        EXPECT_TRUE(time.shown);
        EXPECT_EQ(qint64(time.timeMs), utc - 409);
        EXPECT_NEAR(camera().timeAtXDev(x(end - 404) * dpr), double((end - 404) * unit), 3.);
        EXPECT_GT(ink(image("10T-limit-" + QString::number(dpr) + "x"), 0, chart->width()), 20);
    }
    source->live(row(end + 1, utc + 1));
    ASSERT_TRUE(until([&] { return header->equityStatus().contains("unavailable"); }));
    EXPECT_TRUE(bars().empty());
    EXPECT_FALSE(readout().hasBar());
    EXPECT_FALSE(api().chartAgentPort().snapshot().drawn);
}

// The render callbacks touch only this thread-safe test probe. An older
// frame that was already synchronizing at publication cannot satisfy it.
struct SwapProbe {
    std::atomic<int64_t> ready{0}, sync{0}, drawn{0}, swapped{0};
    static auto attach(QQuickWindow* view) {
        auto probe = std::make_shared<SwapProbe>();
        QObject::connect(view, &QQuickWindow::beforeSynchronizing, view, [probe] {
            if (probe->ready && !probe->sync) probe->sync = nowNs();
        }, Qt::DirectConnection);
        QObject::connect(view, &QQuickWindow::afterRendering, view, [probe] {
            if (probe->sync && !probe->drawn) probe->drawn = nowNs();
        }, Qt::DirectConnection);
        QObject::connect(view, &QQuickWindow::frameSwapped, view, [probe] {
            if (probe->drawn && !probe->swapped) probe->swapped = nowNs();
        }, Qt::DirectConnection);
        return probe;
    }
};
// QQuickRenderControl has no focusable platform surface. Drive the actual
// chart window separately for native menus, key routing and focus handling.
TEST(LiveTickWindow, MenuFocusAndKeyboard) {
    auto fixture = std::make_unique<SyntheticSource>();
    auto* source = fixture.get();
    auto window = Peer::make(std::move(fixture), {[] { return utc + 1; }, [] { return int64_t(0); }});
    auto* dock = window->findChild<ChartDock*>();
    ASSERT_TRUE(dock && dock->qquickView() && dock->qquickView()->rootObject());
    auto* view = dock->qquickView();
    auto* root = view->rootObject();
    auto* model = dock->header();
    ASSERT_TRUE(model);
    source->confirmed();
    dock->setFloating(true);
    dock->resize(870, 525);
    dock->show();
    auto focus = [&] {
        dock->activateWindow();
        dock->qmlContainer()->setFocus();
        view->requestActivate();
        root->forceActiveFocus();
        return QTest::qWaitFor([&] {
            return root->hasActiveFocus() && view->isExposed() && model->acceptsChartKeys();
        });
    };
    ASSERT_TRUE(focus());
    auto* anchor = model->control("headerTimeframeMenu");
    ASSERT_TRUE(anchor && anchor->isVisible());
    QTest::mouseClick(view, Qt::LeftButton, {}, anchor->mapToScene(anchor->boundingRect().center()).toPoint());
    auto* menu = model->controlsMenu()->findChild<QMenu*>("controlsTimeframes");
    ASSERT_TRUE(menu && until([&] { return menu->isVisible(); }));
    EXPECT_FALSE(model->acceptsChartKeys());
    QAction* choice = nullptr;
    for (auto* action : menu->actions()) if (action->data().toString() == "10T") choice = action;
    ASSERT_TRUE(choice && choice->isEnabled());
    auto probe = SwapProbe::attach(view);
    QObject receiver;
    QObject::connect(&source->candles, &CandleSeriesBuffer::candlesDirty, &receiver,
        [&](const QString& symbol, int64_t step, qint64, qint64) {
            Bar bar;
            if (symbol == key && step == 10'000 && source->candles.newestBar(key, step, bar) && !probe->ready)
                probe->ready = nowNs();
        });
    const auto selection = nowNs();
    QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(choice).center());
    ASSERT_TRUE(until([&] { return !menu->isVisible() && model->liveInterval() == "10T"; }));
    ASSERT_TRUE(until([&] { return !source->requests.empty(); }));
    auto page = source->requests.front();
    for (int i = 0; i < 2103; ++i) page.rows.push_back(row(firstId + i, utc - 2102 + i));
    source->live(page.rows.back());
    source->answer(std::move(page));
    ASSERT_TRUE(until([&] { return probe->ready.load(); }));
    ASSERT_GE(probe->ready.load(), selection);
    ASSERT_TRUE(source->candles.tickWindow(10'000));
    // The offscreen QPA has no swapchain to present. Its Metal readbacks
    // are measured in TickTiming below. Only Cocoa has a native window.
    if (QApplication::platformName() == "cocoa") {
        view->requestUpdate();
        ASSERT_TRUE(QTest::qWaitFor([&] { return probe->swapped.load(); }));
        ASSERT_GE(probe->sync.load(), probe->ready.load());
        ASSERT_GE(probe->drawn.load(), probe->sync.load());
        ASSERT_GE(probe->swapped.load(), probe->drawn.load());
        auto* chart = root->findChild<UnifiedGridRenderer*>("unifiedGridRenderer");
        ASSERT_TRUE(chart);
        auto* projection = source->candles.tickWindow(10'000);
        ASSERT_TRUE(projection);
        const auto generation = projection->generation, revision = projection->revision;
        const auto ack = chart->agentPort().rendered().second;
        ASSERT_GT(ack, 0u);
        ASSERT_TRUE(chart->agentPort().snapshot().drawn);
        // A separate GUI-thread grab confirms the same stable projection.
        // It is not a capture of the physical screen or the swapped framebuffer.
        const auto frame = view->grabWindow().convertToFormat(QImage::Format_RGB32);
        ASSERT_FALSE(frame.isNull());
        projection = source->candles.tickWindow(10'000);
        ASSERT_TRUE(projection && projection->generation == generation && projection->revision == revision);
        const auto up = chart->candles()->property("candleUpColor").value<QColor>().rgb();
        const auto down = chart->candles()->property("candleDownColor").value<QColor>().rgb();
        const double ratio = double(frame.width()) / view->width();
        const auto origin = chart->mapToScene({0, 0});
        const auto plot = QRectF(origin * ratio, chart->size() * ratio).toAlignedRect().intersected(frame.rect());
        int colored = 0;
        for (int y = plot.top(); y <= plot.bottom(); ++y)
            for (int x = plot.left(); x <= plot.right(); ++x)
                colored += frame.pixel(x, y) == up || frame.pixel(x, y) == down;
        EXPECT_GT(colored, 20);
        const auto dir = qEnvironmentVariable("SENTINEL_LIVE_TICK_SHOTS");
        const auto platform = QApplication::platformName();
        if (!dir.isEmpty())
            EXPECT_TRUE(QDir().mkpath(dir) && frame.save(QDir(dir).filePath("synthetic-10T-window-" + platform + ".png")));
        std::cout << "[synthetic-swap] platform=" << platform.toStdString() << " clock=steady-ns ticks=10 generation="
                  << generation << " revision=" << revision << " latestAck=" << ack << " selection=" << selection
                  << " priced=" << probe->ready << " sync=" << probe->sync << " afterRendering=" << probe->drawn
                  << " frameSwapped=" << probe->swapped << " grabColored=" << colored << std::endl;
    }
    ASSERT_TRUE(focus());
    auto type = [&](QByteArray token, const QString& selected) {
        for (const auto ch : token) QTest::keyClick(view, ch);
        auto* field = root->findChild<QQuickItem*>("intervalField");
        ASSERT_TRUE(field && field->hasActiveFocus());
        EXPECT_EQ(field->property("text").toString().toLower(), QString::fromLatin1(token));
        QTest::keyClick(view, Qt::Key_Return);
        ASSERT_TRUE(until([&] { return !field->hasActiveFocus() && root->hasActiveFocus(); }));
        EXPECT_EQ(model->liveInterval(), selected);
        EXPECT_EQ(Peer::series(*window), selected.isEmpty() ? btc : key);
    };
    ASSERT_NO_FATAL_FAILURE(type("100t", "100T"));
    ASSERT_NO_FATAL_FAILURE(type("1000t", "1000T"));
    ASSERT_NO_FATAL_FAILURE(type("10t", "10T"));
    ASSERT_NO_FATAL_FAILURE(type("5m", ""));
    EXPECT_EQ(model->timeframeMs(), 300'000);
    EXPECT_EQ(source->subscriptions, QStringList{btc});
    EXPECT_TRUE(source->releases.empty());
    dock->hide();
}

TEST_F(ChartTest, RevokingAnActiveLeaseClearsTheFrameAndRequiresARealRetry) {
    ASSERT_NO_FATAL_FAILURE(open(100, 21'001));
    const auto original = projection()->generation;
    const auto prior = source->requests.size();
    emit source->subscriptionRefused(" btc-usd ", 8, "lost subscription");
    emit source->subscriptionAcknowledged(btc);
    source->live(row(firstId + 21'001, utc + 1));
    settle();
    EXPECT_FALSE(Peer::leases(*window).subscribed());
    EXPECT_FALSE(projection());
    EXPECT_FALSE(view().flags().priceKnown);
    EXPECT_FALSE(api().chartAgentPort().snapshot().drawn);
    EXPECT_FALSE(api().agentApiStateSnapshot().candlesReceivedAtMs);
    EXPECT_EQ(header->equityStatus(), "Waiting for BTC-USD subscription");
    EXPECT_FALSE(header->submitTimeframe("10T").isEmpty());
    EXPECT_EQ(source->requests.size(), prior);
    Peer::retry(*window);
    EXPECT_EQ(source->subscriptions.count(btc), 2);
    emit source->subscriptionAcknowledged(btc);
    ASSERT_NO_FATAL_FAILURE(supply(firstId + 30'000, 21'000));
    ASSERT_GT(projection()->generation, original);
    EXPECT_FALSE(at(firstId));
    EXPECT_TRUE(header->equityStatus().isEmpty());
}

// Deliberate pauses for synthetic replies and readbacks are part of these
// times. They establish frame provenance, not live latency or presentation.
struct TickTiming : ChartTest, testing::WithParamInterface<int> {
    void sample(int n, const char* mode, bool supplyHistory) {
        QObject receiver;
        const auto expected = n * unit;
        const auto prior = projection() ? projection()->generation : 0;
        int64_t priced = 0, filled = 0;
        QObject::connect(&source->candles, &CandleSeriesBuffer::candlesDirty, &receiver,
            [&](const QString& symbol, int64_t width, qint64, qint64) {
                if (symbol != key || width != expected || !projection() || projection()->generation <= prior) return;
                const auto received = nowNs();
                const auto series = bars();
                if (!priced && !series.empty()) priced = received;
                if (!filled && std::count_if(series.begin(), series.end(), [](const auto& b) { return b.isClosed; }) >= 200)
                    filled = received;
            });
        const auto selection = nowNs();
        ASSERT_NO_FATAL_FAILURE(choose(n));
        uint64_t remaining = 0;
        if (supplyHistory) {
            const uint64_t count = 210 * n + 3;
            const auto first = std::min<uint64_t>(count, 95'000);
            remaining = count - first;
            ASSERT_NO_FATAL_FAILURE(supply(firstId + remaining, first));
        }
        ASSERT_TRUE(until([&] { return priced; }));
        ASSERT_NE(projection(), nullptr);
        const auto generation = projection()->generation;
        ASSERT_GT(generation, prior);
        const auto draw = [&](bool target) {
            const auto revision = projection()->revision;
            const auto before = api().chartAgentPort().rendered().second;
            const auto frame = image();
            const auto done = nowNs();
            const auto signal = rendered->load();
            const auto id = api().chartAgentPort().rendered().second;
            ASSERT_GT(id, before);
            ASSERT_GE(signal, target ? filled : priced);
            ASSERT_LE(signal, done);
            ASSERT_EQ(step(), expected);
            ASSERT_TRUE(projection() && projection()->generation == generation && projection()->revision == revision);
            ASSERT_TRUE(camera().valid);
            const auto series = bars();
            int visible = 0, bodies = 0;
            for (const auto& bar : series) {
                const auto cx = camera().xDev(bar.timeStartMs + step() * .5) / camera().dpr;
                if (!bar.isClosed || cx < 0 || cx >= chart->width()) continue;
                ++visible;
                // Check the actual readback around the drawn body centre.
                const auto cy = camera().yDev((bar.open + bar.close) * .5) / camera().dpr;
                const auto p = chart->mapToScene({cx, cy}).toPoint();
                const auto name = bar.close >= bar.open ? "candleUpColor" : "candleDownColor";
                const auto color = chart->candles()->property(name).value<QColor>().rgb();
                const auto area = QRect(p - QPoint(2, 2), QSize(5, 5)).intersected(frame.rect());
                bool match = false;
                for (int y = area.top(); y <= area.bottom() && !match; ++y)
                    for (int x = area.left(); x <= area.right(); ++x) match |= frame.pixel(x, y) == color;
                bodies += match;
            }
            std::cout << "[synthetic-timing] boundary=offscreen-steady-ns mode=" << mode << " ticks=" << n
                      << " generation=" << generation << " revision=" << revision << " frame=" << id
                      << " selection=" << selection << " priced=" << priced << " closed200=" << filled
                      << " afterRendering=" << signal << " readback=" << done << " visibleClosed=" << visible
                      << " matchedBodies=" << bodies << " requests=" << request << std::endl;
            EXPECT_GT(bodies, 0);
            if (target) EXPECT_GE(visible, 200);
            save(frame, QStringLiteral("%1T-%2-%3").arg(n).arg(mode).arg(target ? "closed-200" : "first-priced"));
        };
        ASSERT_NO_FATAL_FAILURE(draw(filled != 0));
        while (remaining) {
            auto older = next();
            const auto count = std::min<uint64_t>(remaining, 95'000);
            remaining -= count;
            older.rows.reserve(count);
            for (uint64_t i = 0; i < count; ++i)
                older.rows.push_back(row(firstId + remaining + i, older.endMs - int64_t(count - i)));
            source->answer(std::move(older));
            ASSERT_TRUE(until([&] { return at(firstId + remaining).has_value(); }));
            if (filled) ASSERT_NO_FATAL_FAILURE(draw(true));
        }
        ASSERT_NE(filled, 0);
    }
};

TEST_P(TickTiming, SelectionDataAndPricedRender) {
    source->confirmed();
    const auto n = GetParam();
    ASSERT_NO_FATAL_FAILURE(sample(n, "cold", true));
    ASSERT_TRUE(header->submitTimeframe("1m").isEmpty());
    settle(2);
    ASSERT_NO_FATAL_FAILURE(sample(n, "repeat", true));
    if (n == 1000) {
        for (const auto width : {100, 10, 1000}) ASSERT_NO_FATAL_FAILURE(sample(width, "retune", false));
    }
    EXPECT_EQ(source->subscriptions, QStringList{btc});
}
INSTANTIATE_TEST_SUITE_P(Synthetic, TickTiming, testing::Values(10, 100, 1000));

TEST_F(ChartTest, DetachedOverTwoHundredBlocksKeepsItsObservedAnchorPastEviction) {
    source->confirmed();
    choose(1000);
    constexpr auto tail = firstId + 210'002;
    ASSERT_NO_FATAL_FAILURE(supply(tail + 1 - 95'000, 95'000));
    for (const auto [offset, count] : {std::pair{20'003, 95'000}, std::pair{0, 20'003}}) {
        auto page = next();
        page.rows.reserve(count);
        for (int i = 0; i < count; ++i)
            page.rows.push_back(row(firstId + offset + i, page.endMs - (count - i)));
        source->answer(std::move(page));
        ASSERT_TRUE(until([&] { return at(firstId + offset).has_value(); }));
    }
    settle();
    const auto prior = projection()->revision;
    view().livePlacement().enableAutoScroll(false);
    const auto begin = int64_t(firstId + 999) * unit;
    view().viewPtr()->setViewport(begin, begin + 200'001 * unit, 69'000, 71'000);
    settle();
    ASSERT_TRUE(until([&] { return projection() && projection()->revision > prior; }));
    const auto raster = camera();
    const auto ids = chart::live_ticks::visible(raster.drawnStartMs, raster.drawnEndMs);
    ASSERT_TRUE(ids);
    ASSERT_GE(ids->last / 1000 - ids->first / 1000 + 1, 201u);
    const auto anchor = source->candles.nearestObservedId(step(), *ids);
    ASSERT_TRUE(anchor);
    const auto pinned = Peer::pin(*window);
    ASSERT_TRUE(pinned && pinned->first <= *anchor && *anchor <= pinned->last);
    EXPECT_EQ(pinned->last / 1000 - pinned->first / 1000 + 1, 200u);
    const auto stored = view().snapshot();
    const auto before = x(*anchor);
    const auto requests = source->requests.size();
    // Occupy 260 new blocks. At 250 retained blocks the unpinned old
    // window would be entirely gone, even though the chart has not moved.
    for (uint64_t i = 1; i <= 260; ++i) source->live(row(tail + i * 1000, utc + int64_t(i)));
    ASSERT_TRUE(until([&] { return at(tail + 260'000).has_value(); }));
    settle();
    ASSERT_TRUE(at(*anchor));
    EXPECT_TRUE(at(*anchor)->isClosed);
    EXPECT_FALSE(at(tail));
    EXPECT_EQ(source->candles.tickIssue(step(), int64_t(tail * unit)), CandleSeriesBuffer::TickIssue::Unavailable);
    EXPECT_FALSE(view().snapshot().followLive);
    EXPECT_EQ(view().snapshot().start, stored.start);
    EXPECT_EQ(view().snapshot().end, stored.end);
    EXPECT_NEAR(x(*anchor), before, .01);
    EXPECT_EQ(source->requests.size(), requests);
    EXPECT_EQ(header->equityStatus(), "Trade history unavailable here");
    image("1000T-detached-after-eviction");
    choose(100);
    ASSERT_TRUE(until([&] { return at(*anchor).has_value(); }));
    settle();
    EXPECT_FALSE(view().snapshot().followLive);
    EXPECT_NEAR(x(*anchor), before, 1.1);
}

TEST_F(ChartTest, NarrowProvisionalEndpointsStayReadableAndCompressedGapsStayEmpty) {
    constexpr auto gap = firstId + 12'000;
    constexpr auto singleton = gap - 500;
    ASSERT_NO_FATAL_FAILURE(open(100, 22'037, [](uint64_t id) {
        return (id >= singleton && id < singleton + 100 && id != singleton + 50) ||
               (id >= gap && id < gap + 100);
    }));
    root->setWidth(480);
    settle();
    view().livePlacement().enableAutoScroll(false);
    const auto start = int64_t(gap - 4000) * unit;
    view().viewPtr()->setViewport(start, start + 8'000 * unit, 69'000, 71'000);
    settle();
    const auto imageBeforeHover = image("480-compressed-gap");
    ASSERT_GE(x(gap + 100) - x(gap), 4);
    EXPECT_EQ(ink(imageBeforeHover, x(gap) + 1, x(gap + 100) - 1), 0);
    EXPECT_GT(ink(imageBeforeHover, x(gap - 100), x(gap)), 0);
    EXPECT_GT(ink(imageBeforeHover, x(gap + 100), x(gap + 200)), 0);
    hover(singleton + 50);
    EXPECT_EQ(readout().note(), "1/100 · Partial · Provisional open and close");
    image("480-provisional-both");
    for (const char* name : {"candleReadoutFirst", "candleReadoutSecond"}) {
        auto* row = root->findChild<QQuickItem*>(name);
        ASSERT_TRUE(row && row->isVisible());
        EXPECT_FALSE(row->property("truncated").toBool()) << name << " at width " << row->width();
        EXPECT_LE(row->mapToScene({row->width(), 0}).x(), 480);
    }
    hover(gap + 50);
    EXPECT_EQ(readout().note(), "0/100 · Missing trades");
    EXPECT_FALSE(chart->paneRenderSource()->crosshairTime.shown);
    image("480-missing");
}

TEST_F(ChartTest, ReplacementSourceStartsAFreshRevisionAndCannotLeakAnOldTrade) {
    ASSERT_NO_FATAL_FAILURE(open(100, 22'037));
    const auto generation = projection()->generation;
    auto* old = source;
    // The adapter can move between sources using the same chart buffer.
    // Confirm the replacement before binding it. Keep the old producer
    // alive so it can send a late fill and an obsolete acknowledgement.
    auto replacement = std::make_unique<SyntheticSource>();
    replacement->confirmed();
    auto& adapter = Peer::adapter(*window);
    ASSERT_TRUE(adapter.select(replacement.get(), &old->candles, 100));
    ASSERT_FALSE(projection());
    auto* current = replacement.get();
    const auto last = firstId + 50'000;
    current->live(row(last, utc));
    ASSERT_TRUE(until([&] { return !current->requests.empty(); }));
    auto page = current->requests.front();
    page.rows.push_back(row(last, utc));
    current->answer(std::move(page));
    ASSERT_TRUE(until([&] { return projection() && projection()->stream == "live" && at(last); }));
    EXPECT_GT(projection()->generation, generation);
    old->live(row(firstId + 70'000, utc + 50));
    emit old->subscriptionAcknowledged("ETH-USD");
    settle();
    EXPECT_FALSE(at(firstId));
    EXPECT_FALSE(at(firstId + 70'000));
    ASSERT_TRUE(at(last));
    replacement.reset();
    EXPECT_FALSE(projection());
    EXPECT_FALSE(api().agentApiStateSnapshot().candlesReceivedAtMs);
    EXPECT_TRUE(header->equityStatus().contains("unavailable"));
    EXPECT_FALSE(view().flags().priceKnown);
}

TEST_F(ChartTest, MissingLiveOverlapAllowsOnlyTwoRetriesAndWithdrawsTheProvisionalChart) {
    source->confirmed();
    choose(10);
    source->live(row(firstId + 5000, utc));
    auto first = next();
    for (int i = 0; i < 2100; ++i) first.rows.push_back(row(firstId + i, utc - 5000 + i));
    source->answer(std::move(first));
    ASSERT_TRUE(until([&] { return projection() && projection()->loadingAfter && at(firstId); }));
    ASSERT_EQ(projection()->stream, "syncing");
    EXPECT_FALSE(at(firstId + 5000));
    EXPECT_TRUE(header->equityStatus().contains("Verifying"));
    for (int delay : {250, 1000}) {
        const auto revision = projection()->revision;
        steady += delay;
        LiveExecutionFeedTest::tick(Peer::feed(*window));
        ASSERT_GT(source->requests.size(), request);
        auto join = next();
        EXPECT_EQ(join.startMs, utc);
        EXPECT_EQ(join.endMs, utc + 1);
        source->answer(std::move(join));
        ASSERT_TRUE(until([&] { return !projection() || projection()->revision != revision; }));
        if (delay == 250) ASSERT_TRUE(projection() && projection()->loadingAfter);
    }
    EXPECT_FALSE(projection());
    EXPECT_TRUE(header->equityStatus().contains("unavailable"));
    EXPECT_FALSE(view().flags().priceKnown);
    EXPECT_FALSE(api().agentApiStateSnapshot().candlesReceivedAtMs);
    EXPECT_FALSE(api().chartAgentPort().snapshot().drawn);
    emit source->subscriptionAcknowledged(btc);
    source->live(row(firstId + 5001, utc + 1));
    settle(12);
    EXPECT_EQ(source->requests.size(), 3u);
    EXPECT_TRUE(bars().empty());
    choose(10);
    ASSERT_NO_FATAL_FAILURE(supply(firstId + 6000, 2100));
    EXPECT_TRUE(header->equityStatus().isEmpty());
}

TEST_F(ChartTest, QueuedOverlayIntentsCannotCrossTheLiveTickBoundary) {
    source->confirmed();
    settle();
    auto* paper = root->findChild<PaperTradeOverlayModel*>("paperTradeOverlayModel");
    auto* algo = root->findChild<AlgoOverlayRenderer*>("algoOverlayRenderer");
    ASSERT_TRUE(paper && algo);
    ASSERT_EQ(paper->symbol(), btc);
    ASSERT_EQ(algo->symbol(), btc);

    // The fake source fails on *any* command. A queued clock intent must
    // not execute after entering ticks, or a masked intent after leaving.
    emit paper->applyAttachedRiskRequested(false, 0, false, 0);
    choose(10);
    settle();
    EXPECT_TRUE(paper->symbol().isEmpty());
    EXPECT_TRUE(algo->symbol().isEmpty());
    EXPECT_FALSE(algo->isVisible());
    EXPECT_FALSE(Peer::paper(*window)->isEnabled());

    emit paper->applyAttachedRiskRequested(false, 0, false, 0);
    ASSERT_TRUE(header->submitTimeframe("1m").isEmpty());
    settle();
    EXPECT_EQ(paper->symbol(), btc);
    EXPECT_EQ(algo->symbol(), btc);
    EXPECT_TRUE(Peer::paper(*window)->isEnabled());
}

TEST_F(ChartTest, ClockProfileLimitsAndLayerPreferencesSurviveTicksAndLateActions) {
    source->confirmed();
    ASSERT_TRUE(header->submitTimeframe("15m").isEmpty());
    emit header->candleStyleSelected(2);
    emit header->profileSessionSelected("day");
    chart->layers()->setProfilesEnabled(true);
    settle();
    auto* overlay = root->findChild<CandlestickOverlayItem*>();
    ASSERT_TRUE(overlay);
    ASSERT_EQ(overlay->candleStyle(), 2);
    ASSERT_TRUE(chart->layers()->profilesEnabled());
    ASSERT_FALSE(header->submitTimeframe("100ms").isEmpty());
    const auto heatmap = chart->layers()->heatmapRequested();
    const auto footprint = chart->layers()->footprintRequested();
    const auto previous = Peer::settings(*window).settings();
    choose(100);
    settle();
    EXPECT_FALSE(chart->layers()->profilesEnabled());
    EXPECT_TRUE(chart->layers()->profilesRequested());
    EXPECT_EQ(overlay->candleStyle(), 0);
    EXPECT_EQ(chart->candles()->candleStyle(), 2);
    EXPECT_TRUE(header->unavailableTimeframes().contains("100"));
    EXPECT_FALSE(header->submitTimeframe("100ms").isEmpty());
    // A late menu callback cannot change a masked setting or select a clock
    // indirectly via the profile session's preferred interval.
    emit header->profileSessionSelected("week");
    emit header->profilesToggled(false);
    emit header->candleStyleSelected(0);
    emit header->heatmapExtendToggled(!previous.extendHeatmap);
    emit header->tickPresetRequested(10000);
    header->toggleLayer("heatmap", !heatmap);
    header->toggleLayer("footprint", !footprint);
    settle();
    EXPECT_EQ(header->liveInterval(), "100T");
    EXPECT_EQ(Peer::settings(*window).settings().profileSession, previous.profileSession);
    EXPECT_EQ(Peer::settings(*window).settings().candleStyle, previous.candleStyle);
    EXPECT_EQ(Peer::settings(*window).settings().extendHeatmap, previous.extendHeatmap);
    EXPECT_EQ(chart->layers()->heatmapRequested(), heatmap);
    EXPECT_EQ(chart->layers()->footprintRequested(), footprint);
    ASSERT_TRUE(header->submitTimeframe("15m").isEmpty());
    settle();
    EXPECT_EQ(overlay->candleStyle(), 2);
    EXPECT_TRUE(chart->layers()->profilesEnabled());
    EXPECT_EQ(chart->layers()->heatmapEnabled(), heatmap);
    EXPECT_EQ(chart->layers()->footprintEnabled(), footprint);
}

// Each case owns its INI paths, including the system-scope fallback. No
// preferences from an earlier case can choose the new chart's starting mode.
class TestSettings final : public testing::EmptyTestEventListener {
public:
    explicit TestSettings(QString path) : base_(std::move(path)) {}
    void OnTestStart(const testing::TestInfo&) override {
        const auto dir = QDir(base_).filePath(QString::number(++index_));
        for (auto scope : {QSettings::UserScope, QSettings::SystemScope})
            QSettings::setPath(QSettings::IniFormat, scope, dir);
        QSettings(QSettings::IniFormat, QSettings::UserScope, "Sentinel", "SentinelTerminal")
            .setValue("heatmap/main/timeZoneId", "UTC");
    }
private:
    QString base_;
    int index_ = 0;
};

TEST_F(ChartTest, FollowAdvancesThroughFortyNineThousandTenTradeSlotsWithoutHistoryGrowth) {
    ASSERT_NO_FATAL_FAILURE(open(10, 2100));
    const auto generation = projection()->generation;
    auto nextId = firstId + 2100;
    constexpr size_t batch = 8000;
    static_assert(batch < LiveExecutionFeed::MaxBatch);
    for (int round = 0; round < 61; ++round) {
        for (size_t i = 0; i < batch; ++i) {
            source->live(row(nextId++, utc + 1 + round));
        }
        ASSERT_TRUE(until([&] { return at(nextId - 1).has_value(); })) << "round " << round;
        ASSERT_TRUE(projection() && projection()->generation == generation);
        EXPECT_EQ(view().session().candleEndMs, int64_t(nextId * unit));
        if (round % 10 == 0) {
            settle(1);
            EXPECT_LE(bars().size(), sentinel::marketdata::ExecutionRunStore::MaxRecords / 10);
        }
    }
    settle();
    const auto retained = bars();
    ASSERT_FALSE(retained.empty());
    EXPECT_EQ((nextId - firstId) / 10, 49'010u);
    EXPECT_LE(retained.size(), 25'000u);
    EXPECT_EQ(retained.back().timeEndMs, int64_t(nextId * unit));
    EXPECT_FALSE(at(firstId));
    EXPECT_EQ(source->candles.tickIssue(step(), int64_t(firstId * unit)), CandleSeriesBuffer::TickIssue::Unavailable);
    EXPECT_TRUE(view().snapshot().followLive);
    EXPECT_GT(camera().drawnEndMs, double(nextId * unit));
    EXPECT_LT(camera().drawnStartMs, double((nextId - 2000) * unit));
    EXPECT_TRUE(header->equityStatus().isEmpty()) << header->equityStatus().toStdString();
    EXPECT_EQ(source->requests.size(), 1u);
    EXPECT_EQ(source->subscriptions, QStringList{btc});
    EXPECT_GT(ink(image("10T-after-49010-slots"), 0, chart->width()), 50);
}

TEST_F(ChartTest, TimeoutAndExplicitDiscontinuityEachNeedARealNewSelection) {
    source->confirmed();
    choose(10);
    auto lost = next();
    steady += LiveExecutionFeed::TimeoutMs;
    LiveExecutionFeedTest::tick(Peer::feed(*window));
    ASSERT_TRUE(until([&] { return header->equityStatus().contains("unavailable"); }));
    EXPECT_TRUE(bars().empty());
    EXPECT_FALSE(api().chartAgentPort().snapshot().drawn);
    choose(10);
    lost.rows.push_back(row(firstId, utc));
    source->answer(std::move(lost));
    ASSERT_NO_FATAL_FAILURE(supply(firstId + 3000, 2100));
    ASSERT_FALSE(at(firstId));
    const auto generation = projection()->generation;
    auto* feed = &Peer::feed(*window);
    source->live(row(firstId + 5100, utc + 1));
    feed->sequenceDiscontinuity();
    settle();
    EXPECT_FALSE(projection());
    EXPECT_FALSE(api().agentApiStateSnapshot().candlesReceivedAtMs);
    EXPECT_FALSE(view().flags().priceKnown);
    EXPECT_TRUE(header->equityStatus().contains("unavailable"));
    EXPECT_EQ(source->requests.size(), 2u);
    choose(100);
    ASSERT_NO_FATAL_FAILURE(supply(firstId + 6000, 21000));
    EXPECT_EQ(&Peer::feed(*window), feed);
    EXPECT_GT(projection()->generation, generation);
    EXPECT_FALSE(at(firstId + 5100));
    EXPECT_EQ(source->subscriptions, QStringList{btc});
}
} // namespace
int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", qEnvironmentVariableIntValue("SENTINEL_LIVE_TICK_COCOA") == 1 ? "cocoa" : "offscreen");
    qunsetenv("SENTINEL_GUI_API_PORT");
    QApplication app(argc, argv);
    QTemporaryDir settings;
    if (!settings.isValid()) return 2;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settings.path());
    lab::selectQuickSceneGraph(); // before any QQuickWindow
    ClientConfig client;
    client.gui.apiPort = 0;
    client.server.host = "127.0.0.1";
    client.server.port = "1"; // injected source never connects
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
    testing::UnitTest::GetInstance()->listeners().Append(new TestSettings(settings.path()));
    std::cout << "[sentinel] " << lab::describeRhi().toStdString() << std::endl;
    return RUN_ALL_TESTS();
}

#include "test_live_execution_chart.moc"
