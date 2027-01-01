// The weekday time axis of daily stock charts: the projection (chart::WeekdayAxis), when it applies
// and how the stored view moves on and off it (chart::TimeAxisPolicy), and the placement, fit and
// command policies that count in it. Chart core + QtCore only. The candles are made up; the dates
// and clock changes are New York's.
#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include <QDateTime>
#include <QTimeZone>
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <set>
#include <vector>

namespace {
using chart::WeekdayAxis;
constexpr int64_t kHour = 3'600'000, kDay = 24 * kHour;

int64_t newYork(QDate date, QTime time = {0, 0}) {
    static const QTimeZone zone("America/New_York");
    return QDateTime(date, time, zone).toMSecsSinceEpoch();
}
int64_t newYork(int y, int m, int d, int hour = 0) { return newYork(QDate(y, m, d), QTime(hour, 0)); }
const WeekdayAxis& axis() { return *WeekdayAxis::newYork(); }
double at(int64_t ms) { return axis().toAxis(double(ms)); }
} // namespace

TEST(WeekdayAxis, FridayMeetsMondayAndAHolidayKeepsItsSlot) {
    ASSERT_TRUE(WeekdayAxis::newYork());
    const auto friday = newYork(2026, 12, 18), monday = newYork(2026, 12, 21);
    EXPECT_EQ(at(friday + kDay), at(monday)) << "one shared edge";
    EXPECT_EQ(at(monday) - at(friday), kDay);
    EXPECT_EQ(at(newYork(2026, 12, 28)) - at(newYork(2026, 12, 24)), 2 * kDay) << "Christmas is an empty Friday";
    EXPECT_EQ(at(newYork(2026, 11, 27)) - at(newYork(2026, 11, 25)), 2 * kDay) << "Thanksgiving is an empty Thursday";
    for (const int hour : {0, 1, 12, 23})
        for (const int day : {19, 20}) EXPECT_EQ(at(newYork(2026, 12, day, hour)), at(monday)) << day << " " << hour;
    EXPECT_EQ(at(friday + 23 * kHour), at(friday) + 23 * kHour);
}

TEST(WeekdayAxis, ClockChangeWeekendsDoNotBendTheirNeighbours) {
    // Friday and Monday around the 2026 changes are 71 and 73 real hours apart.
    const auto spring = newYork(2026, 3, 9) - newYork(2026, 3, 6), fall = newYork(2026, 11, 2) - newYork(2026, 10, 30);
    ASSERT_EQ(spring, 71 * kHour);
    ASSERT_EQ(fall, 73 * kHour);
    EXPECT_EQ(at(newYork(2026, 3, 9)) - at(newYork(2026, 3, 6)), kDay);
    EXPECT_EQ(at(newYork(2026, 11, 2)) - at(newYork(2026, 10, 30)), kDay);
}

// To 2036: some platforms' zone data has no clock changes after 2037.
TEST(WeekdayAxis, EveryWeekdaySince1970IsOneWholeColumnAndComesBack) {
    int64_t slot = std::llround(at(newYork(1970, 1, 1)) / kDay);
    for (QDate date(1970, 1, 1); date < QDate(2037, 1, 1); date = date.addDays(1)) {
        if (date.dayOfWeek() > 5) continue;
        const auto start = newYork(date);
        const auto position = double(slot++) * kDay;
        ASSERT_EQ(at(start), position) << date.toString(Qt::ISODate).toStdString();
        ASSERT_EQ(axis().fromAxis(position), double(start));
        ASSERT_EQ(axis().fromAxis(position + 15.5 * kHour), double(start) + 15.5 * kHour);
        ASSERT_EQ(axis().windowEnd(position + kDay), double(start + kDay)) << "a day ends at its own midnight";
        ASSERT_TRUE(axis().holdsDay(start, start + kDay));
    }
}

