// The live 1 BTC chart. Synthetic GUI-thread input only: one invented trade table
// answers every history request the real worker makes, and the real feed, adapters,
// window and Qt Quick renderer are exercised together. No connection, no recording.
// SENTINEL_LIVE_VOLUME_SHOTS=<directory> saves synthetic readbacks only.
// SENTINEL_LIVE_VOLUME_COCOA=1 opts into a visible native menu/focus test on macOS.
#include "ConfigLoader.hpp"
#include "MainWindowGpu.h"
#include "UnifiedGridRenderer.h"
#include "chart/core/ExecutionAxis.hpp"
#include "chart/core/LiveVolumeMap.hpp"
#include "chart/core/LiveVolumePolicy.hpp"
#include "config/GuiConfigStore.hpp"
#include "datasources/CandleSeriesBuffer.hpp"
#include "datasources/LiveExecutionFeed.hpp"
#include "lab/OffscreenQuick.hpp"
#include "mainwindow/AgentApiCodec.hpp"
#include "mainwindow/LiveTickChart.hpp"
#include "models/ChartInstrument.hpp"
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
#include "widgets/PaperTradingDock.hpp"
#include <QAction>
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QHoverEvent>
#include <QJsonArray>
#include <QMenu>
#include <QQuickView>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QtQml/qqml.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <gtest/gtest.h>
#include <iostream>
#include <set>

struct LiveExecutionFeedTest {
    static void tick(LiveExecutionFeed& feed) { feed.onClock(); }
    static void hour(LiveExecutionFeed& feed) { feed.onHour(); }
};

struct MainWindowSymbolLifecyclePeer {
    static auto make(std::unique_ptr<IGridDataSource> source, LiveExecutionFeed::Clock clock) {
        return std::unique_ptr<MainWindowGPU>(new MainWindowGPU(nullptr, 4800, {}, std::move(source), std::move(clock)));
    }
    static auto& api(MainWindowGPU& w) { return *w.m_agentApi; }
    static auto& settings(MainWindowGPU& w) { return *w.m_heatmapSettings; }
    static auto& adapter(MainWindowGPU& w) { return *w.m_liveTicks; }
    static auto& feed(MainWindowGPU& w) { return *adapter(w).feed_; }
    static bool hasFeed(MainWindowGPU& w) { return w.m_liveTicks && adapter(w).feed_; }
    static auto& groups(MainWindowGPU& w) { return adapter(w).groups_; }
    static auto pin(MainWindowGPU& w) { return adapter(w).status_.detached; }
    static auto generation(MainWindowGPU& w) { return adapter(w).generation_; }
    static auto status(MainWindowGPU& w) { return adapter(w).status_; }
    static auto& leases(MainWindowGPU& w) { return *w.m_symbolSwitch; }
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
using Map = chart::LiveVolumeMap;
using Group = Map::Group;
using Kind = Map::Entry::Kind;
using Closed = sentinel::marketdata::VolumeGroupState;
using Clock = std::chrono::steady_clock;
using Range = LiveExecutionFeed::IdRange;
constexpr int64_t hourMs = 3'600'000, sat = 100'000'000, unit = Map::unit;
constexpr int64_t midnight = 1'577'923'200'000; // 2020-01-02T00:00:00Z
const QSize wide{1920, 960};
const QString& key = instrument::liveBtcVolume;
const QString& tickKey = instrument::liveBtc;
const QString& btc = instrument::btc;

int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
bool until(auto predicate, int ms = 20'000) {
    QElapsedTimer timeout;
    timeout.start();
    while (!predicate()) {
        if (timeout.elapsed() >= ms) return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::yieldCurrentThread();
    }
    return true;
}

// One invented execution. Sizes are whole satoshis and prices whole cents.
struct Fill {
    uint64_t id;
    int64_t ms, satoshis, cents;
};
int64_t wave(uint64_t id) {
    const double t = double(id % 100'000);
    return 7'000'000 + std::llround(7200 * std::sin(t * 0.0085) + 2800 * std::sin(t * 0.023) + 1140 * std::sin(t * 0.141));
}
Fill fill(uint64_t id, int64_t ms, int64_t satoshis = sat) { return {id, ms, satoshis, wave(id)}; }
Row wire(const Fill& f) {
    return {std::to_string(f.id), f.ms, double(f.cents) / 100, double(f.satoshis) / 100'000'000,
            f.id % 2 ? AggressorSide::Sell : AggressorSide::Buy, 1};
}
Trade trade(const Fill& f) {
    const auto r = wire(f);
    return {std::chrono::system_clock::time_point{std::chrono::milliseconds(r.exchangeMs)},
            "BTC-USD", r.id, r.side, r.price, r.size};
}

// The independent reference: whole fills in id order, closed at or above 1 BTC.
struct Expected {
    uint64_t firstId, lastId;
    int64_t satoshis, firstMs, lastMs, open, high, low, close;
    uint32_t fills;
};
std::vector<Expected> reduce(const std::vector<Fill>& hour) {
    std::vector<Expected> out;
    bool open = false;
    for (const auto& f : hour) {
        if (!open) out.push_back({f.id, f.id, 0, f.ms, f.ms, f.cents, f.cents, f.cents, f.cents, 0});
        auto& g = out.back();
        g.lastId = f.id;
        g.lastMs = f.ms;
        g.close = f.cents;
        g.high = std::max(g.high, f.cents);
        g.low = std::min(g.low, f.cents);
        g.satoshis += f.satoshis;
        ++g.fills;
        open = g.satoshis < sat;
    }
    return out;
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
    struct Asked {
        quint64 id;
        int64_t start, end;
    };
    std::map<uint64_t, Fill> table; // what history can deliver, complete or not
    std::vector<Asked> asked, held;
    std::vector<Demand> history, flow;
    QStringList subscriptions, releases;
    std::set<quint64> requestIds;
    bool answering = true;
    int inFlight = 0, mostInFlight = 0;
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
    // The one wire slot: never a second request while one is unanswered.
    void requestTradeHistory(const QString& product, int64_t start, int64_t end, quint64 id) override {
        EXPECT_EQ(QThread::currentThread(), thread());
        EXPECT_TRUE(connectionState().value_or(false));
        EXPECT_EQ(product, btc);
        EXPECT_TRUE(requestIds.insert(id).second);
        EXPECT_GT(end, start);
        EXPECT_LE(end - start, hourMs);
        mostInFlight = std::max(mostInFlight, ++inFlight);
        asked.push_back({id, start, end});
        if (answering) answer(asked.back());
        else held.push_back(asked.back());
    }
    // Exactly the table's rows inside the window that was asked for.
    void answer(Asked request) {
        Page page;
        page.req = request.id;
        page.symbol = "BTC-USD";
        page.status = "complete";
        page.startMs = page.coveredFromMs = request.start;
        page.endMs = page.coveredToMs = request.end;
        std::vector<Fill> rows;
        for (const auto& [id, f] : table)
            if (f.ms >= request.start && f.ms < request.end) rows.push_back(f);
        if (rows.size() > 100'000) {
            page.status = "refused";
            page.reason = "trade history exceeds 100000 trades";
            page.coveredToMs = request.start;
        } else {
            std::stable_sort(rows.begin(), rows.end(), [](const Fill& a, const Fill& b) { return a.ms < b.ms; });
            for (const auto& f : rows) page.rows.push_back(wire(f));
        }
        QMetaObject::invokeMethod(this, [this, reply = std::make_shared<const Page>(std::move(page))] {
            --inFlight;
            emit tradeHistoryReceived(reply);
        }, Qt::QueuedConnection);
    }
    void release() {
        answering = true;
        for (const auto& request : std::exchange(held, {})) answer(request);
    }
    void put(const std::vector<Fill>& fills) {
        for (const auto& f : fills) table.insert_or_assign(f.id, f);
    }
    void live(const Fill& f) {
        table.try_emplace(f.id, f);
        emit tradeReceived(trade(f));
    }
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
    int64_t utc = midnight + 30 * 60'000, steady = 0;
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
        window = Peer::make(std::move(fixture), {[this] { return utc; }, [this] { return steady; }});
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
        if (source) {
            EXPECT_LE(source->mostInFlight, 1) << "a second history request shared the wire";
            // Only the real product is ever asked for, however often it is reconfirmed.
            for (const auto& product : source->subscriptions + source->releases) EXPECT_FALSE(product.startsWith("TICK:"));
        }
        if (root && home) root->setParentItem(home);
        window.reset();
    }

    // The worker paces repairs and bridges on the monotonic clock. Waiting here
    // lets that injected clock run, 50 ms a turn, and wakes the request timer.
    bool until(auto predicate, int ms = 20'000) {
        QElapsedTimer timeout;
        timeout.start();
        while (!predicate()) {
            if (timeout.elapsed() >= ms) return false;
            turn();
        }
        return true;
    }
    void turn() {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        if (!paced || !Peer::hasFeed(*window)) return;
        steady += 50;
        LiveExecutionFeedTest::tick(Peer::feed(*window));
    }
    bool paced = true;
    AgentApiFacade& api() { return Peer::api(*window); }
    chart::ChartViewController& view() const { return chart->view()->controller(); }
    int64_t step() const { return view().session().timeframeMs; }
    auto camera() const { return chart->currentFrameContext().raster; }
    auto& readout() const { return chart->view()->readout(); }
    const Map* map() const { return source->candles.volumeMap(); }
    const auto* projection() const { return source->candles.volumeWindow(); }
    QString status() const { return header->equityStatus(); }
    std::vector<Bar> bars() const {
        std::vector<Bar> out;
        source->candles.getVisibleSlice(key, unit, 0, INT64_MAX, out);
        return out;
    }
    std::vector<uint64_t> shownIds() const {
        std::vector<uint64_t> out;
        if (map()) map()->each(map()->firstSlot(), map()->endSlot(), [&](int64_t, const Group& g) { out.push_back(g.firstId); });
        return out;
    }
    bool shows(uint64_t id) const { return map() && map()->slotOf(id); }
    int64_t slot(uint64_t id) const { return map()->slotOf(id).value_or(-1); }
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
        const QString dir = qEnvironmentVariable("SENTINEL_LIVE_VOLUME_SHOTS");
        if (!name.isEmpty() && !dir.isEmpty()) {
            const auto width = qRound(root->width() * frame.width() / scene.window()->width());
            EXPECT_TRUE(QDir().mkpath(dir) && frame.copy(0, 0, width, frame.height())
                .save(QDir(dir).filePath("synthetic-1BTC-" + name + ".png")));
        }
    }
    // Logical x of a point `fraction` across a slot on the drawn camera.
    double xAt(int64_t slot, double fraction = .5) const {
        return camera().xDev((double(slot) + fraction) * unit) / camera().dpr;
    }
    double x(uint64_t id, double fraction = .5) const { return xAt(slot(id), fraction); }
    void hoverPx(double px) {
        QHoverEvent event(QEvent::HoverMove, QPointF(px, chart->height() * .55),
                          chart->mapToScene({px, chart->height() * .55}), QPointF(px - 1, 0));
        QCoreApplication::sendEvent(chart, &event);
        settle();
    }
    void hover(uint64_t id, double fraction = .5) { hoverPx(x(id, fraction)); }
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
    void choose(const QString& entry = "1 BTC") {
        ASSERT_TRUE(header->submitTimeframe(entry).isEmpty()) << entry.toStdString();
        ASSERT_EQ(header->liveInterval(), "1 BTC");
        ASSERT_EQ(Peer::series(*window), key);
        ASSERT_EQ(view().session().symbol, key);
        ASSERT_EQ(step(), unit);
    }
    void chooseTicks(int n) {
        const auto label = QString::number(n) + "T";
        ASSERT_TRUE(header->submitTimeframe(label).isEmpty()) << label.toStdString();
        ASSERT_EQ(header->liveInterval(), label);
        ASSERT_EQ(Peer::series(*window), tickKey);
        ASSERT_EQ(step(), n * instrument::unitsPerTradeId);
    }
    // Every request the worker makes is answered from the table. The newest
    // row also arrives live, which is the overlap that joins the stream.
    void join(uint64_t newest) {
        source->live(source->table.at(newest));
        ASSERT_TRUE(until([&] { return projection() && projection()->stream == "live" && shows(newest); }))
            << status().toStdString() << " requests " << source->asked.size();
    }
    void open(const std::vector<Fill>& fills) {
        source->put(fills);
        source->confirmed();
        choose();
        ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
        ASSERT_TRUE(quiet());
        settle();
    }
    // No request is unanswered and none follows within 1.5 s of the worker's clock.
    bool quiet() {
        return until([&] {
            if (source->inFlight) return false;
            const auto before = source->asked.size();
            for (int i = 0; i < 30; ++i) turn();
            return !source->inFlight && source->asked.size() == before;
        });
    }
    void detach(int64_t firstSlot, double span) {
        view().livePlacement().enableAutoScroll(false);
        const auto v = view().snapshot();
        view().viewPtr()->setViewport(firstSlot * unit, firstSlot * unit + std::llround(span * unit), v.low, v.high);
        settle();
    }
    // The real "L" control at the chart corner, clicked where it is drawn.
    void clickFollow() {
        auto* button = root->findChild<QQuickItem*>("followLiveButton");
        ASSERT_TRUE(button && button->isVisible() && button->isEnabled());
        const QPointF at = button->mapToScene(button->boundingRect().center());
        for (const auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
            const bool down = type == QEvent::MouseButtonPress;
            QMouseEvent event(type, at, at, at, Qt::LeftButton, down ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(scene.window(), &event);
        }
    }
    quint64 frames() { return api().chartAgentPort().rendered().second; } // frames drawn so far
    // The view shows real group slots, with ink, and hover reads a candle.
    void expectShown(uint64_t id, const QString& name) {
        ASSERT_TRUE(map() && shows(id));
        EXPECT_LT(camera().drawnStartMs, double(*map()->pricedEnd() * unit)) << "drawn from " << camera().drawnStartMs;
        EXPECT_GT(camera().drawnEndMs, double(map()->firstSlot() * unit)) << "drawn to " << camera().drawnEndMs;
        hoverPx(-50);
        EXPECT_GT(ink(image(name), 0, chart->width()), 0);
        hover(id);
        EXPECT_TRUE(readout().hasBar());
        EXPECT_FALSE(readout().detail().isEmpty());
    }
    void selectMenu(const QVariant& value) {
        auto* anchor = header->control("headerTimeframeMenu");
        ASSERT_NE(anchor, nullptr);
        header->openMenu("timeframes", anchor);
        auto* menu = header->controlsMenu()->findChild<QMenu*>("controlsTimeframes");
        ASSERT_TRUE(menu && until([&] { return menu->isVisible(); }));
        auto* selected = static_cast<QAction*>(nullptr);
        for (auto* action : menu->actions())
            if (action->data().metaType() == value.metaType() && action->data() == value) selected = action;
        ASSERT_TRUE(selected && selected->isEnabled());
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(selected).center());
        ASSERT_TRUE(until([&] { return !menu->isVisible(); }));
        settle();
    }
    void compare(const std::vector<Expected>& expected, size_t from = 0) {
        const auto drawn = bars();
        ASSERT_EQ(drawn.size(), expected.size() - from);
        for (size_t i = from; i < expected.size(); ++i) {
            const auto& e = expected[i];
            const auto* g = map()->find(e.firstId);
            ASSERT_TRUE(g) << e.firstId;
            EXPECT_EQ(g->lastId, e.lastId);
            EXPECT_EQ(g->fills, e.fills);
            EXPECT_EQ(g->satoshis, e.satoshis);
            EXPECT_EQ(g->firstMs, e.firstMs);
            EXPECT_EQ(g->lastMs, e.lastMs);
            EXPECT_EQ(g->open, e.open);
            EXPECT_EQ(g->high, e.high);
            EXPECT_EQ(g->low, e.low);
            EXPECT_EQ(g->close, e.close);
            const auto& bar = drawn[i - from];
            EXPECT_EQ(bar.timeEndMs - bar.timeStartMs, unit); // equal widths, whatever the amount
            EXPECT_DOUBLE_EQ(bar.open, double(e.open) / 100);
            EXPECT_DOUBLE_EQ(bar.close, double(e.close) / 100);
            EXPECT_EQ(bar.exchangeMs, e.firstMs);
        }
    }
};

