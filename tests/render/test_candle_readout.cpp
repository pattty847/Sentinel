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

// A stock's snapshot has no live run: only the clock tells time to come from a missing candle.
TEST_F(Candles, AStocksFutureIsPastItsNewestCandleAndTheClock) {
    const QString stock = "EQ:AAPL";
    const int64_t now = kT0 + 4 * kMin + 10;
    buffer.replaceObserved(stock, kMin, {bar(kT0, 3, 4, 2, 3, 1), bar(kT0 + 2 * kMin, 3, 4, 2, 3, 1)});
    const auto state = [&](int64_t t) { return candle_readout::read(&source, stock, kMin, double(t), scratch, now).state; };
    EXPECT_EQ(state(kT0 + 2 * kMin), State::Bar);
    EXPECT_EQ(state(kT0 + kMin), State::Unknown) << "a hole between two candles";
    EXPECT_EQ(state(kT0 + 3 * kMin), State::Unknown) << "a candle that should be there by now";
    EXPECT_EQ(state(now), State::Unknown);
    EXPECT_EQ(state(kT0 + 5 * kMin), State::Future);
    EXPECT_EQ(state(kT0 - kMin), State::Unknown);
    EXPECT_EQ(candle_readout::read(&source, "EQ:NONE", kMin, double(now + kMin), scratch, now).state, State::Unknown)
        << "nothing is loaded";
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

// The newest slot alone gives the close, and only while the stream is verified to it.
TEST_F(LiveReadout, TheLiveCloseIsTheNewestSlotsOwnOrNothing) {
    const auto close = [&](int64_t step = hundred) { return source.liveClose(key, step); };
    auto newer = priced(13, 0, 39);
    newer.coverage = Coverage::Forming;
    newer.prices->close = 10000;
    window.extent = Range{1000, 1339};
    window.stream = "live";
    ASSERT_TRUE(publish({priced(10), priced(12), newer}, true));
    EXPECT_EQ(close(), 100.0) << "the open candle's, over a gap before it";
    EXPECT_FALSE(close(10'000)) << "another interval";
    EXPECT_FALSE(source.liveClose(instrument::liveBtcVolume, chart::LiveVolumeMap::unit)) << "another series";
    EXPECT_FALSE(source.liveClose(kBtc, kMin)) << "a clock series keeps its own rule";
    window.stream = "syncing";
    ASSERT_TRUE(publish({}));
    EXPECT_FALSE(close()) << "not verified to the live edge";
    window.stream = "live";
    newer.observed = 0; newer.conflicts = 1; newer.prices.reset(); newer.volume = 0;
    newer.firstPresent = newer.lastPresent = false;
    newer.coverage = Coverage::Conflict;
    ASSERT_TRUE(publish({newer}));
    EXPECT_FALSE(close()) << "a disputed newest slot has no price, and slot 12 is not its stand-in";
    CandleBar older;
    EXPECT_TRUE(buffer.newestBar(key, hundred, older)) << "which is still drawn";
    buffer.clearObservedTicks();
    EXPECT_FALSE(close());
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

// ---- The live 1 BTC series: invented groups, the real buffer, source and readout text. ----
namespace {
using Map = chart::LiveVolumeMap;
using VolumeState = sentinel::marketdata::VolumeGroupState;
using HourState = sentinel::marketdata::VolumeHourState;
constexpr int64_t kHour = 3'600'000, kBtcSat = 100'000'000;
constexpr int64_t kMidnight = 1'577'923'200'000; // 2020-01-02T00:00:00Z

Map::Group volumeGroup(int64_t hour, uint32_t index, uint64_t firstId, uint32_t fills, int64_t satoshis,
                       VolumeState state = VolumeState::Threshold) {
    Map::Group g;
    g.hourMs = hour;
    g.index = index;
    g.fills = fills;
    g.firstId = firstId;
    g.lastId = firstId + fills - 1;
    g.firstMs = g.lastMs = hour + kHour - 500;
    g.open = 7'000'010;
    g.high = 7'000'025;
    g.low = 7'000'001;
    g.close = 7'000'020;
    g.satoshis = satoshis;
    g.state = state;
    return g;
}
Map::Hour volumeHour(int64_t hour, HourState state, uint64_t firstId, uint64_t lastId, uint32_t groups,
                     std::optional<uint64_t> verified = {}) {
    Map::Hour h;
    h.hourMs = hour;
    h.state = state;
    h.groups = groups;
    h.firstId = firstId;
    h.lastId = lastId;
    h.firstMs = hour + 1;
    h.verifiedThrough = verified;
    return h;
}
struct VolumeReadout : testing::Test {
    const QString& key = instrument::liveBtcVolume;
    const int64_t before = kMidnight - kHour; // 23:00 the day before
    CandleSeriesBuffer buffer;
    CandleBufferSource source;
    std::vector<CandleBar> scratch;
    quint64 revision = 0;
    int notices = 0;
    void SetUp() override {
        source.setBuffer(&buffer);
        QObject::connect(&buffer, &CandleSeriesBuffer::candlesDirty, &buffer,
                         [this](const QString& symbol, int64_t step, qint64, qint64) {
            notices += symbol == key && step == Map::unit;
        });
    }
    bool publish(std::initializer_list<Map::Delta> hours, bool reset = false, std::optional<uint64_t> anchor = {}) {
        const std::vector<Map::Delta> list(hours);
        return buffer.updateVolume({7, ++revision, "live", list.size(), 0, false}, list, reset, anchor);
    }
    candle_readout::Reading at(int64_t slot, double fraction = .5) {
        return candle_readout::read(&source, key, Map::unit, (double(slot) + fraction) * Map::unit, scratch, 0);
    }
    int64_t slotOf(uint64_t id) const { return buffer.volumeMap()->slotOf(id).value_or(-1); }
};
} // namespace

// volume-client-checks.md: 0.99999999 BTC forming, withdrawn by a passive hour
// change, then returned as a witnessed short close beside a 1.00000001 BTC bar.
TEST_F(VolumeReadout, AStateOnlyCorrectionChangesWhatAStationaryPointerReads) {
    const std::vector<Map::Group> forming{volumeGroup(before, 0, 11, 1, 99'999'999, VolumeState::Forming)};
    ASSERT_TRUE(publish({{volumeHour(before, HourState::Live, 11, 11, 1, 11), false, 0, 0, forming}}, true));
    const int64_t slot = slotOf(11);
    const auto open = at(slot);
    ASSERT_EQ(open.state, State::Bar);
    EXPECT_EQ(candle_readout::intervalLabel(key, Map::unit), "1 BTC"); // never "1T" or a duration
    EXPECT_EQ(candle_readout::volumeAmount(open.group->satoshis), "0.99999999 BTC");
    EXPECT_EQ(candle_readout::formatVolume(open.bar.volume), "1.00"); // the ordinary formatter would round it
    EXPECT_EQ(candle_readout::volumeNote(open), "1 trade · Forming");
    EXPECT_EQ(candle_readout::volumeTimes(open), "23:59:59.500 → 23:59:59.500 UTC");
    EXPECT_FALSE(open.bar.isClosed);
    EXPECT_EQ(open.bar.exchangeMs, kMidnight - 500);
    EXPECT_EQ(open.bar.ticks.expected, 0); // no tick coverage is claimed for a group
    EXPECT_EQ(candle_readout::format(open.bar, 0, {}, "BTC", true).close, "70,000.20");

    // Straight to the final projection in one publication: same price, amount and id.
    auto closed = forming;
    closed[0].state = VolumeState::Short;
    const std::vector<Map::Group> next{volumeGroup(kMidnight, 0, 12, 1, 100'000'001)};
    const int seen = notices;
    ASSERT_TRUE(publish({{volumeHour(before, HourState::Complete, 11, 11, 1, 11), false, 0, 0, closed},
                         {volumeHour(kMidnight, HourState::Live, 12, 12, 1, 12), false, 0, 0, next}}));
    EXPECT_GT(notices, seen);
    const auto shortClose = at(slot);
    ASSERT_EQ(shortClose.state, State::Bar);
    EXPECT_EQ(shortClose.bar.open, open.bar.open);
    EXPECT_EQ(shortClose.bar.close, open.bar.close);
    EXPECT_EQ(shortClose.bar.volume, open.bar.volume);
    EXPECT_NE(shortClose.group, open.group); // what the readout compares, beside the prices
    EXPECT_TRUE(shortClose.bar.isClosed);
    EXPECT_EQ(candle_readout::volumeNote(shortClose), "1 trade · Short · Hour ended");
    EXPECT_EQ(candle_readout::volumeTimes(shortClose), candle_readout::volumeTimes(open));
    const auto over = at(slot + 1);
    EXPECT_EQ(candle_readout::volumeAmount(over.group->satoshis), "1.00000001 BTC");
    EXPECT_EQ(candle_readout::volumeNote(over), "1 trade · Complete");
    EXPECT_EQ(candle_readout::volumeTimes(over), "00:59:59.500 → 00:59:59.500 UTC");
    EXPECT_EQ(at(slot + 2).state, State::Future);
    EXPECT_EQ(candle_readout::volumeNote(at(slot + 2)), "");
    EXPECT_EQ(candle_readout::volumeTimes(at(slot + 2)), "");
    EXPECT_EQ(at(slot - 1).state, State::Unknown);
}

TEST_F(VolumeReadout, TheLiveCloseIsTheOpenGroupsUntilItsHourIsUnconfirmed) {
    const auto close = [&] { return source.liveClose(key, Map::unit); };
    EXPECT_FALSE(close());
    std::vector<Map::Group> groups{volumeGroup(before, 0, 10, 1, kBtcSat),
                                   volumeGroup(before, 1, 11, 1, 99'999'999, VolumeState::Forming)};
    groups[1].close = 7'000'015;
    ASSERT_TRUE(publish({{volumeHour(before, HourState::Live, 10, 11, 2, 11), false, 0, 0, groups}}, true));
    EXPECT_EQ(close(), 70'000.15);
    ASSERT_TRUE(publish({{volumeHour(before, HourState::Broken, 10, 11, 1, 11), false, 0, 1, {}}}));
    ASSERT_TRUE(buffer.volumeMap()->newest());
    EXPECT_FALSE(close()) << "the closed group before the withdrawn one is not the newest price";
    buffer.clearVolume();
    EXPECT_FALSE(close());
}

TEST_F(VolumeReadout, AWithdrawnGroupLeavesNoPriceAmountOrTimeAndASeparatorSaysWhy) {
    const std::vector<Map::Group> closed{volumeGroup(before, 0, 10, 1, kBtcSat)};
    const std::vector<Map::Group> forming{volumeGroup(before, 1, 11, 1, 99'999'999, VolumeState::Forming)};
    const std::vector<Map::Group> both{closed[0], forming[0]};
    ASSERT_TRUE(publish({{volumeHour(before, HourState::Live, 10, 11, 2, 11), false, 0, 0, both}}, true));
    const int64_t slot = slotOf(11);
    ASSERT_EQ(at(slot).state, State::Bar);
    // The hour passes with no trade: the open group is withheld, not closed.
    ASSERT_TRUE(publish({{volumeHour(before, HourState::Broken, 10, 11, 1, 11), false, 0, 1, {}}}));
    const auto gone = at(slot);
    EXPECT_EQ(gone.state, State::Unavailable);
    EXPECT_FALSE(gone.group);
    EXPECT_EQ(gone.bar.close, 0);
    EXPECT_EQ(gone.bar.exchangeMs, 0);
    EXPECT_EQ(candle_readout::volumeNote(gone), "Hour's last trades not confirmed · No candle");
    EXPECT_EQ(candle_readout::volumeTimes(gone), ""); // no time is read over an unpriced slot
    CandleBar newest;
    ASSERT_TRUE(buffer.newestBar(key, Map::unit, newest));
    EXPECT_EQ(newest.timeStartMs, (slot - 1) * Map::unit); // the newest price is the closed group, not the gap
    EXPECT_EQ(buffer.pricedTickStep(), Map::unit);
    // Each kind of unpriced range names its own reason. None names a count.
    const std::vector<Map::Group> later{volumeGroup(kMidnight + kHour, 0, 40, 1, kBtcSat)};
    ASSERT_TRUE(publish({{volumeHour(before, HourState::Broken, 10, 20, 1, 10), false, 0, 1, {}},
                         {volumeHour(kMidnight + kHour, HourState::Live, 40, 40, 1, 40), false, 0, 0, later}}));
    EXPECT_EQ(candle_readout::volumeNote(at(slot)), "Missing trades · No candle");
    EXPECT_EQ(slotOf(40), slot + 1);
    ASSERT_TRUE(publish({{volumeHour(before, HourState::Complete, 10, 10, 1, 10), false, 0, 1, {}},
                         {volumeHour(kMidnight, HourState::Unproved, 11, 39, 0), false, 0, 0, {}}}));
    EXPECT_EQ(candle_readout::volumeNote(at(slot)), "Hour start not verified · No candle");
    ASSERT_TRUE(publish({{volumeHour(kMidnight, HourState::Withdrawn, 11, 39, 0), false, 0, 0, {}}}));
    EXPECT_EQ(candle_readout::volumeNote(at(slot)), "Trades out of order across the hour · No candle");
    for (const double fraction : {0.0, 0.5, 0.999}) EXPECT_FALSE(at(slot, fraction).group) << fraction;
    EXPECT_EQ(at(slot - 1, 0.999).group->firstId, 10u);
    EXPECT_EQ(at(slot + 1, 0.0).group->firstId, 40u);
    // Retired: nothing of the series can be read, drawn or carried into another one.
    buffer.clearVolume();
    EXPECT_EQ(at(slot - 1).state, State::Unknown);
    EXPECT_FALSE(buffer.newestBar(key, Map::unit, newest));
    EXPECT_EQ(buffer.pricedTickStep(), 0);
    EXPECT_EQ(buffer.oldestTimeMs(key, Map::unit), 0);
    EXPECT_FALSE(publish({{volumeHour(before, HourState::Complete, 10, 10, 1, 10), false, 0, 1, {}}}));
}

TEST_F(VolumeReadout, WholeCountsExactAmountsAndIdOrderTimesAreReadAsDelivered) {
    auto many = volumeGroup(kMidnight, 0, 4'000'000, 100'000, kBtcSat);
    many.firstMs = kMidnight + 1000;
    many.lastMs = kMidnight + 3'000'970;
    auto whole = volumeGroup(kMidnight, 1, 4'100'000, 1, 240'000'000);
    auto reversed = volumeGroup(kMidnight, 2, 4'100'001, 3, 100'000'001);
    reversed.firstMs = kMidnight + 3'100'900;
    reversed.lastMs = kMidnight + 3'100'200; // the last id carries the earlier stamp
    const std::vector<Map::Group> groups{many, whole, reversed};
    ASSERT_TRUE(publish({{volumeHour(kMidnight, HourState::Live, 4'000'000, 4'100'003, 3, 4'100'003), false, 0, 0, groups}}, true));
    const int64_t slot = slotOf(4'050'000);
    EXPECT_EQ(candle_readout::volumeNote(at(slot)), "100,000 trades · Complete");
    EXPECT_EQ(candle_readout::volumeTimes(at(slot)), "00:00:01.000 → 00:50:00.970 UTC");
    EXPECT_EQ(candle_readout::volumeAmount(at(slot).group->satoshis), "1.00 BTC");
    EXPECT_EQ(candle_readout::volumeAmount(at(slot + 1).group->satoshis), "2.40 BTC");
    EXPECT_EQ(candle_readout::volumeNote(at(slot + 2)), "3 trades · Complete");
    EXPECT_EQ(candle_readout::volumeTimes(at(slot + 2)), "00:51:40.900 → 00:51:40.200 UTC");
    EXPECT_EQ(at(slot + 1).bar.timeEndMs - at(slot + 1).bar.timeStartMs, Map::unit); // 2.4 BTC, one equal slot
    EXPECT_EQ(at(slot + 2).bar.exchangeMs, reversed.firstMs);
    // Pages are positions of one revision. The other live series and every clock path stay apart.
    std::vector<CandleBar> page;
    bool more = false;
    qint64 next = 0;
    ASSERT_TRUE(buffer.getBoundedSlice(key, Map::unit, slot * Map::unit, (slot + 3) * Map::unit, 2, page, more, next));
    EXPECT_EQ(page.size(), 2u);
    EXPECT_TRUE(more);
    EXPECT_EQ(next, (slot + 2) * Map::unit);
    ASSERT_TRUE(buffer.getBoundedSlice(key, Map::unit, 0, slot * Map::unit, 2, page, more, next));
    EXPECT_TRUE(page.empty());
    EXPECT_FALSE(buffer.getBoundedSlice(key, 10'000, 0, INT64_MAX, 2, page, more, next));
    EXPECT_FALSE(buffer.getBoundedSlice(instrument::liveBtc, Map::unit, 0, INT64_MAX, 2, page, more, next));
    EXPECT_FALSE(buffer.tickWindow(Map::unit));
    buffer.applyUpdate(key, Map::unit, bar(slot * Map::unit, 1, 1, 1, 1, 1, Map::unit), 1, true);
    buffer.applyHistory(key, Map::unit, {bar(slot * Map::unit, 2, 2, 2, 2, 1, Map::unit)}, 0, INT64_MAX / 2);
    buffer.replaceObserved(key, Map::unit, {bar(slot * Map::unit, 3, 3, 3, 3, 1, Map::unit)},
                           {{slot * Map::unit, (slot + 1) * Map::unit, StockSession::Kind::Premarket}});
    EXPECT_TRUE(buffer.sessions(key, Map::unit).empty()) << "a vendor snapshot brings neither candles nor stock hours";
    EXPECT_FALSE(buffer.extendObserved(key, Map::unit, {bar((slot + 9) * Map::unit, 3, 3, 3, 3, 1, Map::unit)}));
    EXPECT_EQ(buffer.coverage(key, Map::unit), nullptr);
    EXPECT_DOUBLE_EQ(at(slot).bar.close, 70'000.20);
    EXPECT_EQ(candle_readout::read(&source, instrument::liveBtc, Map::unit, double(slot * Map::unit), scratch, 0).state,
              State::Unknown);
    EXPECT_EQ(candle_readout::read(&source, kBtc, Map::unit, double(slot * Map::unit), scratch, 0).state, State::Unknown);
}

// The vertical guide and the drawing magnet both take their candle from guideCandle. A slot is a
// place, not a time, so neither may stand on a group that the legend reads.
TEST_F(VolumeReadout, AGroupIsReadButOffersNoTimeToTheGuideOrTheMagnet) {
    const std::vector<Map::Group> groups{volumeGroup(kMidnight, 0, 10, 1, kBtcSat)};
    ASSERT_TRUE(publish({{volumeHour(kMidnight, HourState::Live, 10, 10, 1, 10), false, 0, 0, groups}}, true));
    const int64_t slot = slotOf(10);
    ASSERT_EQ(at(slot).state, State::Bar);
    ASSERT_GT(at(slot).bar.volume, 0);
    const double middle = (double(slot) + .5) * Map::unit;
    EXPECT_FALSE(candle_readout::guideCandle(&source, key, Map::unit, middle, scratch));
    EXPECT_EQ(candle_readout::guideBar(&source, key, Map::unit, middle, scratch), crosshair::Bar{});
}