TEST(WeekdayAxis, APositionSurvivesTheTripThroughRealTimeInAndBeyondTheTable) {
    for (const double base : {-4e12, -1.5e11, 0., 9e11, 1.7e12, 3.1e12, 9e12})
        for (int i = -40; i <= 40; ++i) for (const double part : {0., 1., 3.6e6, 43'200'000.25, 86'399'999.}) {
            const double position = std::floor(base / kDay) * kDay + i * double(kDay) + part;
            EXPECT_NEAR(axis().toAxis(axis().fromAxis(position)), position, 0.01);
            EXPECT_NEAR(axis().toAxis(axis().windowEnd(position)), position, 0.01);
        }
}

TEST(WeekdayAxis, ASeamEndsOnSaturdayAndStartsOnMonday) {
    const auto saturday = newYork(2026, 12, 19), monday = newYork(2026, 12, 21);
    const double seam = at(monday);
    for (const double rounding : {0., 2e-4, -2e-4}) { // a raster camera's own error
        EXPECT_EQ(axis().windowEnd(seam + rounding), double(saturday)) << rounding;
        EXPECT_EQ(axis().windowStart(seam + rounding), double(monday)) << rounding;
    }
    EXPECT_EQ(axis().windowEnd(seam + 1), double(monday + 1));
    EXPECT_EQ(axis().windowStart(seam - 1), double(saturday - 1));
    const double tuesday = at(newYork(2026, 12, 22));
    EXPECT_EQ(axis().windowEnd(tuesday), axis().windowStart(tuesday)) << "midnight between weekdays has one date";
}

TEST(WeekdayAxis, OnlyAWholeWeekdayCandleIsHeld) {
    const auto friday = newYork(2026, 12, 18);
    EXPECT_TRUE(axis().holdsDay(friday, friday + kDay));
    EXPECT_TRUE(axis().holdsDay(friday, friday + 16 * kHour)) << "a forming day may end early";
    EXPECT_FALSE(axis().holdsDay(friday + kDay, friday + 2 * kDay)) << "Saturday";
    EXPECT_FALSE(axis().holdsDay(newYork(2026, 11, 1), newYork(2026, 11, 2))) << "a 25 hour Sunday";
    EXPECT_FALSE(axis().holdsDay(friday + 1, friday + kDay)) << "off midnight";
    EXPECT_FALSE(axis().holdsDay(friday - 5 * kHour, friday)) << "UTC midnight";
    EXPECT_FALSE(axis().holdsDay(friday, friday + kDay + 1)) << "longer than its day";
    EXPECT_FALSE(axis().holdsDay(friday, friday));
    EXPECT_FALSE(axis().holdsDay(newYork(1969, 12, 31), newYork(1970, 1, 1)));
    EXPECT_FALSE(axis().holdsDay(newYork(2100, 1, 4), newYork(2100, 1, 5)));
}

