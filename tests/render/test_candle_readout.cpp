// The hovered candle's readout and the bar countdown, on made-up candles with injected time.
#include "chart/core/BarCountdown.hpp"
#include "chart/core/LiveTickPolicy.hpp"
#include "chart/core/CandleReadout.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "chart/shell/CandleBufferSource.hpp"
#include <gtest/gtest.h>
#include <limits>

namespace {
using namespace chart;
using candle_readout::State;
constexpr int64_t kMin = 60'000, kT0 = 1'700'000'040'000; // a minute boundary
const QString kBtc = QStringLiteral("BTC-USD");

CandleBar bar(int64_t start, double open, double high, double low, double close, double volume, int64_t length = kMin) {
    CandleBar b;
    b.timeStartMs = start; b.timeEndMs = start + length;
    b.open = open; b.high = high; b.low = low; b.close = close; b.volume = volume;
    return b;
}
std::string change(double open, double close, int* sign = nullptr) {
    int direction = 9;
    const auto text = candle_readout::formatChange(open, close, direction).toStdString();
    if (sign) *sign = direction;
    return text;
}
std::string price(double value, double rowTick, sentinel::PriceDisplayUnit unit = {}) {
    return candle_readout::formatPrice(value, candle_readout::priceStep(rowTick, value, unit), unit).toStdString();
}

// Minutes 0, 1, 3 (2: proven, no trades), nothing known about 4 to 6, then 7 and the live 8.
struct Candles : testing::Test {
    CandleSeriesBuffer buffer;
    CandleBufferSource source;
    std::vector<CandleBar> scratch;
    void SetUp() override {
        source.setBuffer(&buffer);
        buffer.applyHistory(kBtc, kMin, {bar(kT0, 1, 2, 1, 2, 1), bar(kT0 + kMin, 2, 3, 2, 3, 1), bar(kT0 + 3 * kMin, 4, 5, 4, 5, 1)},
                            kT0, kT0 + 4 * kMin);
        buffer.applyHistory(kBtc, kMin, {bar(kT0 + 7 * kMin, 8, 9, 8, 9, 1)}, kT0 + 7 * kMin, kT0 + 8 * kMin);
        live(1, 9);
    }
    void live(int64_t seq, double close, bool closed = false) {
        auto b = bar(kT0 + 8 * kMin, 9, 20, 1, close, 1);
        buffer.applyUpdate(kBtc, kMin, b, seq, closed);
    }
    candle_readout::Reading at(double ms) { return candle_readout::read(&source, kBtc, kMin, ms, scratch, kT0 + 8 * kMin + 200); }
};
} // namespace

TEST_F(Candles, ACandleHoldsItsStartAndNotItsEnd) {
    EXPECT_EQ(at(double(kT0)).bar.timeStartMs, kT0);
    EXPECT_EQ(at(double(kT0 + kMin) - 0.25).bar.timeStartMs, kT0);
    EXPECT_EQ(at(double(kT0 + kMin)).bar.timeStartMs, kT0 + kMin) << "the shared edge belongs to the next candle";
    EXPECT_EQ(at(double(kT0) - 0.25).state, State::Unknown) << "before the first candle";
}

TEST_F(Candles, ATimeWithoutACandleNeverBorrowsANeighbour) {
    EXPECT_EQ(at(double(kT0 + 2 * kMin)).state, State::Quiet);
    EXPECT_EQ(at(double(kT0 + 3 * kMin) - 1).state, State::Quiet);
    for (int m = 4; m < 7; ++m) EXPECT_EQ(at(double(kT0 + m * kMin + 5)).state, State::Unknown) << m;
    EXPECT_EQ(at(double(kT0 + 9 * kMin) - 1).state, State::Bar) << "the forming candle to its end";
    EXPECT_EQ(at(double(kT0 + 9 * kMin)).state, State::Future);
    EXPECT_EQ(at(std::numeric_limits<double>::quiet_NaN()).state, State::Unknown);
    EXPECT_EQ(candle_readout::read(&source, "ETH-USD", kMin, double(kT0), scratch, kT0 + 8 * kMin + 200).state, State::Unknown);
    EXPECT_EQ(candle_readout::read(&source, kBtc, 5 * kMin, double(kT0), scratch, kT0 + 8 * kMin + 200).state, State::Unknown);
    EXPECT_EQ(candle_readout::read(nullptr, kBtc, kMin, double(kT0), scratch, kT0 + 8 * kMin + 200).state, State::Unknown);
}