// A quiet session: a guard in the earlier hour, then `groups` closed bars of
// four 0.25 BTC fills each and an open remainder of one fill.
std::vector<Fill> session(int64_t hour, int groups, uint64_t firstId = 1000) {
    std::vector<Fill> out{fill(firstId - 1, hour - 8, sat / 4)};
    for (int i = 0; i < groups * 4 + 1; ++i) out.push_back(fill(firstId + i, hour + 1000 + i * 37, sat / 4));
    return out;
}
std::vector<Fill> without(std::vector<Fill> fills, size_t count = 1) {
    fills.erase(fills.begin(), fills.begin() + std::ptrdiff_t(count));
    return fills;
}

TEST_F(ChartTest, OneBtcFollowsTheElevenChoicesInTheMenuRowKeyboardAndNarrowHeader) {
    ASSERT_EQ(header->timeframes().size(), 8);
    EXPECT_FALSE(header->submitTimeframe("1 BTC").isEmpty()); // no confirmed lease
    header->selectLiveInterval("1 BTC");
    EXPECT_EQ(Peer::series(*window), btc);
    emit source->connectionStatusChanged(true);
    emit source->subscriptionAcknowledged("ETH-USD");
    EXPECT_EQ(header->timeframes().size(), 8);
    emit source->subscriptionAcknowledged(btc);
    settle();
    // The eight ordinary choices, the three tick sizes, then the one quantity.
    const QVariantList all = header->timeframes();
    ASSERT_EQ(all.size(), 12);
    const qint64 clocks[] = {100, 1000, 60000, 300000, 900000, 3600000, 14400000, 86400000};
    for (int i = 0; i < 8; ++i) EXPECT_EQ(all[i].toLongLong(), clocks[i]) << i;
    EXPECT_EQ(all[8].toString(), "10T");
    EXPECT_EQ(all[9].toString(), "100T");
    EXPECT_EQ(all[10].toString(), "1000T");
    EXPECT_EQ(all[11].toString(), "1 BTC");
    auto* menu = header->controlsMenu()->findChild<QMenu*>("controlsTimeframes");
    ASSERT_TRUE(menu);
    QStringList labels, names;
    for (auto* action : menu->actions()) {
        labels << action->text();
        names << action->objectName();
    }
    EXPECT_EQ(labels, (QStringList{"100ms", "1s", "1m", "5m", "15m", "1h", "4h", "1D", "10T", "100T", "1000T", "1 BTC"}));
    EXPECT_EQ(names.mid(8), (QStringList{"controlsLiveTicks", "controlsLiveTicks", "controlsLiveTicks", "controlsLiveVolume"}));
    EXPECT_TRUE(header->strip()->property("showTfAll").toBool());
    auto* rowButton = header->control("headerTimeframe1 BTC");
    ASSERT_NE(rowButton, nullptr);
    EXPECT_EQ(rowButton->property("text").toString(), "1 BTC");
    EXPECT_FALSE(rowButton->property("checked").toBool());

    ASSERT_TRUE(header->submitTimeframe("5m").isEmpty());
    auto& store = Peer::settings(*window).store();
    const auto prior = store.loadTimeframe("main");
    ASSERT_EQ(prior, 300'000);
    // A bare 1 is one minute, and no duration or count selects the quantity.
    ASSERT_TRUE(header->submitTimeframe("1").isEmpty());
    EXPECT_EQ(Peer::series(*window), btc);
    EXPECT_EQ(view().session().timeframeMs, 60'000);
    ASSERT_TRUE(header->submitTimeframe("5m").isEmpty());
    for (const auto* wrong : {"1T", "1 BT", "2 BTC", "1 BTC-USD", "BTC", "100000000", "1000"}) {
        header->submitTimeframe(wrong);
        EXPECT_EQ(Peer::series(*window), btc) << wrong;
        EXPECT_TRUE(header->liveInterval().isEmpty()) << wrong;
    }
    header->selectTimeframe(1000);
    Peer::numeric(*window, instrument::unitsPerVolumeSlot);
    EXPECT_EQ(Peer::series(*window), btc);
    ASSERT_TRUE(header->submitTimeframe("5m").isEmpty());
    const auto history = source->history.size();

    ASSERT_NO_FATAL_FAILURE(selectMenu(QString("1 BTC")));
    EXPECT_EQ(header->liveInterval(), "1 BTC");
    EXPECT_EQ(header->symbol(), btc);
    EXPECT_EQ(Peer::series(*window), key);
    EXPECT_EQ(root->property("symbol").toString(), key);
    EXPECT_TRUE(root->property("liveTicks").toBool()); // the QML guards of a local live series apply
    EXPECT_TRUE(root->property("candlesOnly").toBool());
    EXPECT_EQ(header->strip()->property("venue").toString(), "");
    EXPECT_EQ(step(), unit);
    EXPECT_TRUE(header->control("headerTimeframe1 BTC")->property("checked").toBool());
    EXPECT_EQ(store.loadTimeframe("main"), prior); // never a persisted interval
    EXPECT_EQ(source->history.back(), (SyntheticSource::Demand{{}, 0}));
    EXPECT_TRUE(header->equity());
    EXPECT_FALSE(Peer::paper(*window)->isEnabled());
    EXPECT_FALSE(chart->layers()->heatmapEnabled());
    EXPECT_FALSE(chart->layers()->footprintEnabled());
    EXPECT_FALSE(view().flags().priceKnown);
    EXPECT_FALSE(root->property("priced").toBool());
    EXPECT_FALSE(status().isEmpty()); // an empty chart says why
    // The heatmap's price tick is a different control and stays untouched.
    const auto before = Peer::settings(*window).settings();
    emit header->tickPresetRequested(10000);
    Peer::numeric(*window, 60'000);
    EXPECT_EQ(step(), unit);
    EXPECT_EQ(Peer::settings(*window).settings().candleStyle, before.candleStyle);

    // Keyboard spellings of the same choice, from another live selection.
    ASSERT_NO_FATAL_FAILURE(chooseTicks(100));
    ASSERT_NO_FATAL_FAILURE(choose("1btc"));
    ASSERT_NO_FATAL_FAILURE(chooseTicks(10));
    ASSERT_NO_FATAL_FAILURE(choose(" 1  btc "));

    root->setWidth(480);
    settle();
    auto* compact = header->control("headerTimeframeMenu");
    ASSERT_NE(compact, nullptr);
    EXPECT_EQ(compact->property("text").toString(), "1 BTC");
    EXPECT_EQ(compact->property("accessibleName").toString(), "Chart timeframe");
    EXPECT_GE(compact->mapToScene({0, 0}).x(), 0);
    EXPECT_LT(compact->mapToScene({compact->width(), 0}).x(), 480);
    image("480-header");
    root->setWidth(wide.width());
    settle();
    image("wide-header");
    EXPECT_GE(source->history.size(), history);
    EXPECT_EQ(source->subscriptions, QStringList{btc});
    EXPECT_TRUE(source->releases.empty());
}

TEST_F(ChartTest, ReturnsToTheOriginalClockThroughTicksAndOneBtcOnOneLeaseAndOneFeed) {
    const auto fills = session(midnight, 12);
    source->put(fills);
    source->confirmed();
    ASSERT_TRUE(header->submitTimeframe("5m").isEmpty());
    auto& store = Peer::settings(*window).store();
    ASSERT_EQ(store.loadTimeframe("main"), 300'000);
    view().livePlacement().setLiveBookTop(61'000, 61'001);
    view().livePlacement().onTrade("BTC-USD", 61'002, utc);
    settle();
    const auto clock = view().snapshot();
    ASSERT_TRUE(clock.timeWindowValid);
    const auto settings = Peer::settings(*window).settings();
    auto* paper = root->findChild<PaperTradeOverlayModel*>("paperTradeOverlayModel");
    ASSERT_TRUE(paper);
    ASSERT_EQ(paper->symbol(), btc);

    // 5m -> 10T -> 1 BTC -> 1000T -> 1 BTC -> 5m
    ASSERT_NO_FATAL_FAILURE(chooseTicks(10));
    auto* feed = &Peer::feed(*window);
    const auto first = Peer::generation(*window);
    ASSERT_NO_FATAL_FAILURE(choose());
    EXPECT_EQ(&Peer::feed(*window), feed); // a retune of the one feed
    EXPECT_GT(Peer::generation(*window), first);
    EXPECT_FALSE(source->candles.tickWindow(10 * instrument::unitsPerTradeId));
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
    ASSERT_EQ(bars().size(), 13u);
    emit paper->applyAttachedRiskRequested(false, 0, false, 0); // a queued order intent must not run here
    ASSERT_NO_FATAL_FAILURE(chooseTicks(1000));
    EXPECT_FALSE(map()); // the 1 BTC series is retired, not left behind
    EXPECT_TRUE(bars().empty());
    ASSERT_NO_FATAL_FAILURE(choose());
    EXPECT_EQ(&Peer::feed(*window), feed);
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
    ASSERT_TRUE(quiet());
    settle();
    EXPECT_EQ(bars().size(), 13u);
    EXPECT_TRUE(paper->symbol().isEmpty());
    EXPECT_FALSE(Peer::paper(*window)->isEnabled());
    EXPECT_EQ(Peer::settings(*window).activeSymbol(), "BTC-USD");
    // The local key reaches no subscription, order, book or preference path.
    EXPECT_FALSE(Peer::select(*window, key));
    EXPECT_FALSE(Peer::select(*window, tickKey));
    EXPECT_TRUE(instrument::liveVolume(key) && !instrument::liveTicks(key) && instrument::liveSeries(key));
    EXPECT_TRUE(instrument::liveVolume(std::string_view("TICK:VOLUME:BTC-USD")));
    EXPECT_FALSE(instrument::liveVolume(std::string_view("TICK:LIVE:BTC-USD")));
    EXPECT_FALSE(instrument::liveVolume(std::string_view("TICK:VOLUME:ETH-USD")));
    EXPECT_FALSE(instrument::liveSeries(std::string_view("TICK:BTC-USD")));
    EXPECT_TRUE(instrument::candlesOnly(std::string_view("TICK:VOLUME:BTC-USD")));
    EXPECT_EQ(instrument::marketSymbol(key), btc);
    EXPECT_EQ(instrument::providerSymbol(key), btc);
    AgentApi::ControlBody body;
    body.dockFocus = "orderBook";
    EXPECT_EQ(api().agentApiApplyControl("docks", body).status, 422);
    EXPECT_TRUE(api().agentApiBookSnapshot(2).bids.empty());
    EXPECT_TRUE(api().agentApiHeatmapSnapshot()["tickUnits"].isNull());
    EXPECT_DOUBLE_EQ(view().linePrice(), double(fills.back().cents) / 100);
    EXPECT_EQ(store.loadTimeframe("main"), 300'000);

    ASSERT_TRUE(header->submitTimeframe("5m").isEmpty());
    settle();
    EXPECT_EQ(Peer::series(*window), btc);
    EXPECT_EQ(step(), 300'000);
    EXPECT_TRUE(header->liveInterval().isEmpty());
    const auto back = view().snapshot();
    EXPECT_EQ(back.end - back.start, clock.end - clock.start); // the clock camera, not a tick or slot span
    EXPECT_EQ(back.followLive, clock.followLive);
    EXPECT_EQ(back.autoScale, clock.autoScale);
    EXPECT_FALSE(map());
    EXPECT_EQ(paper->symbol(), btc);
    EXPECT_TRUE(Peer::paper(*window)->isEnabled());
    EXPECT_FALSE(header->equity());
    EXPECT_EQ(Peer::settings(*window).settings().candleStyle, settings.candleStyle);
    EXPECT_EQ(source->history.back().product, btc);
    EXPECT_EQ(source->history.back().step, 300'000);

    // 100T, back in, and out to a different ordinary interval.
    ASSERT_NO_FATAL_FAILURE(chooseTicks(100));
    ASSERT_NO_FATAL_FAILURE(choose());
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
    ASSERT_TRUE(header->submitTimeframe("15m").isEmpty());
    settle();
    EXPECT_EQ(Peer::series(*window), btc);
    EXPECT_EQ(step(), 900'000);
    EXPECT_EQ(store.loadTimeframe("main"), 900'000);
    EXPECT_EQ(source->subscriptions, QStringList{btc});
    EXPECT_TRUE(source->releases.empty());

    // Leaving for another supported symbol releases BTC-USD once and the view with it.
    ASSERT_NO_FATAL_FAILURE(choose());
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
    ASSERT_TRUE(Peer::select(*window, "ETH-USD"));
    emit source->subscriptionAcknowledged("ETH-USD");
    settle();
    EXPECT_EQ(Peer::series(*window), "ETH-USD");
    EXPECT_FALSE(map());
    EXPECT_EQ(header->timeframes().size(), 8);
    EXPECT_TRUE(header->liveInterval().isEmpty());
    EXPECT_TRUE(status().isEmpty());
    EXPECT_EQ(step(), 900'000);
    EXPECT_EQ(source->releases.count(btc), 1);
    source->live(fill(fills.back().id + 1, utc)); // a late BTC trade finds no chart
    settle();
    EXPECT_FALSE(map());
}

TEST_F(ChartTest, OrdinaryCandlesOfEqualWidthTellTheRealAmountCountAndTimesOnHover) {
    const int64_t h = midnight;
    std::vector<Fill> fills{
        fill(100, h - 8, sat / 2),            // guard, in the earlier hour
        fill(101, h + 60'000, 240'000'000),   // one whole 2.4 BTC fill
        fill(102, h + 61'900, 50'000'000),    // 1.00000001 in three fills,
        fill(103, h + 61'500, 49'999'999),    // stamped backwards in time
        fill(104, h + 61'200, 2),
        fill(105, h + 62'000, 25'000'000), fill(106, h + 62'010, 25'000'000),
        fill(107, h + 62'020, 25'000'000), fill(108, h + 62'030, 25'000'000), // exactly 1 BTC
        fill(109, h + 63'000, 99'999'999),    // the open remainder
    };
    ASSERT_NO_FATAL_FAILURE(open(fills));
    const auto expected = reduce(without(fills));
    ASSERT_EQ(expected.size(), 4u);
    ASSERT_NO_FATAL_FAILURE(compare(expected));
    EXPECT_EQ(map()->separators(), 0u);
    EXPECT_TRUE(status().isEmpty()) << status().toStdString(); // a forming group needs no warning
    EXPECT_TRUE(root->property("priced").toBool());
    EXPECT_TRUE(view().snapshot().followLive);
    EXPECT_EQ(view().session().candleEndMs, *map()->pricedEnd() * unit);
    EXPECT_GT(camera().drawnEndMs, double(view().session().candleEndMs)); // follow padding
    // Equal widths: 2.4 BTC takes one slot, like 1 BTC and the open remainder.
    const double pitch = x(102) - x(101);
    EXPECT_GT(pitch, 1);
    EXPECT_NEAR(x(105) - x(102), pitch, 1e-6);
    EXPECT_NEAR(x(109) - x(105), pitch, 1e-6);

    hover(101);
    EXPECT_EQ(readout().title(), "BTC-USD · 1 BTC");
    EXPECT_TRUE(readout().hasBar());
    EXPECT_EQ(readout().volume(), "Vol 2.40 BTC");
    EXPECT_EQ(readout().note(), "1 trade · Complete");
    EXPECT_EQ(readout().detail(), "00:01:00.000 → 00:01:00.000 UTC");
    hover(103);
    EXPECT_EQ(readout().volume(), "Vol 1.00000001 BTC");
    // First and last in id order: the last execution carries the earlier stamp.
    EXPECT_EQ(readout().note(), "3 trades · Complete");
    EXPECT_EQ(readout().detail(), "00:01:01.900 → 00:01:01.200 UTC");
    hover(106);
    EXPECT_EQ(readout().volume(), "Vol 1.00 BTC");
    EXPECT_EQ(readout().note(), "4 trades · Complete");
    EXPECT_EQ(readout().detail(), "00:01:02.000 → 00:01:02.030 UTC");
    hover(109);
    EXPECT_EQ(readout().volume(), "Vol 0.99999999 BTC");
    EXPECT_EQ(readout().note(), "1 trade · Forming");
    EXPECT_EQ(readout().detail(), "00:01:03.000 → 00:01:03.000 UTC");
    EXPECT_TRUE(readout().line().contains("0.99999999 BTC"));
    EXPECT_TRUE(readout().line().endsWith("1 trade · Forming · 00:01:03.000 → 00:01:03.000 UTC"));
    // Beyond the newest group there is no candle yet and nothing is carried forward.
    hoverPx(xAt(map()->endSlot() + 2));
    EXPECT_FALSE(readout().hasBar());
    EXPECT_EQ(readout().note(), "") << "time to come needs no message";
    EXPECT_EQ(readout().line(), readout().title());
    EXPECT_EQ(readout().volume(), "");
    EXPECT_EQ(readout().detail(), "");
    hoverPx(-50);
    const auto shot = image("ordinary");
    for (const uint64_t id : {101u, 102u, 105u, 109u}) EXPECT_GT(ink(shot, x(id, .1), x(id, .9)), 0) << id;
    EXPECT_EQ(ink(shot, xAt(map()->endSlot(), .1), chart->width()), 0);
    // The crossing fill grows the open group in place and closes it at the whole sum.
    const auto cost = Peer::groups(*window).totalWork();
    source->live(fill(110, h + 64'000, 30'000'000));
    ASSERT_TRUE(until([&] { return shows(110); }));
    EXPECT_EQ(map()->find(110)->satoshis, 129'999'999);
    EXPECT_EQ(map()->find(110)->state, Closed::Threshold);
    EXPECT_EQ(Peer::groups(*window).totalWork().written - cost.written, 1u); // only the open group
    EXPECT_EQ(Peer::groups(*window).totalWork().moved, cost.moved);
    EXPECT_EQ(source->subscriptions, QStringList{btc});
}

TEST_F(ChartTest, TheOpenOneBtcGroupsCloseHasItsGuideAndTagUnderAnyPan) {
    const auto fills = session(midnight, 40);
    ASSERT_NO_FATAL_FAILURE(open(fills));
    const auto closeOf = [](const Fill& f) { return double(f.cents) / 100; };
    ASSERT_EQ(map()->newest()->state, Closed::Forming);
    EXPECT_DOUBLE_EQ(view().linePrice(), closeOf(fills.back()));
    ASSERT_NO_FATAL_FAILURE(expectIndependentSwitches(closeOf(fills.back())));
    chart->view()->setAutoPriceScale(false);
    auto next = fill(fills.back().id + 1, fills.back().ms + 50, sat / 4);
    source->live(next);
    ASSERT_TRUE(until([&] { return view().linePrice() == closeOf(next); }));
    EXPECT_EQ(map()->newest()->state, Closed::Forming);
    expectClose(closeOf(next), true, true, "last-close");

    ASSERT_NO_FATAL_FAILURE(detach(map()->firstSlot() - 5, 20));
    ASSERT_LT(camera().drawnEndMs, double(*map()->pricedEnd() * unit));
    expectClose(closeOf(next), true, true, "last-close-detached");
    next = fill(next.id + 1, next.ms + 50, sat / 4);
    source->live(next);
    ASSERT_TRUE(until([&] { return view().linePrice() == closeOf(next); }));
    expectClose(closeOf(next), true, true);

    ASSERT_NO_FATAL_FAILURE(chooseTicks(100));
    EXPECT_EQ(view().linePrice(), 0) << "the group's close never reaches the tick chart";
    ASSERT_NO_FATAL_FAILURE(choose());
    EXPECT_EQ(view().linePrice(), 0) << "nor comes back before the series does";
    emit source->connectionStatusChanged(false);
    ASSERT_TRUE(until([&] { return status().contains("disconnected"); }));
    EXPECT_EQ(view().linePrice(), 0);
}

// volume-anchor-example.md, on the real worker: 200 · 201 · gap · 204-205 · 206.
struct AnchorFixture : ChartTest {
    const int64_t earlier = midnight - hourMs;
    const Fill f202 = fill(202, earlier + 3000, 122'000'000);
    std::vector<Fill> fills{
        fill(199, earlier - 8), fill(200, earlier + 1000), fill(201, earlier + 2000),
        fill(203, earlier + 4000),
        fill(204, midnight + 900, sat / 2), fill(205, midnight + 400, sat / 2), // 205 is stamped first
        fill(206, midnight + 1500, sat / 2),
    };
    void start() {
        ASSERT_NO_FATAL_FAILURE(open(fills));
        ASSERT_EQ(shownIds(), (std::vector<uint64_t>{200, 201, 204, 206}));
        ASSERT_EQ(map()->positions(), 5u);
    }
};

TEST_F(AnchorFixture, ABreakIsOneEmptySlotWithNoInkPriceTimeOrHit) {
    ASSERT_NO_FATAL_FAILURE(start());
    EXPECT_EQ(status(), "Missing trades in view");
    const int64_t gap = slot(201) + 1;
    ASSERT_EQ(slot(204), gap + 1);
    ASSERT_NO_FATAL_FAILURE(detach(slot(200) - 3, 16));
    ASSERT_GT(xAt(gap + 1, 0) - xAt(gap, 0), 40);
    hoverPx(-50); // only the candle layer can colour the tested columns
    const auto shot = image("break");
    EXPECT_GT(ink(shot, xAt(gap - 1, .05), xAt(gap - 1, .95)), 0);
    EXPECT_EQ(ink(shot, xAt(gap, .02), xAt(gap, .98)), 0);
    EXPECT_GT(ink(shot, xAt(gap + 1, .05), xAt(gap + 1, .95)), 0);
    // Just before, on and just after each edge of the separator.
    const auto under = [&](double px) {
        hoverPx(px);
        return readout().hasBar() ? readout().note() : QString("none:") + readout().note();
    };
    EXPECT_EQ(under(xAt(gap, 0) - 1), "1 trade · Complete");
    for (const double px : {xAt(gap, 0) + 1, xAt(gap, .5), xAt(gap + 1, 0) - 1}) {
        EXPECT_EQ(under(px), "none:Missing trades · No candle") << px;
        EXPECT_EQ(readout().prices(), "");
        EXPECT_EQ(readout().volume(), "");
        EXPECT_EQ(readout().change(), "");
        EXPECT_EQ(readout().detail(), "");
    }
    EXPECT_FALSE(chart->paneRenderSource()->crosshairTime.shown); // no time is read over the separator
    EXPECT_EQ(under(xAt(gap + 1, 0) + 1), "2 trades · Complete");
    EXPECT_EQ(readout().detail(), "00:00:00.900 → 00:00:00.400 UTC"); // 204 first, though 205 traded earlier
    EXPECT_TRUE(chart->paneRenderSource()->crosshairTime.shown);
    // No exchange time, bar or id inside it, and none borrowed from a neighbour.
    chart::ExecutionClock clock;
    view().captureExecutionClock((gap - 3) * unit, (gap + 4) * unit, clock);
    EXPECT_FALSE(clock.at(double(gap * unit) + 1));
    EXPECT_FALSE(clock.at(double((gap + 1) * unit) - 1));
    EXPECT_EQ(clock.at(double((gap + 1) * unit)), midnight + 900);
    EXPECT_EQ(clock.at(double(gap * unit) - 1), earlier + 2000);
    std::vector<Bar> inside;
    EXPECT_FALSE(source->candles.getVisibleSlice(key, unit, gap * unit, (gap + 1) * unit - 1, inside));
    EXPECT_FALSE(shows(202));
    EXPECT_FALSE(shows(203)); // retained by the worker, in no priced group
    // Compressed: both sides still draw and the separator stays one empty slot.
    ASSERT_NO_FATAL_FAILURE(detach(slot(200) - 400, 900));
    hoverPx(-50);
    const auto small = image("break-compressed");
    EXPECT_GT(ink(small, xAt(slot(200), 0), xAt(slot(206) + 1, 0)), 0);
    EXPECT_EQ(map()->at(gap).kind, Kind::Gap);
    EXPECT_EQ(under(xAt(gap, .5)), "none:Missing trades · No candle");
    EXPECT_EQ(status(), "Missing trades in view");
}

TEST_F(AnchorFixture, ALateRepairKeepsTheSameExecutionUnderAStationaryDetachedPointer) {
    ASSERT_NO_FATAL_FAILURE(start());
    std::vector<LiveExecutionFeed::VolumePublication> seen;
    QObject receiver;
    QObject::connect(&Peer::feed(*window), &LiveExecutionFeed::volumeChanged, &receiver,
                     [&](LiveExecutionFeed::VolumePublication p) { seen.push_back(std::move(p)); });
    // Room on both sides, so nothing here depends on camera clamping.
    ASSERT_NO_FATAL_FAILURE(detach(slot(200) - 10, 40));
    const int64_t held = slot(204);
    const double px = x(204, .25);
    ASSERT_GT(px, 100);
    ASSERT_LT(px, chart->width() - 100);
    hoverPx(px);
    ASSERT_EQ(readout().note(), "2 trades · Complete");
    ASSERT_EQ(readout().detail(), "00:00:00.900 → 00:00:00.400 UTC");
    const auto before = view().snapshot();
    const auto drawnStart = camera().drawnStartMs, drawnEnd = camera().drawnEndMs;
    const auto revision = projection()->revision;
    ASSERT_FALSE(before.followLive);

    source->live(f202); // the late fill reveals two closes where the separator was
    ASSERT_TRUE(until([&] { return shows(202) && shows(203); }));
    settle();
    EXPECT_EQ(shownIds(), (std::vector<uint64_t>{200, 201, 202, 203, 204, 206}));
    EXPECT_EQ(map()->separators(), 0u);
    EXPECT_GT(projection()->revision, revision);
    // The same execution, the same slot, the same camera, the same pixel.
    EXPECT_EQ(slot(204), held);
    const auto after = view().snapshot();
    EXPECT_EQ(after.start, before.start);
    EXPECT_EQ(after.end, before.end);
    EXPECT_FALSE(after.followLive);
    EXPECT_EQ(camera().drawnStartMs, drawnStart);
    EXPECT_EQ(camera().drawnEndMs, drawnEnd);
    EXPECT_NEAR(x(204, .25), px, 1e-6);
    EXPECT_EQ(readout().pointedPosition().value_or(0), (double(held) + .25) * unit);
    EXPECT_EQ(readout().note(), "2 trades · Complete");
    EXPECT_EQ(readout().detail(), "00:00:00.900 → 00:00:00.400 UTC") << readout().line().toStdString();
    EXPECT_EQ(slot(203), held - 1);
    EXPECT_EQ(map()->find(202)->satoshis, 122'000'000);
    EXPECT_TRUE(status().isEmpty()) << status().toStdString(); // the warning clears on recovery
    image("repair-detached");

    // A stale revision, an old generation with the same look, and another
    // quantity are all dropped: the repaired map stays.
    ASSERT_GE(seen.size(), 1u);
    const auto current = *seen.back();
    ASSERT_EQ(current.generation, Peer::generation(*window));
    auto replay = [&](LiveExecutionFeed::VolumeChange change) {
        emit Peer::feed(*window).volumeChanged(std::make_shared<const LiveExecutionFeed::VolumeChange>(std::move(change)));
        settle(2);
    };
    // Each would empty the chart if it were applied, and each is stopped by one check only.
    auto staleRevision = current; // this generation and quantity, one revision back
    staleRevision.revision -= 1;
    staleRevision.reset = true;
    staleRevision.hours.clear();
    replay(staleRevision);
    auto oldGeneration = current;
    oldGeneration.generation -= 1;
    oldGeneration.revision += 50;
    oldGeneration.reset = true;
    oldGeneration.hours.clear();
    replay(oldGeneration);
    auto otherQuantity = current;
    otherQuantity.revision += 60;
    otherQuantity.satoshis = 2 * sat;
    otherQuantity.reset = true;
    otherQuantity.hours.clear();
    replay(otherQuantity);
    EXPECT_EQ(shownIds(), (std::vector<uint64_t>{200, 201, 202, 203, 204, 206}));
    EXPECT_EQ(slot(204), held);
}

// The pointer decides, not the middle of the view: it rests on 201, left of the
// break, while the group nearest the middle is 206, right of it.
TEST_F(AnchorFixture, TheGroupUnderThePointerStaysWhenTheRepairIsBetweenItAndTheMiddle) {
    ASSERT_NO_FATAL_FAILURE(start());
    ASSERT_NO_FATAL_FAILURE(detach(slot(200) - 10, 40));
    const int64_t held = slot(201);
    const auto middle = chart::live_volume::anchor(*map(), camera().drawnStartMs, camera().drawnEndMs, {});
    ASSERT_TRUE(middle);
    ASSERT_EQ(middle->id, 206u);
    const double px = x(201, .25);
    hoverPx(px);
    ASSERT_EQ(readout().detail(), "23:00:02.000 → 23:00:02.000 UTC");
    const auto before = view().snapshot();
    source->live(f202);
    ASSERT_TRUE(until([&] { return shows(202) && shows(203); }));
    settle();
    EXPECT_EQ(slot(201), held);
    EXPECT_EQ(slot(200), held - 1);
    EXPECT_EQ(slot(202), held + 1); // the two closes and everything after them moved right instead
    EXPECT_EQ(slot(204), held + 3);
    EXPECT_NEAR(x(201, .25), px, 1e-6);
    EXPECT_EQ(view().snapshot().start, before.start);
    EXPECT_EQ(readout().detail(), "23:00:02.000 → 23:00:02.000 UTC");
    EXPECT_EQ(readout().note(), "1 trade · Complete");
}

TEST_F(AnchorFixture, ALostAnchorKeepsARealNeighbourInPlaceSaysSoAndAsksOnce) {
    source->put({f202});
    ASSERT_NO_FATAL_FAILURE(open(fills));
    ASSERT_EQ(shownIds(), (std::vector<uint64_t>{200, 201, 202, 203, 204, 206}));
    ASSERT_NO_FATAL_FAILURE(detach(slot(200) - 10, 40));
    const int64_t held = slot(204);
    hoverPx(x(204, .25));
    const auto before = view().snapshot();
    // A disagreeing copy of 204 disputes it: the later hour loses its first fill and its proof.
    auto dispute = fills[4];
    dispute.cents += 500;
    emit source->tradeReceived(trade(dispute));
    ASSERT_TRUE(until([&] { return !shows(204) && Peer::groups(*window).anchorLost(); })) << status().toStdString();
    ASSERT_TRUE(quiet());
    settle();
    EXPECT_FALSE(shows(206));
    EXPECT_EQ(slot(203), held - 1); // the surviving neighbours stay exactly where they were
    EXPECT_EQ(slot(200), held - 4);
    EXPECT_EQ(map()->at(held).kind, Kind::Gap); // where the anchor was: unpriced, and said so
    const auto after = view().snapshot();
    EXPECT_FALSE(after.followLive); // no silent return to follow
    EXPECT_EQ(after.start, before.start);
    EXPECT_EQ(after.end, before.end);
    // The earlier hour lost its witness and the later one its start: one slot, the first reason.
    EXPECT_EQ(status(), "Waiting to confirm the hour's last trades");
    EXPECT_FALSE(readout().hasBar());
    EXPECT_EQ(readout().note(), "Hour's last trades not confirmed · No candle");
    EXPECT_EQ(readout().prices(), "");
    // One narrow request for the lost execution, not one per frame.
    ASSERT_TRUE(until([&] { return Peer::pin(*window) == std::optional<Range>{Range{204, 204}}; }));
    ASSERT_TRUE(quiet());
    const auto asked = source->asked.size();
    settle(30);
    EXPECT_EQ(source->asked.size(), asked);
    EXPECT_EQ(Peer::pin(*window), (std::optional<Range>{Range{204, 204}}));
    EXPECT_TRUE(Peer::groups(*window).anchorLost());
    // The user moves on: the lost execution is no longer wanted.
    ASSERT_NO_FATAL_FAILURE(detach(slot(200) - 4, 30));
    ASSERT_TRUE(until([&] { return !Peer::groups(*window).anchorLost(); }));
    settle();
    EXPECT_FALSE(view().snapshot().followLive);
    EXPECT_NE(Peer::pin(*window), (std::optional<Range>{Range{204, 204}}));
}

TEST_F(ChartTest, APassiveHourChangeWithdrawsTheOpenGroupAndTheWitnessReturnsItAsAShortClose) {
    const int64_t before = midnight - hourMs; // 23:00 on the day before
    utc = midnight - 1;
    const std::vector<Fill> fills{fill(9, before - 10), fill(10, before + 600'000),
                                  fill(11, midnight - 500, 99'999'999)};
    ASSERT_NO_FATAL_FAILURE(open(fills));
    ASSERT_EQ(shownIds(), (std::vector<uint64_t>{10, 11}));
    ASSERT_NO_FATAL_FAILURE(detach(slot(10) - 6, 20));
    const int64_t at = slot(11);
    hover(11);
    ASSERT_EQ(readout().volume(), "Vol 0.99999999 BTC");
    ASSERT_EQ(readout().note(), "1 trade · Forming");
    ASSERT_EQ(readout().detail(), "23:59:59.500 → 23:59:59.500 UTC");
    const auto prices = readout().prices();
    ASSERT_FALSE(prices.isEmpty());
    const double forming = double(fills.back().cents) / 100;
    EXPECT_DOUBLE_EQ(view().linePrice(), forming);

    // The clock passes midnight with no trade: nothing closes on time alone.
    utc = midnight + 5;
    LiveExecutionFeedTest::hour(Peer::feed(*window));
    ASSERT_TRUE(until([&] { return !shows(11); }));
    settle();
    EXPECT_EQ(shownIds(), (std::vector<uint64_t>{10}));
    EXPECT_EQ(map()->at(at).kind, Kind::Gap);
    EXPECT_EQ(view().session().candleEndMs, at * unit); // the newest priced edge moved back
    EXPECT_FALSE(readout().hasBar()); // the price, amount and time under the pointer are gone
    EXPECT_EQ(readout().prices(), "");
    EXPECT_EQ(readout().volume(), "");
    EXPECT_EQ(readout().note(), "Hour's last trades not confirmed · No candle");
    EXPECT_EQ(readout().detail(), "");
    EXPECT_EQ(view().linePrice(), 0) << "the closed group before it is not the newest price";
    EXPECT_EQ(status(), "Waiting to confirm the hour's last trades");
    hoverPx(-50);
    expectClose(forming, false, false);
    const auto withdrawn = image("rollover-withdrawn");
    EXPECT_EQ(ink(withdrawn, xAt(at, .02), chart->width()), 0);
    hoverPx(xAt(at));

    // The first fill after midnight and its proof witness the close.
    QSignalSpy changes(&readout(), &chart::CandleReadoutQml::changed);
    utc = midnight + 2000;
    source->live(fill(12, midnight + 10, 100'000'001));
    ASSERT_TRUE(until([&] { return shows(11) && shows(12); })) << status().toStdString();
    ASSERT_TRUE(quiet());
    settle();
    EXPECT_EQ(shownIds(), (std::vector<uint64_t>{10, 11, 12}));
    EXPECT_EQ(slot(11), at);
    EXPECT_EQ(map()->find(11)->state, Closed::Short);
    EXPECT_EQ(map()->find(12)->state, Closed::Threshold);
    EXPECT_DOUBLE_EQ(view().linePrice(), double(map()->find(12)->close) / 100);
    EXPECT_EQ(map()->separators(), 0u);
    // Same price and amount as when it was forming. Only how it closed changed.
    EXPECT_GT(changes.count(), 0);
    EXPECT_EQ(readout().prices(), prices);
    EXPECT_EQ(readout().volume(), "Vol 0.99999999 BTC");
    EXPECT_EQ(readout().note(), "1 trade · Short · Hour ended");
    EXPECT_EQ(readout().detail(), "23:59:59.500 → 23:59:59.500 UTC");
    hover(12);
    EXPECT_EQ(readout().volume(), "Vol 1.00000001 BTC");
    EXPECT_EQ(readout().note(), "1 trade · Complete");
    EXPECT_EQ(readout().detail(), "00:00:00.010 → 00:00:00.010 UTC");
    EXPECT_TRUE(status().isEmpty()) << status().toStdString();
    const auto drawn = bars();
    ASSERT_EQ(drawn.size(), 3u);
    EXPECT_EQ(drawn[1].exchangeMs, midnight - 500); // either side of UTC midnight
    EXPECT_EQ(drawn[2].exchangeMs, midnight + 10);
    image("rollover-short-close");
}

TEST_F(ChartTest, ACountAbove65535AndTheReadOnlyApiCarryTheWholeGroup) {
    utc = midnight + 59 * 60'000;
    std::vector<Fill> fills{fill(3'999'999, midnight - 8)};
    for (uint64_t i = 0; i < 100'000; ++i) fills.push_back(fill(4'000'000 + i, midnight + 1000 + int64_t(i) * 30, 1000));
    fills.push_back(fill(4'100'000, midnight + 3'100'000, 240'000'000));
    fills.push_back(fill(4'100'001, midnight + 3'100'100, 99'999'999));
    ASSERT_NO_FATAL_FAILURE(open(fills));
    ASSERT_EQ(shownIds(), (std::vector<uint64_t>{4'000'000, 4'100'000, 4'100'001}));
    hover(4'050'000);
    EXPECT_EQ(readout().volume(), "Vol 1.00 BTC");
    EXPECT_EQ(readout().note(), "100,000 trades · Complete");
    EXPECT_EQ(readout().detail(), "00:00:01.000 → 00:50:00.970 UTC");
    // The longest detail stays whole in the narrow two-row legend.
    root->setWidth(480);
    settle();
    hover(4'050'000);
    for (const char* name : {"candleReadoutFirst", "candleReadoutSecond", "candleReadoutThird"}) {
        auto* row = root->findChild<QQuickItem*>(name);
        ASSERT_TRUE(row && row->isVisible()) << name;
        EXPECT_FALSE(row->property("truncated").toBool()) << name << " at width " << row->width() << " text "
            << row->property("text").toString().toStdString();
        EXPECT_LE(row->mapToScene({row->width(), 0}).x(), 480);
    }
    EXPECT_EQ(root->findChild<QQuickItem*>("candleReadoutThird")->property("text").toString(), readout().detail());
    image("480-hover-100000-trades");
    root->setWidth(wide.width());
    settle();

    const auto state = api().agentApiStateSnapshot();
    EXPECT_EQ(state.meta.symbol, key);
    EXPECT_EQ(state.activeTimeframeMs, unit);
    EXPECT_EQ(state.servedTimeframesMs, (QList<qint64>{unit}));
    EXPECT_TRUE(state.candlesReceivedAtMs);
    const auto snapshot = api().chartAgentPort().snapshot(api().agentApiMetadata());
    const auto viewport = AgentApi::viewportJson(snapshot)["data"].toObject();
    EXPECT_EQ(viewport["axis"].toString(), "volumeGroups");
    EXPECT_EQ(viewport["interval"].toString(), "1 BTC");
    EXPECT_EQ(viewport["product"].toString(), btc);
    EXPECT_EQ(viewport["satoshisPerGroup"].toInteger(), sat);
    EXPECT_EQ(viewport["unitsPerSlot"].toInteger(), unit);
    EXPECT_EQ(viewport["groups"].toInt(), 3);
    EXPECT_EQ(viewport["separators"].toInt(), 0);
    EXPECT_EQ(viewport["stream"].toString(), "live");
    // A slot is not an execution, a trade id or a duration: none is claimed.
    for (const auto* absent : {"unitsPerExecution", "unitsPerTradeId", "ticks"}) EXPECT_FALSE(viewport.contains(absent)) << absent;
    EXPECT_TRUE(snapshot.drawn);
    EXPECT_FALSE(snapshot.heatmapTimeframeMs);

    AgentApi::ValidationResult query;
    query.timeframeMs = unit;
    query.startMs = map()->firstSlot() * unit;
    query.endMs = map()->endSlot() * unit;
    query.limit = 2;
    const auto page = api().agentApiCandlesSnapshot(query);
    ASSERT_TRUE(page && page->bars.size() == 2 && page->meta.volume);
    EXPECT_TRUE(page->meta.truncated);
    EXPECT_EQ(page->nextStartMs, (map()->firstSlot() + 2) * unit);
    ASSERT_TRUE(page->bars[0].group && page->bars[1].group);
    EXPECT_EQ(page->bars[0].group->fills, 100'000u);
    EXPECT_EQ(page->bars[0].group->satoshis, sat);
    EXPECT_EQ(page->bars[1].group->satoshis, 240'000'000);
    const auto json = AgentApi::candlesJson(*page)["data"].toObject();
    const auto first = json["bars"].toArray()[0].toObject(), second = json["bars"].toArray()[1].toObject();
    EXPECT_EQ(first["trades"].toInteger(), 100'000);
    EXPECT_EQ(first["satoshis"].toInteger(), sat);
    EXPECT_EQ(first["state"].toString(), "threshold");
    EXPECT_EQ(first["firstTradeId"].toString(), "4000000");
    EXPECT_EQ(first["lastTradeId"].toString(), "4099999");
    EXPECT_EQ(first["firstMs"].toInteger(), midnight + 1000);
    EXPECT_EQ(first["lastMs"].toInteger(), midnight + 1000 + 99'999 * 30);
    EXPECT_EQ(first["hourMs"].toInteger(), midnight);
    EXPECT_EQ(second["satoshis"].toInteger(), 240'000'000);
    EXPECT_EQ(second["trades"].toInteger(), 1);
    EXPECT_EQ(json["axis"].toString(), "volumeGroups");
    for (const auto* absent : {"unitsPerExecution", "unitsPerTradeId", "ticks"}) EXPECT_FALSE(json.contains(absent)) << absent;
    EXPECT_FALSE(first.contains("observed"));
    // The next page, and an empty one outside what is shown.
    query.startMs = *page->nextStartMs;
    const auto rest = api().agentApiCandlesSnapshot(query);
    ASSERT_TRUE(rest && rest->bars.size() == 1);
    EXPECT_FALSE(rest->nextStartMs);
    EXPECT_EQ(rest->bars[0].group->state, Closed::Forming);
    EXPECT_EQ(AgentApi::candlesJson(*rest)["data"].toObject()["bars"].toArray()[0].toObject()["state"].toString(), "forming");
    EXPECT_EQ(rest->meta.volume->revision, page->meta.volume->revision);
    query.startMs = (map()->firstSlot() - 50) * unit;
    query.endMs = (map()->firstSlot() - 10) * unit;
    const auto empty = api().agentApiCandlesSnapshot(query);
    ASSERT_TRUE(empty && empty->meta.volume);
    EXPECT_TRUE(empty->bars.empty());
    EXPECT_EQ(empty->timeframeMs, unit);
    EXPECT_EQ(AgentApi::candlesJson(*empty)["data"].toObject()["axis"].toString(), "volumeGroups");

    // A repair changes the revision: a page read before it is recognisably stale.
    const auto revision = page->meta.volume->revision, generation = page->meta.volume->generation;
    source->live(fill(4'100'002, midnight + 3'100'200, 1));
    ASSERT_TRUE(until([&] { return shows(4'100'002) && map()->find(4'100'002)->state == Closed::Threshold; }));
    query.startMs = map()->firstSlot() * unit;
    query.endMs = map()->endSlot() * unit;
    const auto later = api().agentApiCandlesSnapshot(query);
    ASSERT_TRUE(later && later->meta.volume);
    EXPECT_EQ(later->meta.volume->generation, generation);
    EXPECT_GT(later->meta.volume->revision, revision);
    // Another step is not this series, and no write is accepted.
    query.timeframeMs = 100'000;
    EXPECT_FALSE(api().agentApiCandlesSnapshot(query));
    AgentApi::ControlBody body;
    body.timeframeMs = 60'000;
    body.lockMid = true;
    body.layers = {{"footprintRowMode", "auto"}};
    for (const auto* kind : {"timeframe", "viewport", "layers", "heatmap/settings"})
        EXPECT_EQ(api().agentApiApplyControl(kind, body).status, 422) << kind;
    EXPECT_EQ(step(), unit);
    // After a retune the old series' pages are gone, not readable as ticks.
    ASSERT_NO_FATAL_FAILURE(chooseTicks(100));
    query.timeframeMs = unit;
    EXPECT_FALSE(api().agentApiCandlesSnapshot(query));
    EXPECT_FALSE(api().chartAgentPort().snapshot(api().agentApiMetadata()).meta.volume);
    EXPECT_EQ(source->subscriptions, QStringList{btc});
}

TEST_F(ChartTest, AFullWindowOverlapsPinsReleasesAndPassesFortyNineThousandGroups) {
    utc = midnight + 55 * 60'000;
    constexpr uint64_t id0 = 1000;
    std::vector<Fill> fills{fill(id0 - 1, midnight - 8)};
    for (uint64_t i = 0; i < 40'000; ++i) fills.push_back(fill(id0 + i, midnight + 1000 + int64_t(i) * 40));
    ASSERT_NO_FATAL_FAILURE(open(fills));
    // The worker delivers its newest 32,768. What it leaves out is a crop, not a gap.
    ASSERT_EQ(map()->positions(), 32'768u);
    EXPECT_EQ(map()->oldest()->firstId, id0 + 7'232);
    EXPECT_EQ(map()->newest()->lastId, id0 + 39'999);
    EXPECT_EQ(map()->separators(), 0u);
    EXPECT_EQ(map()->past(), Map::Past::Cropped);
    EXPECT_TRUE(projection()->cropped);
    EXPECT_EQ(projection()->retained, 40'000u);
    EXPECT_TRUE(status().isEmpty()) << status().toStdString();
    const uint64_t tracked = id0 + 20'000;
    const int64_t home = slot(tracked);

    // Appends at a full window: one in, one out, nobody shifted.
    uint64_t next = id0 + 40'000;
    LiveVolumeChart::Work worst;
    for (int i = 0; i < 3; ++i, ++next) {
        const auto was = Peer::groups(*window).totalWork();
        source->live(fill(next, midnight + 1'700'000 + i));
        ASSERT_TRUE(until([&] { return shows(next); }));
        ASSERT_TRUE(quiet());
        const auto now = Peer::groups(*window).totalWork();
        worst.written = std::max(worst.written, now.written - was.written);
        worst.dropped = std::max(worst.dropped, now.dropped - was.dropped);
        worst.moved = std::max(worst.moved, now.moved - was.moved);
        EXPECT_EQ(slot(tracked), home);
    }
    EXPECT_EQ(map()->positions(), 32'768u);
    EXPECT_EQ(worst.written, 1u);
    EXPECT_EQ(worst.dropped, 1u);
    EXPECT_EQ(worst.moved, 0u);
    EXPECT_EQ(map()->oldest()->firstId, id0 + 7'235);
    std::cout << "[synthetic-cost] case=full-window-append groups=32768 written=" << worst.written << " dropped="
              << worst.dropped << " moved=" << worst.moved << std::endl;

    // A detached look at the oldest shown groups: the worker moves its window
    // and the older groups arrive on the left of an unmoved anchor.
    const int64_t left = map()->firstSlot();
    ASSERT_NO_FATAL_FAILURE(detach(left + 20, 120));
    const auto anchor = chart::live_volume::anchor(*map(), camera().drawnStartMs, camera().drawnEndMs, {});
    ASSERT_TRUE(anchor);
    const double px = x(anchor->id, .5);
    ASSERT_TRUE(until([&] { return map() && map()->oldest() && map()->oldest()->firstId < id0 + 7'235; }))
        << status().toStdString();
    ASSERT_TRUE(quiet());
    settle();
    ASSERT_TRUE(Peer::pin(*window));
    EXPECT_LE(Peer::pin(*window)->first, anchor->id);
    EXPECT_GE(Peer::pin(*window)->last, anchor->id);
    EXPECT_LT(map()->firstSlot(), left); // room to the left was used
    EXPECT_EQ(slot(anchor->id), anchor->slot);
    EXPECT_NEAR(x(anchor->id, .5), px, 1e-6);
    EXPECT_EQ(slot(tracked), home);
    EXPECT_LE(map()->positions(), Map::maxPositions);
    EXPECT_FALSE(view().snapshot().followLive);
    EXPECT_LT(map()->newest()->lastId, next - 1); // the newest groups are outside this window
    EXPECT_TRUE(status().isEmpty()) << status().toStdString(); // groups off screen are no warning
    const auto pinned = shownIds();

    // Trades keep arriving while detached. The pinned window and the view hold.
    // The tap holds at most LiveExecutionFeed::MaxBatch trades between worker
    // turns, so the synthetic burst arrives in turns the event loop can drain.
    const uint64_t burst = next + 9'000;
    while (next < burst) {
        for (int i = 0; i < 3'000; ++i, ++next) source->live(fill(next, midnight + 1'800'000 + int64_t(next - id0)));
        ASSERT_TRUE(until([&] { return projection() && projection()->retained == next - id0; })) << status().toStdString();
    }
    ASSERT_EQ(projection()->retained, 49'003u);
    settle();
    EXPECT_EQ(shownIds(), pinned);
    EXPECT_NEAR(x(anchor->id, .5), px, 1e-6);
    EXPECT_FALSE(view().snapshot().followLive);

    // Pin and release with no paint in between: the release alone could not
    // rebuild the window, so both must have been applied.
    ASSERT_NO_FATAL_FAILURE(detach(map()->firstSlot() + 5, 60));
    view().livePlacement().enableAutoScroll(true);
    ASSERT_TRUE(until([&] { return shows(next - 1) && map()->oldest()->firstId == next - 32'768; }))
        << map()->oldest()->firstId;
    settle();
    EXPECT_EQ(map()->positions(), 32'768u);
    EXPECT_EQ(map()->newest()->lastId, next - 1);
    const auto ids = shownIds();
    for (size_t i = 0; i < ids.size(); ++i) ASSERT_EQ(ids[i], next - 32'768 + i) << i;
    EXPECT_GT(next - id0, 48'000u); // more than the display limit has passed through
    EXPECT_TRUE(view().snapshot().followLive);
    EXPECT_GT(camera().drawnEndMs, double(*map()->pricedEnd() * unit));
    EXPECT_LT(camera().drawnStartMs, double(*map()->pricedEnd() * unit));
    EXPECT_GE(map()->firstSlot(), Map::minSlot);
    EXPECT_LE(map()->endSlot(), Map::maxSlot);
    EXPECT_GT(ink(image("after-49003-groups"), 0, chart->width()), 50);
    EXPECT_TRUE(chart->paneRenderSource()->timeText->ticks.size() > 1); // real exchange times on the axis
    EXPECT_EQ(source->subscriptions, QStringList{btc});
}

TEST_F(ChartTest, DisconnectRevocationTimeoutAndRetryRetireTheSeriesAndStartAgain) {
    const auto fills = session(midnight, 12);
    ASSERT_NO_FATAL_FAILURE(open(fills));
    const auto original = projection()->generation;
    hover(fills[5].id);
    ASSERT_TRUE(readout().hasBar());
    emit source->connectionStatusChanged(false);
    settle();
    EXPECT_FALSE(map());
    EXPECT_TRUE(bars().empty());
    EXPECT_FALSE(readout().hasBar());
    EXPECT_FALSE(view().flags().priceKnown);
    EXPECT_FALSE(root->property("priced").toBool());
    EXPECT_FALSE(api().agentApiStateSnapshot().candlesReceivedAtMs);
    EXPECT_FALSE(api().chartAgentPort().snapshot().drawn);
    EXPECT_EQ(header->liveInterval(), "1 BTC");
    EXPECT_TRUE(status().contains("disconnected"));
    EXPECT_TRUE(header->unavailableTimeframes().contains("1 BTC"));
    EXPECT_FALSE(header->submitTimeframe("1 BTC").isEmpty());
    // Reconnected and reconfirmed: a new generation, never the old groups.
    source->confirmed();
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
    EXPECT_GT(projection()->generation, original);
    EXPECT_EQ(bars().size(), 13u);
    EXPECT_TRUE(status().isEmpty()) << status().toStdString();

    // The lease is refused away: wait, and need a real retry.
    const auto second = projection()->generation;
    emit source->subscriptionRefused(" btc-usd ", 8, "lost subscription");
    emit source->subscriptionAcknowledged(btc);
    source->live(fill(fills.back().id + 1, utc));
    settle();
    EXPECT_FALSE(Peer::leases(*window).subscribed());
    EXPECT_FALSE(map());
    EXPECT_EQ(status(), "Waiting for BTC-USD subscription");
    EXPECT_FALSE(header->submitTimeframe("10T").isEmpty());
    Peer::retry(*window);
    emit source->subscriptionAcknowledged(btc);
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id + 1));
    EXPECT_GT(projection()->generation, second);

    // A request that is never answered times out. Reselecting 1 BTC retries.
    ASSERT_TRUE(header->submitTimeframe("5m").isEmpty());
    settle();
    source->answering = false;
    paced = false;
    ASSERT_NO_FATAL_FAILURE(choose());
    ASSERT_TRUE(until([&] { return !source->held.empty(); }));
    EXPECT_FALSE(status().contains("unavailable"));
    steady += LiveExecutionFeed::TimeoutMs;
    LiveExecutionFeedTest::tick(Peer::feed(*window));
    ASSERT_TRUE(until([&] { return status().contains("unavailable"); })) << status().toStdString();
    paced = true;
    EXPECT_TRUE(bars().empty());
    EXPECT_FALSE(view().flags().priceKnown);
    EXPECT_EQ(status(), "Trade history unavailable · Reselect interval to retry");
    const auto timedOut = Peer::generation(*window);
    source->release(); // the late reply is drained and prices nothing
    settle();
    EXPECT_TRUE(bars().empty());
    ASSERT_NO_FATAL_FAILURE(choose());
    EXPECT_GT(Peer::generation(*window), timedOut); // a real new selection, not a silent resume
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id + 1));
    EXPECT_FALSE(bars().empty());
    EXPECT_TRUE(status().isEmpty()) << status().toStdString();
    EXPECT_EQ(source->subscriptions.count(btc), source->subscriptions.size());
    EXPECT_TRUE(source->releases.empty());
}

// volume-window-examples.md and volume-pin-budget.md on the real worker: 180,000
// fills of 100, 40, 60, 30, 30 and 40 million satoshis make 90,000 groups of one,
// two and three fills. The newest 32,768 are delivered. Group 45,002 is not.
TEST_F(ChartTest, ADetachedViewReachesAnInteriorGroupOfA90kGroupHourAndHoldsItsPlace) {
    constexpr uint64_t id0 = 6'000'000;
    constexpr int64_t sizes[] = {100'000'000, 40'000'000, 60'000'000, 30'000'000, 30'000'000, 40'000'000};
    std::vector<Fill> fills{fill(id0 - 1, midnight - 1)};
    for (uint64_t i = 0; i < 180'000; ++i) fills.push_back(fill(id0 + i, midnight + int64_t(i), sizes[i % 6]));
    ASSERT_NO_FATAL_FAILURE(open(fills));
    ASSERT_EQ(map()->positions(), 32'768u);
    EXPECT_EQ(projection()->retained, 90'000u);
    EXPECT_EQ(map()->oldest()->index, 57'232u);
    EXPECT_FALSE(shows(6'090'004));
    EXPECT_TRUE(status().isEmpty()) << status().toStdString();

    // A detached look at the oldest shown groups. The worker moves its window
    // to them, and every group that was shown and still is keeps its slot.
    const int64_t left = map()->firstSlot(), under = left + 60;
    const uint64_t held = map()->at(under).group->firstId;
    ASSERT_NO_FATAL_FAILURE(detach(left + 20, 120));
    ASSERT_TRUE(until([&] { return shows(6'090'004); })) << status().toStdString();
    ASSERT_TRUE(quiet());
    settle();
    EXPECT_LT(map()->oldest()->index, 57'232u);
    EXPECT_LT(map()->firstSlot(), left);
    EXPECT_EQ(slot(held), under);
    EXPECT_LE(map()->positions(), Map::maxPositions);
    hoverPx(x(held, .25));
    EXPECT_EQ(readout().pointedPosition().value_or(0), (double(under) + .25) * unit);
    EXPECT_TRUE(readout().hasBar());
    // All three ids of group 45,002 find it. Its first id is the anchor.
    const int64_t interior = slot(6'090'004);
    EXPECT_EQ(slot(6'090'003), interior);
    EXPECT_EQ(slot(6'090'005), interior);
    EXPECT_EQ(map()->find(6'090'004)->index, 45'002u);
    EXPECT_EQ(map()->find(6'090'004)->fills, 3u);

    // The user moves to that group, then zooms out. The worker's window starts
    // somewhere else each time. The execution keeps its slot, and its x follows the camera only.
    ASSERT_NO_FATAL_FAILURE(detach(interior - 3, 40));
    hoverPx(x(6'090'004, .25));
    EXPECT_EQ(readout().note(), "3 trades · Complete");
    ASSERT_TRUE(quiet());
    const auto startBefore = map()->oldest()->index;
    ASSERT_NO_FATAL_FAILURE(detach(interior - 600, 2'400));
    hoverPx(x(6'090'004, .25));
    ASSERT_TRUE(quiet());
    settle();
    ASSERT_TRUE(shows(6'090'004));
    EXPECT_EQ(slot(6'090'004), interior);
    EXPECT_EQ(slot(6'090'003), interior);
    EXPECT_NEAR(camera().xDev((double(interior) + .25) * unit) / camera().dpr, x(6'090'004, .25), 1e-9);
    ASSERT_TRUE(Peer::pin(*window));
    EXPECT_LE(Peer::pin(*window)->first, 6'090'003u);
    EXPECT_GE(Peer::pin(*window)->last, 6'090'005u);
    EXPECT_LE(Peer::pin(*window)->last / 1000 - Peer::pin(*window)->first / 1000 + 1, LiveExecutionFeed::MaxPinnedBlocks);
    std::cout << "[synthetic-window] case=interior-anchor retained=90000 shown=" << map()->positions() << " firstIndex "
              << startBefore << " -> " << map()->oldest()->index << " anchorSlotMoved=0" << std::endl;
    EXPECT_FALSE(view().snapshot().followLive);
    EXPECT_TRUE(status().isEmpty()) << status().toStdString();
}

// volume-client-checks.md: one group of 200,001 fills covers 201 id blocks, more
// than one pin may hold. The chart keeps the group and stays in the mode.
TEST_F(ChartTest, AGroupWiderThanOnePinStaysShownUnderADetachedView) {
    constexpr uint64_t id0 = 5'000'000;
    std::vector<Fill> fills{fill(id0 - 1, midnight - 1)};
    for (uint64_t i = 0; i < 200'000; ++i) fills.push_back(fill(id0 + i, midnight + 1000 + int64_t(i), 499));
    fills.push_back(fill(id0 + 200'000, midnight + 300'000, 200'000)); // 200,000 x 499 + 200,000 = 1 BTC exactly
    for (uint64_t i = 1; i <= 9; ++i) fills.push_back(fill(id0 + 200'000 + i, midnight + 300'000 + int64_t(i) * 50, sat / 4));
    ASSERT_NO_FATAL_FAILURE(open(fills));
    ASSERT_EQ(shownIds(), (std::vector<uint64_t>{id0, id0 + 200'001, id0 + 200'005, id0 + 200'009}));
    EXPECT_EQ(map()->find(id0 + 100'000)->fills, 200'001u);
    EXPECT_EQ(map()->find(id0 + 100'000)->satoshis, sat);
    const int64_t wideSlot = slot(id0);
    // The shown groups span 201 id blocks. The request is cut to the limit
    // around the group it holds on to and still reaches the wide group.
    const auto legal = [&](Range pin) {
        EXPECT_EQ(pin.last / 1000 - pin.first / 1000 + 1, LiveExecutionFeed::MaxPinnedBlocks);
        EXPECT_LE(pin.first, id0 + 200'000);
        EXPECT_GE(pin.last, id0);
    };
    ASSERT_NO_FATAL_FAILURE(detach(wideSlot - 8, 30));
    ASSERT_TRUE(until([&] { return Peer::pin(*window).has_value(); }));
    ASSERT_NO_FATAL_FAILURE(legal(*Peer::pin(*window)));
    hover(id0 + 150'000, .25);
    EXPECT_EQ(readout().note(), "200,001 trades · Complete");
    EXPECT_EQ(readout().volume(), "Vol 1.00 BTC");
    // With the pointer on the wide group, the next request (here after a nudge
    // of a thousandth of a slot) is the part around that group's first id.
    const auto now = view().snapshot();
    view().viewPtr()->setViewport(now.start + 1, now.end + 1, now.low, now.high);
    ASSERT_TRUE(until([&] { return Peer::pin(*window) && Peer::pin(*window)->first == id0; })) << Peer::pin(*window)->first;
    ASSERT_TRUE(quiet());
    const auto pin = *Peer::pin(*window);
    ASSERT_NO_FATAL_FAILURE(legal(pin));
    EXPECT_LT(pin.last, id0 + 200'000);
    const double px = x(id0, .25);
    ASSERT_TRUE(map());
    EXPECT_TRUE(shows(id0 + 200'000)); // the last fill, outside the pinned ids, is still in the shown group
    source->live(fill(id0 + 200'010, midnight + 301'000, sat));
    ASSERT_TRUE(until([&] { return shows(id0 + 200'010); })) << status().toStdString();
    settle();
    EXPECT_EQ(slot(id0), wideSlot);
    EXPECT_NEAR(x(id0, .25), px, 1e-6);
    EXPECT_EQ(header->liveInterval(), "1 BTC");
    EXPECT_FALSE(view().snapshot().followLive);
    EXPECT_TRUE(status().isEmpty()) << status().toStdString();
    EXPECT_EQ(source->subscriptions, QStringList{btc});
}

TEST_F(ChartTest, AReplacementSourceStartsAFreshSeriesAndCannotLeakAnOldTrade) {
    const auto fills = session(midnight, 12);
    ASSERT_NO_FATAL_FAILURE(open(fills));
    const auto generation = projection()->generation;
    auto* old = source;
    // The adapter can move between sources with the same chart buffer. The old
    // producer stays alive to send a late fill and an obsolete acknowledgement.
    auto replacement = std::make_unique<SyntheticSource>();
    const auto other = session(midnight, 6, 9000);
    replacement->put(other);
    replacement->confirmed();
    auto& adapter = Peer::adapter(*window);
    ASSERT_TRUE(adapter.select(replacement.get(), &old->candles, LiveExecutionFeed::Selection::oneBtc()));
    EXPECT_FALSE(map() && map()->newest()); // nothing of the old source remains
    replacement->live(other.back());
    ASSERT_TRUE(until([&] { return projection() && projection()->stream == "live" && shows(other.back().id); }));
    EXPECT_GT(projection()->generation, generation);
    old->live(fill(fills.back().id + 1, utc));
    emit old->subscriptionAcknowledged("ETH-USD");
    settle();
    EXPECT_FALSE(shows(fills.front().id + 1));
    EXPECT_FALSE(shows(fills.back().id + 1));
    EXPECT_EQ(bars().size(), 7u);
    EXPECT_LE(replacement->mostInFlight, 1);
    replacement.reset();
    EXPECT_FALSE(map());
    EXPECT_FALSE(api().agentApiStateSnapshot().candlesReceivedAtMs);
    EXPECT_TRUE(status().contains("unavailable"));
    EXPECT_FALSE(view().flags().priceKnown);
}

// Review F1. A 5m window the user panned into history must come back with both
// ends intact after 10T -> 1 BTC -> 1000T -> 1 BTC -> 5m on the real interval path.
TEST_F(ChartTest, ADetachedFiveMinuteWindowReturnsWithBothEndsAfterTicksAndOneBtc) {
    const auto fills = session(midnight, 12);
    source->put(fills);
    source->confirmed();
    ASSERT_TRUE(header->submitTimeframe("5m").isEmpty());
    view().livePlacement().setLiveBookTop(61'000, 61'001);
    view().livePlacement().onTrade("BTC-USD", 61'002, utc);
    settle();
    const auto atClock = view().snapshot();
    ASSERT_TRUE(atClock.timeWindowValid);
    ASSERT_TRUE(atClock.followLive);
    // Follow off, then a pan of forty 5m bars back into history.
    ASSERT_NO_FATAL_FAILURE(clickFollow());
    view().viewPtr()->setViewport(atClock.start - 40 * 300'000, atClock.end - 40 * 300'000, atClock.low, atClock.high);
    settle();
    const auto chosen = view().snapshot();
    ASSERT_FALSE(chosen.followLive);
    ASSERT_EQ(chosen.end, atClock.end - 40 * 300'000);
    ASSERT_EQ(chosen.start, atClock.start - 40 * 300'000);

    ASSERT_NO_FATAL_FAILURE(chooseTicks(10));
    ASSERT_NO_FATAL_FAILURE(choose());
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
    ASSERT_NO_FATAL_FAILURE(chooseTicks(1000));
    ASSERT_NO_FATAL_FAILURE(choose());
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
    ASSERT_TRUE(quiet());
    ASSERT_TRUE(header->submitTimeframe("5m").isEmpty());
    settle();
    const auto back = view().snapshot();
    ASSERT_EQ(step(), 300'000);
    ASSERT_EQ(Peer::series(*window), btc);
    EXPECT_EQ(back.start, chosen.start);
    EXPECT_EQ(back.end, chosen.end);
    EXPECT_FALSE(back.followLive);
    EXPECT_EQ(back.autoScale, chosen.autoScale);
    EXPECT_EQ(back.lockMid, chosen.lockMid);
    // The clock would have put this chart somewhere else.
    view().livePlacement().placeAtClock();
    const auto clock = view().snapshot();
    EXPECT_NE(clock.end, chosen.end);
    EXPECT_EQ(clock.end - clock.start, chosen.end - chosen.start);

    // A followed 5m chart still returns to the clock, following.
    view().livePlacement().enableAutoScroll(true);
    settle();
    const auto following = view().snapshot();
    ASSERT_TRUE(following.followLive);
    ASSERT_NO_FATAL_FAILURE(choose());
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
    ASSERT_TRUE(header->submitTimeframe("5m").isEmpty());
    settle();
    EXPECT_TRUE(view().snapshot().followLive);
    EXPECT_EQ(view().snapshot().end - view().snapshot().start, following.end - following.start);
    const auto placed = view().snapshot().end;
    view().livePlacement().placeAtClock();
    EXPECT_EQ(view().snapshot().end, placed);

    // Detached again, then out to a different interval: the ordinary interval change applies.
    view().livePlacement().enableAutoScroll(false);
    view().viewPtr()->setViewport(chosen.start, chosen.end, chosen.low, chosen.high);
    settle();
    ASSERT_NO_FATAL_FAILURE(choose());
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
    ASSERT_TRUE(header->submitTimeframe("15m").isEmpty());
    settle();
    EXPECT_EQ(step(), 900'000);
    EXPECT_FALSE(view().snapshot().followLive);
    // And out to another product: that chart is placed at the clock, not on BTC's window.
    ASSERT_TRUE(header->submitTimeframe("5m").isEmpty());
    view().viewPtr()->setViewport(chosen.start, chosen.end, chosen.low, chosen.high);
    settle();
    ASSERT_NO_FATAL_FAILURE(choose());
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
    ASSERT_TRUE(Peer::select(*window, "ETH-USD"));
    emit source->subscriptionAcknowledged("ETH-USD");
    settle();
    ASSERT_EQ(Peer::series(*window), "ETH-USD");
    const auto other = view().snapshot();
    EXPECT_NE(other.end, chosen.end);
    view().livePlacement().placeAtClock();
    EXPECT_EQ(view().snapshot().end, other.end);
    EXPECT_EQ(source->releases.count(btc), 1);
}

// A 1 BTC slot and a one-second candle both step by 1000. Until the next frame is synchronized
// the published raster still belongs to the chart just left, in either direction.
TEST_F(ChartTest, TheLastFrameOfOneBtcIsNeverReportedAsOneSecondClockTimeOrTheReverse) {
    const auto drawn = [&] { return api().chartAgentPort().snapshot().drawn; };
    const auto fills = session(midnight, 12);
    source->put(fills);
    source->confirmed();
    ASSERT_TRUE(header->submitTimeframe("5m").isEmpty());
    ASSERT_TRUE(header->submitTimeframe("1s").isEmpty());
    view().livePlacement().setLiveBookTop(61'000, 61'001);
    view().livePlacement().onTrade("BTC-USD", 61'002, utc);
    settle();
    ASSERT_EQ(step(), unit) << "the two charts must share their step";
    ASSERT_NO_FATAL_FAILURE(clickFollow()); // detached: the same window comes back
    settle();
    const auto chosen = view().snapshot();
    ASSERT_TRUE(chosen.timeWindowValid);
    ASSERT_FALSE(chosen.followLive);
    ASSERT_TRUE(drawn());
    const double clockStart = camera().drawnStartMs;

    // 1s -> 1 BTC, priced but not drawn: the clock raster is still the published one.
    ASSERT_NO_FATAL_FAILURE(choose());
    EXPECT_FALSE(drawn());
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
    ASSERT_TRUE(api().chartAgentPort().snapshot().startMs);
    ASSERT_TRUE(camera().valid);
    ASSERT_EQ(camera().drawnStartMs, clockStart) << "a frame was drawn: this no longer tests the gap";
    EXPECT_FALSE(drawn());
    ASSERT_TRUE(quiet());
    settle();
    ASSERT_NO_FATAL_FAILURE(expectShown(fills.back().id, {}));
    const auto positions = drawn();
    ASSERT_TRUE(positions);
    EXPECT_LT(positions->startMs, double(*map()->pricedEnd() * unit));
    EXPECT_GT(positions->endMs, double(map()->firstSlot() * unit));

    // 1 BTC -> 1s: the slot raster is valid and has the right step, but it is no clock.
    const double slotStart = camera().drawnStartMs;
    ASSERT_TRUE(header->submitTimeframe("1s").isEmpty());
    ASSERT_EQ(Peer::series(*window), btc);
    ASSERT_EQ(step(), unit);
    ASSERT_TRUE(camera().valid);
    ASSERT_EQ(camera().drawnStartMs, slotStart) << "a frame was drawn: this no longer tests the gap";
    ASSERT_EQ(chart->currentFrameContext().activeTimeframeMs, step());
    const auto waiting = api().chartAgentPort().snapshot();
    EXPECT_EQ(waiting.startMs, std::optional<qint64>(chosen.start)); // the stored view is the clock's at once
    EXPECT_EQ(waiting.endMs, std::optional<qint64>(chosen.end));
    EXPECT_FALSE(waiting.drawn) << "slot positions reported as time, from " << waiting.drawn->startMs;
    settle();
    const auto clock = drawn();
    ASSERT_TRUE(clock);
    EXPECT_LT(clock->startMs, double(chosen.end));
    EXPECT_GT(clock->endMs, double(chosen.start));

    // Within one chart the last frame is still reported while a moved view waits for its own.
    view().viewPtr()->setViewport(chosen.start - 20 * unit, chosen.end - 20 * unit, chosen.low, chosen.high);
    const auto lagging = drawn();
    ASSERT_TRUE(lagging);
    EXPECT_EQ(lagging->startMs, clock->startMs);
    EXPECT_EQ(lagging->endMs, clock->endMs);
    settle();
    ASSERT_TRUE(drawn());
    EXPECT_LT(drawn()->startMs, clock->startMs);
}

// Review F2. L is turned off while the chart is still empty. The first priced
// groups must still be shown: the entry placeholder is nowhere near their slots.
TEST_F(ChartTest, FollowTurnedOffBeforeTheFirstPriceStillShowsTheFirstCandles) {
    const auto fills = session(midnight, 12);
    source->put(fills);
    source->confirmed();
    source->answering = false; // history is held
    paced = false;
    ASSERT_NO_FATAL_FAILURE(choose());
    ASSERT_TRUE(until([&] { return !source->held.empty(); }));
    settle();
    ASSERT_TRUE(view().snapshot().followLive);
    ASSERT_FALSE(view().flags().priceKnown);
    ASSERT_NO_FATAL_FAILURE(clickFollow());
    settle();
    ASSERT_FALSE(view().snapshot().followLive);
    ASSERT_TRUE(bars().empty());
    source->live(fills.back());
    source->release();
    paced = true;
    ASSERT_TRUE(until([&] { return projection() && projection()->stream == "live" && shows(fills.back().id); }))
        << status().toStdString();
    ASSERT_TRUE(quiet());
    settle();
    EXPECT_FALSE(view().snapshot().followLive); // placing once is not a return to follow
    ASSERT_NO_FATAL_FAILURE(expectShown(fills.back().id, "follow-off-first-price"));

    // From here the window is the user's: appends, a lost connection and the
    // recovery leave it exactly where it is.
    const auto placed = view().snapshot();
    view().viewPtr()->setViewport(placed.start - 3 * unit, placed.end - 3 * unit, placed.low, placed.high);
    settle();
    const auto chosen = view().snapshot();
    for (uint64_t i = 1; i <= 4; ++i) source->live(fill(fills.back().id + i, midnight + 60'000 + int64_t(i), sat / 4));
    ASSERT_TRUE(until([&] { return shows(fills.back().id + 4); }));
    settle();
    EXPECT_EQ(view().snapshot().start, chosen.start);
    EXPECT_EQ(view().snapshot().end, chosen.end);
    emit source->connectionStatusChanged(false);
    settle();
    ASSERT_FALSE(map());
    EXPECT_EQ(view().snapshot().start, chosen.start);
    source->confirmed();
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id + 4));
    settle();
    EXPECT_EQ(view().snapshot().start, chosen.start);
    EXPECT_EQ(view().snapshot().end, chosen.end);
    EXPECT_FALSE(view().snapshot().followLive);
    EXPECT_GT(camera().drawnEndMs, double(map()->firstSlot() * unit)); // the same slots, still in view
}

TEST_F(ChartTest, FollowTurnedOffBeforeATimeoutStillShowsTheFirstCandlesAfterReselecting) {
    const auto fills = session(midnight, 12);
    source->put(fills);
    source->confirmed();
    source->answering = false;
    paced = false;
    ASSERT_NO_FATAL_FAILURE(choose());
    ASSERT_TRUE(until([&] { return !source->held.empty(); }));
    settle();
    ASSERT_NO_FATAL_FAILURE(clickFollow());
    settle();
    ASSERT_FALSE(view().snapshot().followLive);
    steady += LiveExecutionFeed::TimeoutMs;
    LiveExecutionFeedTest::tick(Peer::feed(*window));
    ASSERT_TRUE(until([&] { return status().contains("unavailable"); })) << status().toStdString();
    paced = true;
    source->release(); // the late reply is drained and prices nothing
    settle();
    ASSERT_TRUE(bars().empty());
    ASSERT_FALSE(view().flags().priceKnown);
    EXPECT_FALSE(view().snapshot().followLive);
    ASSERT_NO_FATAL_FAILURE(choose()); // the manual reselect
    ASSERT_NO_FATAL_FAILURE(join(fills.back().id));
    ASSERT_TRUE(quiet());
    settle();
    EXPECT_FALSE(view().snapshot().followLive);
    ASSERT_NO_FATAL_FAILURE(expectShown(fills.back().id, "follow-off-after-retry"));
}

// Review F3. volume-window-examples.md, "Test a client that skips a paint": a pin
// to a materially different window and its release both arrive before one paint.
// The release carries only a suffix, so the final window exists only if the pin was applied.
TEST_F(ChartTest, APinAndItsReleaseBothApplyBeforeTheOnePaintThatShowsThem) {
    utc = midnight + 55 * 60'000;
    constexpr uint64_t id0 = 1000;
    std::vector<Fill> fills{fill(id0 - 1, midnight - 8)};
    for (uint64_t i = 0; i < 40'000; ++i) fills.push_back(fill(id0 + i, midnight + 1000 + int64_t(i) * 40));
    ASSERT_NO_FATAL_FAILURE(open(fills));
    ASSERT_EQ(map()->oldest()->firstId, id0 + 7'232); // the known first window
    ASSERT_EQ(map()->newest()->lastId, id0 + 39'999);
    std::vector<LiveExecutionFeed::VolumePublication> seen;
    QObject receiver;
    QObject::connect(&Peer::feed(*window), &LiveExecutionFeed::volumeChanged, &receiver,
                     [&](LiveExecutionFeed::VolumePublication p) { seen.push_back(std::move(p)); });
    const auto groupsAfter = [&](quint64 revision, bool pinned) -> const LiveExecutionFeed::VolumeChange* {
        for (const auto& p : seen)
            if (p->revision > revision && !p->hours.empty() && p->status.detached.has_value() == pinned) return p.get();
        return nullptr;
    };
    const auto before = projection()->revision;
    const auto painted = frames();
    const auto stamp = rendered->load();

    // Pin: a detached look at the oldest shown groups. Events only, no paint.
    const int64_t left = map()->firstSlot();
    const auto v = view().snapshot();
    view().livePlacement().enableAutoScroll(false);
    view().viewPtr()->setViewport((left + 20) * unit, (left + 140) * unit, v.low, v.high);
    ASSERT_TRUE(until([&] { return groupsAfter(before, true); })) << status().toStdString();
    const auto pin = *groupsAfter(before, true);
    ASSERT_EQ(pin.hours.size(), 1u);
    EXPECT_EQ(pin.hours[0].firstIndex, 0u); // nothing of the first window is kept
    EXPECT_EQ(pin.hours[0].fromIndex, 0u);
    EXPECT_EQ(pin.hours[0].groups.size(), 32'768u);
    // The pin itself was consumed: the buffer holds the other window at its revision.
    ASSERT_EQ(map()->oldest()->firstId, id0);
    EXPECT_EQ(map()->newest()->lastId, id0 + 32'767);
    EXPECT_EQ(projection()->revision, pin.revision);
    EXPECT_GT(pin.revision, before);
    EXPECT_FALSE(shows(id0 + 39'999));
    EXPECT_EQ(frames(), painted);

    // Release, still with no paint.
    view().livePlacement().enableAutoScroll(true);
    ASSERT_TRUE(until([&] { return groupsAfter(pin.revision, false); })) << status().toStdString();
    const auto release = *groupsAfter(pin.revision, false);
    ASSERT_EQ(release.hours.size(), 1u);
    EXPECT_EQ(release.hours[0].firstIndex, 7'232u);
    EXPECT_EQ(release.hours[0].fromIndex, 32'768u); // 25,536 groups are kept from the pinned window
    EXPECT_EQ(release.hours[0].groups.size(), 7'232u); // and only this suffix is supplied
    EXPECT_GT(release.revision, pin.revision);
    EXPECT_EQ(frames(), painted) << "a frame was drawn between the pin and the release";
    EXPECT_EQ(rendered->load(), stamp);

    // One paint shows the final window: kept prefix, supplied suffix, one revision.
    const auto shot = image("pin-release-one-paint");
    EXPECT_EQ(frames(), painted + 1);
    ASSERT_TRUE(map());
    ASSERT_EQ(map()->positions(), 32'768u);
    EXPECT_EQ(projection()->revision, release.revision);
    const auto ids = shownIds();
    for (size_t i = 0; i < ids.size(); ++i) ASSERT_EQ(ids[i], id0 + 7'232 + i) << i;
    EXPECT_TRUE(view().snapshot().followLive);
    EXPECT_GT(camera().drawnEndMs, double(*map()->pricedEnd() * unit));
    EXPECT_GT(ink(shot, 0, chart->width()), 50);
    const auto page = [&](int64_t firstSlot, int count) {
        AgentApi::ValidationResult query;
        query.timeframeMs = unit;
        query.startMs = firstSlot * unit;
        query.endMs = (firstSlot + count) * unit;
        query.limit = count;
        return api().agentApiCandlesSnapshot(query);
    };
    const int64_t first = map()->firstSlot();
    const auto oldest = page(first, 2), seam = page(first + 25'535, 2), newest = page(map()->endSlot() - 2, 2);
    ASSERT_TRUE(oldest && seam && newest);
    ASSERT_TRUE(oldest->bars.size() == 2 && seam->bars.size() == 2 && newest->bars.size() == 2);
    EXPECT_EQ(oldest->bars[0].group->firstId, id0 + 7'232);  // kept from the pin
    EXPECT_EQ(seam->bars[0].group->firstId, id0 + 32'767);   // last kept
    EXPECT_EQ(seam->bars[1].group->firstId, id0 + 32'768);   // first supplied
    EXPECT_EQ(newest->bars[1].group->firstId, id0 + 39'999); // supplied by the release
    for (const auto* read : {&*oldest, &*seam, &*newest}) {
        ASSERT_TRUE(read->meta.volume);
        EXPECT_EQ(read->meta.volume->revision, release.revision);
        EXPECT_EQ(read->meta.volume->generation, release.generation);
    }
}

// Review F4. volume-client-checks.md: straight from Forming to a witnessed Short
// in ONE publication, same ids, slot, prices, amount, count and times, under a
// pointer that does not move. The publication is INJECTED: it is a legal one the
// worker would send after witnessing the close, built here so nothing empties the
// slot in between. Everything after the signal is production: adapter, buffer,
// the QML readout cache and the legend text.
TEST_F(ChartTest, AStateOnlyShortCloseRewritesTheLegendUnderAStationaryPointer) {
    const int64_t before = midnight - hourMs;
    utc = midnight - 1;
    const std::vector<Fill> fills{fill(9, before - 10), fill(10, before + 600'000), fill(11, midnight - 500, 99'999'999)};
    ASSERT_NO_FATAL_FAILURE(open(fills));
    ASSERT_EQ(shownIds(), (std::vector<uint64_t>{10, 11}));
    ASSERT_NO_FATAL_FAILURE(detach(slot(10) - 6, 20));
    hover(11);
    auto* legend = root->findChild<QQuickItem*>("candleReadoutFirst");
    ASSERT_TRUE(legend && legend->isVisible());
    const auto text = [&] { return legend->property("text").toString(); };
    const QString formingText = text();
    ASSERT_TRUE(formingText.contains("1 trade · Forming")) << formingText.toStdString();
    ASSERT_TRUE(formingText.contains("Vol 0.99999999 BTC")) << formingText.toStdString();
    const auto prices = readout().prices(), amount = readout().volume(), times = readout().detail();
    const int64_t at = slot(11);
    const Group forming = *map()->find(11);
    ASSERT_EQ(forming.state, Closed::Forming);
    const double plot = chart->width();
    ASSERT_EQ(readout().pointedPosition().value_or(0), (double(at) + .5) * unit);

    LiveExecutionFeed::VolumeChange change; // injected, legal
    change.generation = Peer::generation(*window);
    change.revision = projection()->revision + 1;
    change.satoshis = LiveExecutionFeed::OneBtc;
    change.status = Peer::status(*window);
    change.volume.hourMs = midnight;
    change.volume.hours = 3;
    change.volume.groups = change.volume.delivered = 3;
    Group closed = forming; // only how it closed differs
    closed.state = Closed::Short;
    LiveExecutionFeed::VolumeHour earlier, later;
    earlier.hourMs = before;
    earlier.state = sentinel::marketdata::VolumeHourState::Complete;
    earlier.groups = 2;
    earlier.firstId = 10;
    earlier.lastId = 11;
    earlier.firstMs = before + 600'000;
    earlier.guardMs = before - 10;
    earlier.verifiedThrough = 11;
    later.hourMs = midnight;
    later.state = sentinel::marketdata::VolumeHourState::Live;
    later.groups = 1;
    later.firstId = later.lastId = 12;
    later.firstMs = midnight + 10;
    later.guardMs = midnight - 500;
    later.verifiedThrough = 12;
    Group next;
    next.hourMs = midnight;
    next.fills = 1;
    next.firstId = next.lastId = 12;
    next.firstMs = next.lastMs = midnight + 10;
    next.open = next.high = next.low = next.close = wave(12);
    next.satoshis = 100'000'001;
    change.hours = {{earlier, false, 0, 1, {closed}}, {later, false, 0, 0, {next}}};

    QSignalSpy changes(&readout(), &chart::CandleReadoutQml::changed);
    const auto moved = view().snapshot();
    emit Peer::feed(*window).volumeChanged(std::make_shared<const LiveExecutionFeed::VolumeChange>(change));
    ASSERT_EQ(shownIds(), (std::vector<uint64_t>{10, 11, 12}));
    // Nothing else moved: the same group, slot, prices, amount, count and times.
    ASSERT_EQ(slot(11), at);
    Group now = *map()->find(11);
    EXPECT_EQ(now.state, Closed::Short);
    now.state = Closed::Forming;
    EXPECT_EQ(now, forming);
    EXPECT_EQ(view().snapshot().start, moved.start);
    EXPECT_EQ(view().snapshot().end, moved.end);
    // The legend the user sees changed by itself: no hover, no reread.
    EXPECT_GE(changes.count(), 1);
    const QString shortText = text();
    EXPECT_TRUE(shortText.contains("1 trade · Short · Hour ended")) << shortText.toStdString();
    EXPECT_FALSE(shortText.contains("Forming")) << shortText.toStdString();
    EXPECT_TRUE(shortText.contains("Vol 0.99999999 BTC"));
    EXPECT_EQ(readout().prices(), prices);
    EXPECT_EQ(readout().volume(), amount);
    EXPECT_EQ(readout().detail(), times);
    EXPECT_GT(ink(image("direct-short-close"), xAt(at, .05), xAt(at, .95)), 0);
    EXPECT_EQ(text(), shortText); // the readback was taken on the short close
    EXPECT_EQ(chart->width(), plot) << "new price labels may not resize the plot under the pointer";
    EXPECT_EQ(slot(11), at);
    EXPECT_EQ(readout().pointedPosition().value_or(0), (double(at) + .5) * unit);
}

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

// Deliberate pauses for synthetic replies and readbacks are part of these times.
// They establish which frame showed which data. They are not live latency,
// not a presentation time and far too few to state a percentile.
struct VolumeTiming : ChartTest {
    void sample(const char* mode, uint64_t newest) {
        QObject receiver;
        const auto prior = projection() ? projection()->generation : Peer::generation(*window);
        int64_t priced = 0, filled = 0;
        QObject::connect(&source->candles, &CandleSeriesBuffer::candlesDirty, &receiver,
            [&](const QString& symbol, int64_t width, qint64, qint64) {
                if (symbol != key || width != unit || !projection() || projection()->generation <= prior) return;
                const auto received = nowNs();
                const auto series = bars();
                if (!priced && !series.empty()) priced = received;
                if (!filled && std::count_if(series.begin(), series.end(), [](const auto& b) { return b.isClosed; }) >= 200)
                    filled = received;
            });
        const auto selection = nowNs();
        ASSERT_NO_FATAL_FAILURE(choose());
        source->live(source->table.at(newest));
        ASSERT_TRUE(until([&] { return priced; })) << status().toStdString();
        const auto draw = [&](bool target) {
            const auto generation = projection()->generation, revision = projection()->revision;
            const auto before = api().chartAgentPort().rendered().second;
            const auto frame = image();
            const auto done = nowNs();
            const auto signal = rendered->load();
            const auto id = api().chartAgentPort().rendered().second;
            ASSERT_GT(id, before);
            ASSERT_GE(signal, target ? filled : priced);
            ASSERT_LE(signal, done);
            ASSERT_TRUE(projection() && projection()->generation == generation && projection()->revision == revision);
            ASSERT_TRUE(camera().valid);
            int visible = 0, bodies = 0;
            for (const auto& bar : bars()) {
                const auto cx = camera().xDev(bar.timeStartMs + unit * .5) / camera().dpr;
                if (!bar.isClosed || cx < 0 || cx >= chart->width()) continue;
                ++visible;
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
            std::cout << "[synthetic-timing] boundary=offscreen-steady-ns mode=" << mode << " interval=1BTC"
                      << " generation=" << generation << " revision=" << revision << " frame=" << id
                      << " selection=" << selection << " priced=" << priced << " closed200=" << filled
                      << " afterRendering=" << signal << " readback=" << done << " visibleClosed=" << visible
                      << " matchedBodies=" << bodies << " requests=" << source->asked.size() << std::endl;
            EXPECT_GT(bodies, 0);
            if (target) EXPECT_GE(visible, 200);
            save(frame, QStringLiteral("%1-%2").arg(mode).arg(target ? "closed-200" : "first-priced"));
        };
        ASSERT_NO_FATAL_FAILURE(draw(filled != 0));
        if (!filled) {
            ASSERT_TRUE(until([&] { return filled; })) << status().toStdString();
            ASSERT_NO_FATAL_FAILURE(draw(true));
        }
    }
};

TEST_F(VolumeTiming, SelectionDataAndPricedRender) {
    const auto fills = session(midnight, 215);
    source->put(fills);
    source->confirmed();
    ASSERT_NO_FATAL_FAILURE(sample("cold", fills.back().id));
    ASSERT_TRUE(header->submitTimeframe("1m").isEmpty());
    settle(2);
    ASSERT_NO_FATAL_FAILURE(sample("repeat", fills.back().id));
    ASSERT_NO_FATAL_FAILURE(chooseTicks(100));
    settle(2);
    ASSERT_NO_FATAL_FAILURE(sample("retune", fills.back().id));
    EXPECT_EQ(source->subscriptions, QStringList{btc});
}

// QQuickRenderControl has no focusable platform surface. Drive the actual chart
// window separately for the native menu, key routing from a digit and focus.
TEST(LiveVolumeWindow, MenuFocusAndKeyboard) {
    auto fixture = std::make_unique<SyntheticSource>();
    auto* source = fixture.get();
    int64_t utc = midnight + 30 * 60'000;
    auto window = Peer::make(std::move(fixture), {[&] { return utc; }, [] { return int64_t(0); }});
    auto* dock = window->findChild<ChartDock*>();
    ASSERT_TRUE(dock && dock->qquickView() && dock->qquickView()->rootObject());
    auto* view = dock->qquickView();
    auto* root = view->rootObject();
    auto* model = dock->header();
    ASSERT_TRUE(model);
    const auto fills = session(midnight, 24);
    source->put(fills);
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
    ASSERT_EQ(menu->actions().size(), 12);
    QAction* choice = menu->actions().last();
    ASSERT_EQ(choice->data().toString(), "1 BTC");
    ASSERT_TRUE(choice->isEnabled());
    QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(choice).center());
    ASSERT_TRUE(until([&] { return !menu->isVisible() && model->liveInterval() == "1 BTC"; }));
    EXPECT_EQ(Peer::series(*window), key);
    source->live(fills.back());
    ASSERT_TRUE(until([&] {
        return source->candles.volumeMap() && source->candles.volumeMap()->slotOf(fills.back().id);
    }));
    if (QApplication::platformName() == "cocoa") {
        view->requestUpdate();
        ASSERT_TRUE(QTest::qWaitFor([&] { return view->isExposed(); }));
        const auto frame = view->grabWindow().convertToFormat(QImage::Format_RGB32);
        ASSERT_FALSE(frame.isNull());
        const auto dir = qEnvironmentVariable("SENTINEL_LIVE_VOLUME_SHOTS");
        if (!dir.isEmpty())
            EXPECT_TRUE(QDir().mkpath(dir) && frame.save(QDir(dir).filePath("synthetic-1BTC-window-cocoa.png")));
    }
    ASSERT_TRUE(focus());
    // A digit on the chart opens the interval entry. Return applies it.
    auto type = [&](QByteArray token, const QString& selected, const QString& series) {
        for (const auto ch : token) QTest::keyClick(view, ch);
        auto* field = root->findChild<QQuickItem*>("intervalField");
        ASSERT_TRUE(field && field->hasActiveFocus());
        EXPECT_EQ(field->property("text").toString().toLower(), QString::fromLatin1(token));
        QTest::keyClick(view, Qt::Key_Return);
        ASSERT_TRUE(until([&] { return !field->hasActiveFocus() && root->hasActiveFocus(); }));
        EXPECT_EQ(model->liveInterval(), selected);
        EXPECT_EQ(Peer::series(*window), series);
    };
    ASSERT_NO_FATAL_FAILURE(type("100t", "100T", tickKey));
    ASSERT_NO_FATAL_FAILURE(type("1 btc", "1 BTC", key));
    ASSERT_NO_FATAL_FAILURE(type("5m", "", btc));
    EXPECT_EQ(model->timeframeMs(), 300'000);
    ASSERT_NO_FATAL_FAILURE(type("1btc", "1 BTC", key));
    ASSERT_NO_FATAL_FAILURE(type("1", "", btc)); // a bare digit is a minute
    EXPECT_EQ(model->timeframeMs(), 60'000);
    EXPECT_EQ(source->subscriptions, QStringList{btc});
    EXPECT_TRUE(source->releases.empty());
    dock->hide();
}
} // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", qEnvironmentVariableIntValue("SENTINEL_LIVE_VOLUME_COCOA") == 1 ? "cocoa" : "offscreen");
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

#include "test_live_volume_chart.moc"
