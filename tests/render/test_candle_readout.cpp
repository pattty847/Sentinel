// The hovered candle's readout and the bar countdown, on made-up candles with injected time.
#include "chart/core/BarCountdown.hpp"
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