namespace {
struct Environment final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    std::vector<heatmap::gpu::ViewWindow> sent;
    bool attached() const override { return true; }
    chart::SurfaceFacts surface() const override { return {800, 400, 1}; }
    double drawnTick() const override { return 1; }
    double priceScale() const override { return 1; }
    bool priceScaleCurrent() const override { return true; }
    chart::SpanLimits limits() const override { return {}; }
    int64_t liveAnchorMs() const override { return 0; }
    int64_t liveOpenEndMs() const override { return 0; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override { return 100; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 1; }
    void setView(const heatmap::gpu::ViewWindow& view, bool) override { sent.push_back(view); }
};
struct Candles final : chart::ICandleSource {
    std::vector<chart::CandleBar> bars;
    void add(int64_t start, int64_t end, double low = 90, double high = 110) {
        chart::CandleBar bar;
        bar.timeStartMs = start;
        bar.timeEndMs = end;
        bar.open = bar.low = low;
        bar.close = bar.high = high;
        bar.volume = 1;
        bars.push_back(bar);
    }
    void visibleBars(const QString&, int64_t, int64_t start, int64_t end, std::vector<chart::CandleBar>& out) const override {
        out.clear();
        for (const auto& bar : bars) if (bar.timeStartMs >= start && bar.timeStartMs <= end) out.push_back(bar);
    }
    int64_t oldestTimeMs(const QString&, int64_t) const override { return bars.empty() ? 0 : bars.front().timeStartMs; }
    bool newestBar(const QString&, int64_t, chart::CandleBar& out) const override {
        if (!bars.empty()) out = bars.back();
        return !bars.empty();
    }
};

struct DailyStock : testing::Test {
    using Window = std::pair<qint64, qint64>;
    Environment env;
    Candles candles;
    chart::PublishedFrame published;
    chart::ChartViewController c{env, env, env, published};
    GridViewState& view = *c.viewPtr();
    void SetUp() override {
        ASSERT_TRUE(WeekdayAxis::newYork());
        view.setPriceFit([this](qint64 start, qint64 end, double& lo, double& hi) {
            return c.priceFitter().autoPriceFit(start, end, lo, hi);
        });
        view.setPanShift([this](QPointF drag, qint64& time, double& price) { return c.camera().panShift(drag, time, price); });
        view.setViewportSize(800, 400);
        view.setAutoPriceScale(false);
        c.setCandleSource(&candles);
        c.session().timeframeMs = kDay;
        c.session().timeframeChosen = true;
        c.flags().markPriceKnown();
    }
    // Every New York weekday of [from, to] except Christmas and Thanksgiving 2026.
    void fill(QDate from, QDate to) {
        const std::set<QDate> closed{{2026, 11, 26}, {2026, 12, 25}};
        for (auto date = from; date <= to; date = date.addDays(1))
            if (date.dayOfWeek() <= 5 && !closed.contains(date)) candles.add(newYork(date), newYork(date.addDays(1)));
    }
    void select(const QString& symbol) {
        c.leaveSymbol();
        c.session().setSymbol(symbol);
        c.symbolSwitched();
    }
    void page() { c.candlesDirty(c.session().symbol, c.session().timeframeMs, 0, 4102444800000LL); }
    // AAPL's autumn, placed on [Dec 7, Jan 1): 19 weekdays.
    void showDecember() {
        fill({2026, 1, 2}, {2026, 12, 30});
        select("EQ:AAPL");
        page();
        view.enableAutoScroll(false);
        c.commands().setViewport(newYork(2026, 12, 7), newYork(2027, 1, 1), 50, 150);
        ASSERT_TRUE(c.session().weekdays);
    }
    Window dates() const { const auto s = c.snapshot(); return {s.start, s.end}; }
    int candlesInView() const {
        const auto shown = dates();
        return int(std::count_if(candles.bars.begin(), candles.bars.end(), [&](const auto& bar) {
            return bar.timeStartMs >= shown.first && bar.timeEndMs <= shown.second;
        }));
    }
    qint64 span() const { return view.getVisibleTimeEnd() - view.getVisibleTimeStart(); }
};
} // namespace

TEST_F(DailyStock, TheViewCountsWeekdaysAndReportsRealDates) {
    showDecember();
    EXPECT_EQ(span(), 19 * kDay);
    EXPECT_EQ(dates(), Window(newYork(2026, 12, 7), newYork(2027, 1, 1)));
    EXPECT_EQ(c.snapshot().axisSpanMs, 19 * kDay);
    ASSERT_FALSE(env.sent.empty());
    EXPECT_EQ(env.sent.back().timeLoMs, double(newYork(2026, 12, 7))) << "no weekday ms outside the chart";
    EXPECT_EQ(env.sent.back().timeHiMs, double(newYork(2027, 1, 1)));
}