TEST_F(Candles, AFormingCandleIsReadAgainAtTheSameTime) {
    const double still = double(kT0 + 8 * kMin + 100);
    EXPECT_EQ(at(still).bar.close, 9);
    live(2, 11);
    EXPECT_EQ(at(still).bar.close, 11);
}

TEST_F(Candles, TheGuideTakesOnlyARealTradedCandle) {
    const auto guide = [&](const QString& symbol, int64_t tf, double ms) {
        return candle_readout::guideBar(&source, symbol, tf, ms, scratch);
    };
    const crosshair::Bar first{kT0, kT0 + kMin, kMin}, none;
    EXPECT_EQ(guide(kBtc, kMin, double(kT0)), first);
    EXPECT_EQ(guide(kBtc, kMin, double(kT0 + kMin) - 0.25), first);
    EXPECT_EQ(guide(kBtc, kMin, double(kT0 + kMin)).startMs, kT0 + kMin);
    EXPECT_EQ(guide(kBtc, kMin, double(kT0 + 2 * kMin)), none) << "quiet";
    EXPECT_EQ(guide(kBtc, kMin, double(kT0 + 5 * kMin)), none) << "unknown";
    EXPECT_EQ(guide(kBtc, kMin, double(kT0 + 8 * kMin + 5)).startMs, kT0 + 8 * kMin) << "forming";
    EXPECT_EQ(guide(kBtc, kMin, double(kT0 + 9 * kMin)), none) << "the future";
    EXPECT_EQ(candle_readout::guideBar(nullptr, kBtc, kMin, double(kT0), scratch), none);
    // The server delivers a quiet minute as a flat bar with no volume. Stocks trade before
    // the open with none reported.
    buffer.applyHistory(kBtc, kMin, {bar(kT0 + 2 * kMin, 3, 3, 3, 3, 0)});
    EXPECT_EQ(at(double(kT0 + 2 * kMin)).state, State::Bar);
    EXPECT_EQ(guide(kBtc, kMin, double(kT0 + 2 * kMin)), none);
    buffer.replaceObserved("EQ:AAPL", 5 * kMin, {bar(kT0, 3, 4, 2, 3, 0, 2 * kMin)});
    EXPECT_EQ(guide("EQ:AAPL", 5 * kMin, double(kT0 + kMin)), (crosshair::Bar{kT0, kT0 + 2 * kMin, 5 * kMin}));
    EXPECT_EQ(guide("EQ:AAPL", 5 * kMin, double(kT0 + 2 * kMin)), none) << "the candle's own end, not the interval's";
    buffer.replaceObserved("TICK:BTC-USD", 100'000, {bar(0, 3, 4, 2, 3, 1, 100'000)});
    EXPECT_EQ(guide("TICK:BTC-USD", 100'000, 50), none) << "positions there are not times";
}

TEST(CandleReadout, TheApprovedLine) {
    const auto t = candle_readout::format(bar(kT0, 87420, 87485, 87391, 87462, 12.84), 1, {}, candle_readout::baseUnit(kBtc));
    EXPECT_EQ(t.open, "87,420"); EXPECT_EQ(t.high, "87,485"); EXPECT_EQ(t.low, "87,391"); EXPECT_EQ(t.close, "87,462");
    EXPECT_EQ(t.change, "+0.05%"); EXPECT_EQ(t.volume, "12.84 BTC"); EXPECT_EQ(t.direction, 1);
}

TEST(CandleReadout, ChangeIsSignedAgainstTheOpenAndZeroHasNoSign) {
    int sign = 9;
    EXPECT_EQ(change(100, 101, &sign), "+1.00%"); EXPECT_EQ(sign, 1);
    EXPECT_EQ(change(100, 99, &sign), "-1.00%"); EXPECT_EQ(sign, -1);
    EXPECT_EQ(change(100, 100, &sign), "0.00%"); EXPECT_EQ(sign, 0);
    EXPECT_EQ(change(100'000, 99'999, &sign), "0.00%") << "never -0.00%"; EXPECT_EQ(sign, 0);
    EXPECT_EQ(change(100, 2100), "+2,000.00%");
    for (const double open : {0.0, -5.0, std::numeric_limits<double>::infinity()}) EXPECT_EQ(change(open, 5), "") << open;
}

TEST(CandleReadout, PricesUseTheChartsRowsAndUnitButNeverHideAHundredthOfAPercent) {
    EXPECT_EQ(price(87420.34, 10), "87,420");
    EXPECT_EQ(price(87420.34, 0.5), "87,420.3") << "a finer row: the crosshair's decimals";
    EXPECT_EQ(price(0.12441, 0.01), "0.12441") << "a coarse row would print open and close alike";
    EXPECT_EQ(price(0.12441, 0), "0.12441") << "no row";
    EXPECT_EQ(price(0.00000504, 1e-8, {6}), "5.0400");
}

TEST(CandleReadout, VolumeKeepsSmallSizesAndShortensHugeOnes) {
    const auto volume = [](double v) { return candle_readout::formatVolume(v).toStdString(); };
    EXPECT_EQ(volume(0), "0.00");
    EXPECT_EQ(volume(0.0042), "0.0042");
    EXPECT_EQ(volume(123456.7), "123,456.70");
    EXPECT_EQ(volume(1'234'567), "1.23M");
    EXPECT_EQ(volume(-1), "");
}

TEST(CandleReadout, LabelsAndUnits) {
    using namespace candle_readout;
    EXPECT_EQ(timeframeLabel(100, false), "100ms"); EXPECT_EQ(timeframeLabel(kMin, false), "1m");
    EXPECT_EQ(timeframeLabel(14'400'000, false), "4h"); EXPECT_EQ(timeframeLabel(86'400'000, false), "1D");
    EXPECT_EQ(timeframeLabel(100'000, true), "100T");
    EXPECT_EQ(baseUnit("TICK:BTC-USD"), "BTC"); EXPECT_EQ(baseUnit("EQ:SPY"), "shares"); EXPECT_EQ(baseUnit("X"), "");
}

TEST(BarCountdown, OneWidthPerTimeframe) {
    for (const int64_t tf : {kMin, 60 * kMin, 240 * kMin, 1440 * kMin, 7 * 1440 * kMin, 30 * 1440 * kMin}) {
        const auto width = bar_countdown::format(tf / 1000, tf).size();
        for (const int64_t s : {int64_t(1), int64_t(59), int64_t(60), tf / 3000, tf / 1000 - 1})
            EXPECT_EQ(bar_countdown::format(s, tf).size(), width) << tf << " " << s;
    }
    EXPECT_EQ(bar_countdown::format(60, kMin), "01:00");
    EXPECT_EQ(bar_countdown::format(3600, 60 * kMin), "60:00");
    EXPECT_EQ(bar_countdown::format(3661, 240 * kMin), "01:01:01");
}

namespace {
struct Environment final : IChartEnvironment, ITickOracle, IHeatmapViewSink {
    bool attached() const override { return true; }
    SurfaceFacts surface() const override { return {800, 400, 1}; }
    double drawnTick() const override { return 1; }
    double priceScale() const override { return 1; }
    bool priceScaleCurrent() const override { return true; }
    SpanLimits limits() const override { return {}; }
    int64_t liveAnchorMs() const override { return kT0; }
    int64_t liveOpenEndMs() const override { return kT0; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override { return 100; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 1; }
    void setView(const heatmap::gpu::ViewWindow&, bool) override {}
};
struct Timer final : ICountdownTimer {
    bool active = false;
    int ms = 0, starts = 0;
    bool isActive() const override { return active; }
    void start(int next) override { active = true; ms = next; ++starts; }
    void stop() override { active = false; }
};
struct Countdown : Candles {
    Environment env;
    PublishedFrame published;
    ChartViewController view{env, env, env, published};
    BarCountdown countdown;
    Timer* timer = new Timer;
    int64_t now = kT0 + 8 * kMin + 10'200;
    int redraws = 0;
    void SetUp() override {
        Candles::SetUp();
        view.session().setSymbol(kBtc);
        view.session().timeframeMs = kMin;
        view.setCandleSource(&source);
        countdown.setClock([this] { return now; });
        countdown.setTimer(std::unique_ptr<ICountdownTimer>(timer));
        countdown.bind(view, [this] { ++redraws; });
        trade(now);
    }
    void trade(int64_t ms) { view.session().lastTradeMs = ms; countdown.refresh(); }
    void fire() { now += timer->ms; timer->active = false; countdown.refresh(); }
    std::string text() const { return countdown.text().toStdString(); }
};
} // namespace

TEST_F(Countdown, OffDoesNothingAndTheToggleShowsAndHidesAtOnce) {
    for (int i = 0; i < 100; ++i) trade(now + i);
    EXPECT_EQ(countdown.evaluations(), 0u); EXPECT_EQ(timer->starts, 0); EXPECT_EQ(redraws, 0);
    countdown.setEnabled(true);
    EXPECT_EQ(text(), "00:50"); EXPECT_EQ(redraws, 1);
    countdown.setEnabled(false);
    EXPECT_EQ(text(), ""); EXPECT_FALSE(timer->active); EXPECT_EQ(redraws, 2);
    const auto evaluated = countdown.evaluations();
    trade(now);
    EXPECT_EQ(countdown.evaluations(), evaluated);
}

TEST_F(Countdown, WakesOnceASecondOnTheSecondHoweverManyTradesArrive) {
    countdown.setEnabled(true);
    EXPECT_EQ(timer->ms, 800) << "to the end of the shown second";
    for (int i = 0; i < 50; ++i) trade(now - 50 + i);
    EXPECT_EQ(timer->starts, 1); EXPECT_EQ(redraws, 1);
    fire();
    EXPECT_EQ(text(), "00:49"); EXPECT_EQ(timer->ms, 1000); EXPECT_EQ(redraws, 2);
    fire();
    EXPECT_EQ(text(), "00:48"); EXPECT_EQ(timer->starts, 3);
}

TEST_F(Countdown, ADroppedStreamHidesItAtTheNextSecondAndANewLiveBarBringsItBack) {
    countdown.setEnabled(true);
    buffer.endLiveCoverage();
    fire();
    EXPECT_EQ(text(), ""); EXPECT_FALSE(timer->active) << "nothing to count: no timer";
    live(2, 10);
    trade(now);
    EXPECT_EQ(text(), "00:49");
}

TEST_F(Countdown, AtTheEndItHidesUntilTheNextBarAndASymbolOrTimeframeSwitchHidesItAtOnce) {
    countdown.setEnabled(true);
    now = kT0 + 9 * kMin;
    countdown.refresh();
    EXPECT_EQ(text(), "");
    buffer.applyUpdate(kBtc, kMin, bar(now, 1, 1, 1, 1, 1), 2, false);
    countdown.refresh();
    EXPECT_EQ(text(), "") << "the new bar waits for a trade inside it";
    trade(now + 5);
    EXPECT_EQ(text(), "01:00");
    view.session().timeframeMs = 5 * kMin;
    countdown.refresh();
    EXPECT_EQ(text(), "");
    view.session().timeframeMs = kMin;
    countdown.refresh();
    ASSERT_EQ(text(), "01:00");
    view.session().setSymbol("ETH-USD");
    countdown.refresh();
    EXPECT_EQ(text(), "");
}

TEST_F(Countdown, ATradeAheadOfTheLocalClockMovesItForward) {
    countdown.setEnabled(true);
    ASSERT_EQ(text(), "00:50");
    trade(now + 3000); // the local clock is three seconds slow
    EXPECT_EQ(text(), "00:47");
}

TEST_F(Candles, HiddenHundredMillisecondCarryIsQuiet) {
    auto carried = bar(kT0, 8, 8, 8, 8, 0, 100);
    buffer.applyHistory(kBtc, 100, {carried}, kT0, kT0 + 100);
    EXPECT_EQ(candle_readout::read(&source, kBtc, 100, kT0 + 50, scratch, kT0 + 8 * kMin + 200).state, State::Quiet);
    carried.volume = 0.001;
    buffer.applyUpdate(kBtc, 100, carried, 1, false);
    EXPECT_EQ(candle_readout::read(&source, kBtc, 100, kT0 + 50, scratch, kT0 + 8 * kMin + 200).state, State::Bar);
}

TEST_F(Candles, ADisconnectedOrHistoricalTailDoesNotProveTheFuture) {
    const auto after = kT0 + 9 * kMin;
    ASSERT_EQ(at(after).state, State::Future);
    buffer.endLiveCoverage();
    EXPECT_EQ(at(after).state, State::Unknown);
    buffer.applyHistory(kBtc, kMin, {}, after, after + kMin);
    EXPECT_EQ(at(after).state, State::Quiet);
    EXPECT_EQ(at(after + kMin).state, State::Unknown);
}

TEST_F(Candles, AnEmptyPageCanProveAQuietMinuteBeforeAnyBars) {
    buffer.applyHistory("ETH-USD", kMin, {}, kT0, kT0 + kMin);
    EXPECT_EQ(candle_readout::read(&source, "ETH-USD", kMin, kT0, scratch, kT0 + 8 * kMin + 200).state, State::Quiet);
    EXPECT_EQ(candle_readout::read(&source, "ETH-USD", kMin, kT0 + kMin, scratch, kT0 + 8 * kMin + 200).state, State::Unknown);
}

TEST(CandleReadout, SignedChangeKeepsThePricesItDistinguishes) {
    for (const bool up : {true, false}) {
        const double lo = 0.119996, hi = 0.120004;
        const auto t = candle_readout::format(bar(kT0, up ? lo : hi, hi, lo, up ? hi : lo, 1), .01, {}, "DOGE");
        EXPECT_EQ(t.open, up ? "0.119996" : "0.120004");
        EXPECT_EQ(t.close, up ? "0.120004" : "0.119996");
        EXPECT_EQ(t.low, "0.119996");
        EXPECT_EQ(t.high, "0.120004");
        EXPECT_EQ(t.change, up ? "+0.01%" : "-0.01%");
    }
}

TEST_F(Candles, StaleOrClosedLiveTailIsNotFuture) {
    const auto after = kT0 + 9 * kMin;
    EXPECT_EQ(candle_readout::read(&source, kBtc, kMin, after, scratch, after + 1).state, State::Unknown);
    live(2, 10, true);
    EXPECT_EQ(at(after).state, State::Unknown);
}

namespace {
using Slot = CandleSeriesBuffer::Slot;
using Issue = CandleSeriesBuffer::TickIssue;
using Coverage = sentinel::marketdata::TickCoverage;
using Range = CandleSeriesBuffer::IdRange;
constexpr auto hundred = 100'000;
Slot priced(uint64_t key, uint32_t left = 0, uint32_t right = 99) {
    const auto count = right - left + 1;
    return {key, 100, count, 0, left == 0, right == 99,
            Slot::Prices{key * 100 + left, key * 100 + right, kT0, 10001, 10003, 9999, 10002},
            123'456'789, count == 100 ? Coverage::Complete : Coverage::Incomplete};
}
struct LiveReadout : Candles {
    const QString& key = instrument::liveBtc;
    CandleSeriesBuffer::TickWindow window{Range{1000, 1399}};
    candle_readout::Reading read(int64_t position) {
        return candle_readout::read(&source, key, hundred, position, scratch, kT0);
    }
    bool publish(const std::vector<Slot>& slotsIn, bool reset = false) {
        return buffer.updateObservedTicks(100, window, slotsIn, {}, reset);
    }
};
} // namespace

TEST_F(LiveReadout, MissingIdsHaveNoPriceClockOrQuietHistory) {
    ASSERT_TRUE(publish({priced(10, 1), priced(12, 0, 98), priced(13)}, true));
    const auto left = read(10 * hundred);
    ASSERT_EQ(left.state, State::Bar);
    EXPECT_EQ(left.bar.ticks.observed, 99);
    EXPECT_EQ(left.bar.exchangeMs, kT0);
    EXPECT_EQ(left.bar.timeEndMs, 11 * hundred);
    EXPECT_DOUBLE_EQ(left.bar.volume, 1.23456789);
    EXPECT_DOUBLE_EQ(left.bar.open, 100.01);
    EXPECT_FALSE(left.bar.isClosed);
    EXPECT_EQ(candle_readout::tickNote(left.state, left.bar.ticks, hundred), "99/100 · Partial · Provisional open");
    const auto right = read(13 * hundred - 1);
    EXPECT_EQ(candle_readout::tickNote(right.state, right.bar.ticks, hundred), "99/100 · Partial · Provisional close");
    EXPECT_TRUE(read(13 * hundred).bar.isClosed);
    EXPECT_EQ(read(14 * hundred).state, State::Future);
    EXPECT_EQ(read(10 * hundred - 1).state, State::Unknown);
    buffer.applyHistory(key, hundred, {bar(11 * hundred, 1, 1, 1, 1, 1, hundred)}, 0, 20 * hundred);
    buffer.applyUpdate(key, hundred, bar(11 * hundred, 2, 2, 2, 2, 1, hundred), 1, true);
    EXPECT_EQ(buffer.coverage(key, hundred), nullptr);
    const auto missing = read(11 * hundred);
    EXPECT_EQ(missing.state, State::Missing);
    EXPECT_EQ(missing.bar.exchangeMs, 0);
    EXPECT_EQ(candle_readout::tickNote(missing.state, {}, hundred), "0/100 · Missing trades");
    EXPECT_EQ(buffer.visibleTickIssue(hundred, 11 * hundred, 12 * hundred), Issue::Missing);
    EXPECT_EQ(buffer.visibleTickIssue(hundred, 13 * hundred, 16 * hundred), Issue::None);
    EXPECT_EQ(buffer.nearestObservedId(hundred, {1000, 1100}), 1001u);
    EXPECT_FALSE(buffer.nearestObservedId(hundred, {1100, 1199}));
}

TEST_F(LiveReadout, PublicationIsAtomicAndAnOlderConflictWithdrawsThePrice) {
    ASSERT_TRUE(publish({priced(10), priced(11), priced(12), priced(13)}, true));
    const auto at = 11 * hundred;
    int calls = 0;
    State wanted = State::Conflict;
    QObject::connect(&buffer, &CandleSeriesBuffer::candlesDirty, &buffer,
                     [&](const QString& symbol, int64_t step, qint64 lo, qint64 hi) {
        EXPECT_EQ(key, symbol);
        EXPECT_EQ(step, hundred);
        EXPECT_EQ(lo, at);
        EXPECT_EQ(hi, at + hundred);
        EXPECT_EQ(read(at).state, wanted);
        ++calls;
    });
    const Slot withdrawn{11, 100, 0, 1, false, false, std::nullopt, 0, Coverage::Conflict};
    ASSERT_TRUE(publish({withdrawn}));
    EXPECT_EQ(buffer.visibleTickIssue(hundred, 10 * hundred, 14 * hundred), Issue::Conflict);
    EXPECT_EQ(read(at).bar.exchangeMs, 0);
    // A new projection can replace a previously withdrawn slot without
    // rebuilding either neighbouring candle or changing the dirty window.
    wanted = State::Bar;
    ASSERT_TRUE(publish({priced(11, 1)}));
    ASSERT_TRUE(publish({priced(11)}));
    EXPECT_EQ(calls, 3);
    EXPECT_EQ(buffer.visibleTickIssue(hundred, 0, 20 * hundred), Issue::None);
    auto broken = priced(11);
    broken.prices->high = -1;
    EXPECT_FALSE(publish({withdrawn, broken}));
    EXPECT_FALSE(publish({priced(13), priced(10)}));
    EXPECT_EQ(read(at).bar.ticks.observed, 100);
    EXPECT_EQ(calls, 3);
}

TEST_F(LiveReadout, MarksPendingBothEdgesAndForgetsWithdrawnCoverageBeforeNotification) {
    window.loadingBefore = 1000;
    window.loadingAfter = 1399;
    ASSERT_TRUE(publish({priced(10), priced(13)}, true));
    EXPECT_EQ(read(9 * hundred).state, State::Loading);
    EXPECT_EQ(read(14 * hundred).state, State::Loading);
    window.loadingBefore.reset();
    window.loadingAfter.reset();
    window.extent = Range{2000, 2099};
    const std::array<Range, 1> removals{Range{1000, 1999}};
    ASSERT_TRUE(buffer.updateObservedTicks(100, window, std::array{priced(20)}, removals, false));
    EXPECT_EQ(read(10 * hundred).state, State::Unavailable);
    EXPECT_EQ(buffer.visibleTickIssue(hundred, 9 * hundred, 12 * hundred), Issue::Unavailable);
    EXPECT_EQ(buffer.visibleTickIssue(hundred, 20 * hundred, 22 * hundred), Issue::None);
    int called = 0;
    QObject::connect(&buffer, &CandleSeriesBuffer::candlesDirty, &buffer,
                     [&](const QString&, int64_t, qint64 lo, qint64 hi) {
        EXPECT_EQ(lo, 10 * hundred);
        EXPECT_EQ(hi, 21 * hundred);
        EXPECT_FALSE(buffer.tickWindow(hundred));
        EXPECT_EQ(read(20 * hundred).state, State::Unknown);
        ++called;
    });
    buffer.clearObservedTicks();
    EXPECT_EQ(called, 1);
}

TEST_F(LiveReadout, SparseToLastRepresentableTradeAndBoundedBeforeMutation) {
    constexpr auto last = chart::live_ticks::lastId;
    window.extent = Range{1000, last};
    const auto far = priced(last / 100);
    ASSERT_TRUE(publish({priced(10), far}, true));
    EXPECT_EQ(read(int64_t(last * 1000)).bar.exchangeMs, kT0);
    EXPECT_EQ(read(int64_t(last * 500)).state, State::Missing);
    EXPECT_EQ(buffer.visibleTickIssue(hundred, 0, last * 1000), Issue::Missing);
    const std::vector<Slot> tooMany(CandleSeriesBuffer::maxObservedBars + 1, priced(11));
    EXPECT_FALSE(publish(tooMany, true));
    EXPECT_FALSE(publish({priced(last / 100 + 1)}, true));
    EXPECT_EQ(read(int64_t(last * 1000)).bar.ticks.expected, 100);
    window = {};
    ASSERT_TRUE(publish({}, true));
    EXPECT_EQ(read(10 * hundred).state, State::Unknown);
    EXPECT_EQ(buffer.oldestTimeMs(key, hundred), 0);
    CandleBar newest;
    EXPECT_FALSE(buffer.newestBar(key, hundred, newest));
    EXPECT_FALSE(buffer.updateObservedTicks(250, {}, {}, {}, true));
}

TEST_F(LiveReadout, IncrementalLimitIsCheckedBeforeAnyCoverageOrPriceIsChanged) {
    constexpr auto limit = CandleSeriesBuffer::maxObservedBars;
    window.extent = Range{1000, (10 + limit) * 100 - 1};
    std::vector<Slot> full;
    full.reserve(limit);
    for (size_t n = 0; n < limit; ++n) full.push_back(priced(10 + n));
    ASSERT_TRUE(publish(full, true));
    window.extent->last += 100;
    // A valid update before an over-cap insertion must not leak either.
    EXPECT_FALSE(publish({priced(10, 1), priced(10 + limit)}));
    EXPECT_EQ(read(10 * hundred).bar.ticks.observed, 100);
    EXPECT_EQ(read((10 + limit) * int64_t(hundred)).state, State::Future);
    ASSERT_TRUE(buffer.updateObservedTicks(100, window, std::array{priced(10 + limit)},
        std::array{Range{1000, 1099}}, false));
    EXPECT_EQ(read(10 * hundred).state, State::Unavailable);
    EXPECT_EQ(read((10 + limit) * int64_t(hundred)).bar.ticks.observed, 100);
}

TEST_F(LiveReadout, InvalidEndpointsAndEmptyExtentCannotLeakFromARejectedDelta) {
    ASSERT_TRUE(publish({priced(10)}, true));
    auto bad = priced(10, 1);
    bad.firstPresent = true;
    EXPECT_FALSE(publish({bad}));
    bad = priced(10, 1);
    ++bad.observed;
    EXPECT_FALSE(publish({bad}));
    bad = priced(10, 1);
    bad.coverage = Coverage::Conflict;
    EXPECT_FALSE(publish({bad}));
    EXPECT_FALSE(buffer.updateObservedTicks(100, {}, {}, {}, false));
    EXPECT_EQ(read(10 * hundred).bar.ticks.observed, 100);
    EXPECT_EQ(buffer.pricedTickStep(), hundred);
    buffer.clearObservedTicks();
    EXPECT_EQ(buffer.pricedTickStep(), 0);
}

TEST_F(LiveReadout, UnknownPastCannotMaskALaterKnownProblemInTheSameView) {
    window.unknownBefore = 1200;
    ASSERT_TRUE(publish({priced(10), priced(13, 1)}, true));
    EXPECT_EQ(read(11 * hundred).state, State::Unknown);
    EXPECT_EQ(read(12 * hundred).state, State::Missing);
    EXPECT_EQ(buffer.visibleTickIssue(hundred, 10 * hundred, 13 * hundred), Issue::Missing);
    EXPECT_EQ(buffer.visibleTickIssue(hundred, 11 * hundred, 13 * hundred), Issue::Missing);
    window.unknownBefore = 1400;
    ASSERT_TRUE(publish({}));
    EXPECT_EQ(buffer.visibleTickIssue(hundred, 11 * hundred, 14 * hundred), Issue::Partial);
    EXPECT_EQ(read(13 * hundred).bar.ticks.observed, 99);
}