TEST_F(DailyStock, OnlyDailyStocksLeaveElapsedTime) {
    struct Case { const char* symbol; int64_t tf; bool weekdays; };
    for (const auto& [symbol, tf, weekdays] : {Case{"EQ:AAPL", kDay, true}, Case{"BTC-USD", kDay, false},
             Case{"EQ:AAPL", 900'000, false}, Case{"EQ:AAPL", 4 * kHour, false}, Case{"EQ:AAPL", 7 * kDay, false},
             Case{"EQ:AAPL", 30 * kDay, false}, Case{"TICK:BTC-USD", kDay, false}}) {
        SCOPED_TRACE(testing::Message() << symbol << " " << tf);
        select(symbol);
        c.setTimeframe(tf);
        page();
        EXPECT_EQ(c.session().weekdays != nullptr, weekdays);
    }
}

TEST_F(DailyStock, SelectionsNeverReadTheOtherAxisAndKeepTheirColumns) {
    showDecember();
    const auto inThisDecade = [&](const char* stage) {
        const auto [start, end] = dates();
        EXPECT_GT(start, newYork(2025, 1, 1)) << stage;
        EXPECT_LT(end, newYork(2029, 1, 1)) << stage;
        if (!c.session().weekdays) EXPECT_EQ(Window(view.getVisibleTimeStart(), view.getVisibleTimeEnd()), dates()) << stage;
    };
    QObject::connect(&view, &GridViewState::viewportChanged, &view, [&] { inThisDecade("every published view"); });
    env.sent.clear();
    c.zoom().zoomClicks(1, 400, 200, true, false); // a glide in flight
    ASSERT_TRUE(c.glide().time.active);
    c.advanceFrame(40);
    select("BTC-USD"); // the interval stays 1D
    EXPECT_FALSE(c.glide().time.active);
    EXPECT_EQ(c.session().weekdays, nullptr);
    inThisDecade("BTC");
    const auto columns = span();
    select("EQ:AAPL");
    EXPECT_TRUE(c.session().weekdays);
    EXPECT_EQ(span(), columns);
    c.setTimeframe(4 * kHour);
    EXPECT_EQ(c.session().weekdays, nullptr);
    EXPECT_EQ(span() / (4 * kHour), columns / kDay) << "the same columns";
    inThisDecade("4h");
    c.setTimeframe(kDay);
    EXPECT_TRUE(c.session().weekdays);
    EXPECT_NEAR(double(span()), double(columns), 6) << "whole ms of a sixth";
    c.setTimeframe(7 * kDay);
    EXPECT_EQ(c.session().weekdays, nullptr);
    for (const auto& sent : env.sent) {
        EXPECT_GT(sent.timeLoMs, double(newYork(2024, 1, 1)));
        EXPECT_LT(sent.timeHiMs, double(newYork(2030, 1, 1)));
    }
}

TEST_F(DailyStock, ADragIsCommittedBeforeTheAxisChangesUnderIt) {
    showDecember();
    c.commands().beginPanAt(400, 200);
    c.commands().updatePanAt(400 + 2 * 800 / 19, 200); // two columns back
    const auto dragged = view.displayedTimeWindow();
    const auto shown = c.realWindow(dragged);
    c.timeAxis().setSkipWeekends(false);
    EXPECT_FALSE(view.isDragging());
    EXPECT_EQ(dates(), shown);
    c.commands().endPanAt(); // the router's own release comes later
    EXPECT_EQ(dates(), shown);
}

TEST_F(DailyStock, TogglingKeepsTheDatesThePricesAndTheDetachment) {
    showDecember();
    const auto window = dates();
    const auto version = view.getViewportVersion();
    int changes = 0;
    QObject::connect(&c, &chart::ChartViewController::timeAxisChanged, &c, [&] { ++changes; });
    c.timeAxis().setSkipWeekends(false);
    EXPECT_EQ(c.session().weekdays, nullptr);
    EXPECT_EQ(dates(), window);
    EXPECT_EQ(Window(view.getVisibleTimeStart(), view.getVisibleTimeEnd()), window) << "elapsed epoch ms";
    EXPECT_EQ(view.getViewportVersion(), version + 1) << "one viewport change";
    c.timeAxis().setSkipWeekends(false);
    EXPECT_EQ(changes, 1);
    c.timeAxis().setSkipWeekends(true);
    EXPECT_EQ(dates(), window);
    EXPECT_EQ(span(), 19 * kDay);
    EXPECT_EQ(view.getMinPrice(), 50);
    EXPECT_EQ(view.getMaxPrice(), 150);
    EXPECT_FALSE(view.isAutoScrollEnabled());
    EXPECT_EQ(changes, 2);
}

namespace {
// 94 columns on 800 px are 8.51 px each: drawn 9 px wide afresh, but 8 px coming from 8 px columns.
struct DailyStockColumns : DailyStock {
    int64_t from = newYork(2026, 6, 1); // a Monday
    void frame() { published.setStep(c.camera().restCameraNow(false).step()); } // what drawing one leaves
    int colPx() const { return c.camera().restCameraNow(false).colPx; }
    std::pair<double, double> drawn() const { return c.camera().rasterCameraNow().drawnEpochWindow(); }
    void open(bool weekdays) {
        fill({2026, 1, 2}, {2026, 12, 30});
        for (auto& bar : candles.bars) if (bar.timeStartMs == from) bar.high = 300; // in view at 8 px, out at 9
        select("EQ:AAPL");
        page();
        view.enableAutoScroll(false);
        c.timeAxis().setSkipWeekends(weekdays);
        c.commands().setViewport(from, weekdays ? newYork(2026, 10, 9) : from + 94 * kDay, 50, 150);
        ASSERT_EQ(span(), 94 * kDay);
        hold();
    }
    void hold() {
        auto step = published.step();
        step.colPx = 8;
        published.setStep(step);
        ASSERT_EQ(colPx(), 8);
        frame();
    }
    void toggle() {
        c.timeAxis().setSkipWeekends(!c.session().weekdays);
        frame();
    }
};
} // namespace

TEST_F(DailyStockColumns, ARoundTripRestoresTheColumnsEdgesAndPriceFitFromEitherAxis) {
    for (const bool weekdays : {true, false}) for (const bool automatic : {false, true}) {
        SCOPED_TRACE(testing::Message() << (weekdays ? "weekdays" : "elapsed") << (automatic ? " auto" : " manual"));
        candles.bars.clear();
        ASSERT_NO_FATAL_FAILURE(open(weekdays));
        if (automatic) {
            c.commands().setAutoPriceScale(true);
            ASSERT_GT(view.getMaxPrice(), 290) << "the fit counts the candle at the edge";
            frame();
        }
        const auto window = dates();
        const auto picture = drawn();
        const std::pair prices{view.getMinPrice(), view.getMaxPrice()};
        for (int trip = 0; trip < 3; ++trip) {
            toggle();
            ASSERT_EQ(c.session().weekdays != nullptr, !weekdays);
            EXPECT_NE(colPx(), 8);
            toggle();
            EXPECT_EQ(colPx(), 8);
            EXPECT_EQ(dates(), window);
            EXPECT_EQ(drawn(), picture);
            EXPECT_EQ((std::pair{view.getMinPrice(), view.getMaxPrice()}), prices);
        }
        // Two switches before any frame.
        c.timeAxis().setSkipWeekends(!weekdays);
        c.timeAxis().setSkipWeekends(weekdays);
        EXPECT_EQ(drawn(), picture);
        EXPECT_EQ((std::pair{view.getMinPrice(), view.getMaxPrice()}), prices);
        view.setAutoPriceScale(false);
    }
}

TEST_F(DailyStockColumns, AnElapsedViewThatStartsInAWeekendComesBackToIt) {
    ASSERT_NO_FATAL_FAILURE(open(false));
    const Window window(newYork(2026, 7, 11, 14), newYork(2026, 9, 6, 9)); // Saturday to Sunday
    c.commands().setViewport(window.first, window.second, 50, 150);
    frame();
    const auto picture = drawn();
    toggle();
    EXPECT_EQ(dates(), Window(newYork(2026, 7, 13), newYork(2026, 9, 5)));
    toggle();
    EXPECT_EQ(dates(), window);
    EXPECT_EQ(drawn(), picture);
}

TEST_F(DailyStockColumns, AMovedViewOrAnotherSelectionForgetsTheOldColumns) {
    ASSERT_NO_FATAL_FAILURE(open(true));
    const auto window = dates();
    // A view moved on the other axis is a new one.
    toggle();
    const Window later(newYork(2026, 6, 2), newYork(2026, 10, 10)); // 94 other weekdays
    ASSERT_NE(later, window);
    c.commands().setViewport(later.first, later.second, 50, 150);
    frame();
    toggle();
    EXPECT_EQ(dates(), later);
    EXPECT_EQ(span(), 94 * kDay);
    EXPECT_EQ(colPx(), 9);
    // The same dates of another symbol, and of the same one after another interval.
    for (const bool interval : {false, true}) {
        SCOPED_TRACE(interval ? "interval" : "symbol");
        c.commands().setViewport(window.first, window.second, 50, 150);
        ASSERT_NO_FATAL_FAILURE(hold());
        toggle();
        if (interval) {
            c.setTimeframe(4 * kHour);
            frame();
            c.setTimeframe(kDay);
        } else {
            select("EQ:MSFT");
        }
        frame();
        ASSERT_EQ(dates(), window);
        toggle();
        EXPECT_EQ(dates(), window);
        EXPECT_EQ(colPx(), 9);
    }
}

TEST_F(DailyStock, AFollowingViewStaysAtTheLiveEdgeThroughAToggle) {
    showDecember();
    c.livePlacement().enableAutoScroll(true);
    const auto newest = candles.bars.back();
    const auto follows = [&](const char* stage) {
        EXPECT_TRUE(view.isAutoScrollEnabled()) << stage;
        EXPECT_GT(dates().second, newest.timeEndMs) << stage;
        EXPECT_LT(dates().first, newest.timeStartMs) << stage;
    };
    follows("weekdays");
    const auto window = dates();
    c.timeAxis().setSkipWeekends(false);
    follows("elapsed");
    c.timeAxis().setSkipWeekends(true);
    EXPECT_EQ(dates(), window);
    // The widest weekday view covers more dates than an elapsed one can. The live edge stays.
    view.setMaxTimeSpan(200.0 * kDay);
    c.commands().setViewport(newYork(2026, 4, 1), window.second, 50, 150);
    view.enableAutoScroll(true);
    ASSERT_GT(dates().second - dates().first, 200 * kDay);
    const auto end = dates().second;
    c.timeAxis().setSkipWeekends(false);
    EXPECT_EQ(dates(), Window(end - 200 * kDay, end));
}

TEST_F(DailyStock, OneOddCandlePutsTheWholeSeriesOnElapsedTimeUntilItIsGone) {
    showDecember();
    const auto good = candles.bars;
    const auto window = dates();
    const auto friday = newYork(2026, 12, 18);
    const std::pair<int64_t, int64_t> odd[]{{friday + kDay, friday + 2 * kDay}, {friday + 5 * kHour, friday + kDay},
                                            {newYork(1960, 1, 4), newYork(1960, 1, 5)}};
    for (const auto& [start, end] : odd) {
        SCOPED_TRACE(start);
        candles.bars = good;
        candles.add(start, end);
        page();
        EXPECT_EQ(c.session().weekdays, nullptr);
        EXPECT_EQ(dates(), window) << "the view keeps its dates";
        candles.bars = good;
        page(); // a corrected page
        EXPECT_TRUE(c.session().weekdays);
        EXPECT_EQ(dates(), window);
    }
    candles.bars.clear();
    page();
    EXPECT_TRUE(c.session().weekdays) << "a chart without candles";
    EXPECT_EQ(dates(), window);
}

TEST_F(DailyStock, AWeekendOnlyRequestShowsTheWeekdayOnEachSideAndIsStable) {
    showDecember();
    const auto request = [&](qint64 start, qint64 end) {
        chart::ViewportRequest r;
        r.startMs = start;
        r.endMs = end;
        EXPECT_TRUE(c.applyViewportRequest(r).isEmpty());
        EXPECT_TRUE(c.camera().rasterCameraNow().valid);
        return dates();
    };
    const Window around(newYork(2026, 12, 18), newYork(2026, 12, 22));
    EXPECT_EQ(request(newYork(2026, 12, 19), newYork(2026, 12, 21)), around);
    EXPECT_EQ(request(newYork(2026, 12, 19, 5), newYork(2026, 12, 20, 5)), around);
    const auto version = view.getViewportVersion();
    EXPECT_EQ(request(around.first, around.second), around);
    EXPECT_EQ(view.getViewportVersion(), version) << "what was read back changes nothing";
    EXPECT_EQ(request(newYork(2026, 12, 19), newYork(2026, 12, 23)), Window(newYork(2026, 12, 21), newYork(2026, 12, 23)));
    EXPECT_EQ(request(newYork(2026, 12, 16), newYork(2026, 12, 20)), Window(newYork(2026, 12, 16), newYork(2026, 12, 19)));
    c.commands().setViewport(newYork(2026, 12, 19), newYork(2026, 12, 20), 50, 150);
    EXPECT_EQ(dates(), around) << "the QML entry";
}

TEST_F(DailyStock, PlacementAndFitCountWeekdays) {
    showDecember();
    view.setAutoPriceScale(true);
    ASSERT_TRUE(c.commands().fitRecentCandles());
    EXPECT_NEAR(candlesInView(), 100, 1);
    const auto newestEnd = at(candles.bars.back().timeEndMs);
    EXPECT_NEAR(view.getVisibleTimeEnd() - newestEnd, std::max<double>(kDay, span() * 0.08), 1);
    // The next session's candle after the holiday moves a following view by its one slot.
    c.livePlacement().enableAutoScroll(true);
    const auto followed = view.getVisibleTimeEnd();
    candles.add(newYork(2026, 12, 31), newYork(2027, 1, 1));
    page();
    EXPECT_EQ(view.getVisibleTimeEnd() - followed, kDay);
    candles.add(newYork(2027, 1, 4), newYork(2027, 1, 5)); // Friday is New Year's Day
    page();
    EXPECT_EQ(view.getVisibleTimeEnd() - followed, 3 * kDay) << "the holiday keeps a slot, the weekend has none";
}

TEST_F(DailyStock, TheRecentFitReachesAsFarBackAsTheWidestWeekdayView) {
    fill({2026, 1, 2}, {2026, 12, 30});
    select("EQ:AAPL");
    page();
    c.commands().setViewport(newYork(2026, 12, 7), newYork(2027, 1, 1), 50, 150);
    view.setMaxTimeSpan(110.0 * kDay); // 154 elapsed days
    ASSERT_TRUE(c.commands().fitRecentCandles());
    EXPECT_NEAR(candlesInView(), 100, 1);
}

TEST_F(DailyStock, PricesFitExactlyTheCandlesDrawnAtASeam) {
    fill({2026, 12, 1}, {2026, 12, 31});
    for (auto& bar : candles.bars) {
        if (bar.timeStartMs == newYork(2026, 12, 11)) bar.high = 900; // the Friday before
        if (bar.timeStartMs == newYork(2026, 12, 21)) bar.low = 1;    // the Monday after
    }
    select("EQ:AAPL");
    page();
    c.commands().setViewport(newYork(2026, 12, 14), newYork(2026, 12, 19), 50, 150);
    view.setRasterAnchor(0, 0.5);
    ASSERT_EQ(dates(), Window(newYork(2026, 12, 14), newYork(2026, 12, 19)));
    const auto fit = c.priceFitter().gpuFitPriceWindow(view.getVisibleTimeStart(), view.getVisibleTimeEnd(), true);
    ASSERT_TRUE(fit);
    EXPECT_GT(fit->first, 80);
    EXPECT_LT(fit->second, 120);
}

TEST_F(DailyStock, AKeyTapMovesOneWeekdayAcrossTheWeekend) {
    showDecember();
    c.keyboardPan().setOwnsKeys([] { return true; });
    c.commands().setViewport(newYork(2026, 12, 18), newYork(2027, 1, 15), 50, 150); // 20 columns of 40 px
    ASSERT_EQ(span(), 20 * kDay);
    ASSERT_TRUE(c.keyboardPan().press(Qt::Key_D, Qt::ShiftModifier, false));
    c.keyboardPan().stop();
    EXPECT_EQ(dates().first, newYork(2026, 12, 21));
    EXPECT_EQ(dates().second, newYork(2027, 1, 16)) << "Friday's end, not Monday's start";
    ASSERT_TRUE(c.keyboardPan().press(Qt::Key_A, Qt::ShiftModifier, false));
    c.keyboardPan().stop();
    EXPECT_EQ(dates(), Window(newYork(2026, 12, 18), newYork(2027, 1, 15)));
}
