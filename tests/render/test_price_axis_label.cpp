#include "chart/core/PriceAxisLabel.hpp"
#include "chart/core/CandleLabelPolicy.hpp"
#include <gtest/gtest.h>

namespace {
using namespace chart::axis_label;

TEST(PriceAxisLabel, IndependentRowsLeaveNoBlankSpace) {
    EXPECT_EQ(place(50, 100, 0, 0).height, 0);
    const auto price = place(50, 100, 20, 0);
    EXPECT_EQ(price.top, 40);
    EXPECT_EQ(price.height, 20);
    const auto time = place(50, 100, 0, 16);
    EXPECT_EQ(time.top, 42);
    EXPECT_EQ(time.height, 16);
    const auto both = place(50, 100, 20, 16);
    EXPECT_EQ(both.top, price.top);
    EXPECT_EQ(both.height, 36);
    EXPECT_FALSE(both.countdownAbove);
}

TEST(PriceAxisLabel, EdgesAndReservedUnitTagStayClear) {
    const auto top = place(1, 100, 20, 16);
    EXPECT_EQ(top.top, 0);
    EXPECT_FALSE(top.countdownAbove);
    const auto bottom = place(99, 100, 20, 16);
    EXPECT_EQ(bottom.top, 64);
    EXPECT_TRUE(bottom.countdownAbove);
    const auto scaled = place(99, 74, 20, 16);
    EXPECT_EQ(scaled.top + scaled.height, 74);
    EXPECT_EQ(place(10, 35, 20, 16).height, 0);
}

TEST(PriceAxisLabel, PointerTwentyEightPixelsFromThePriceCanStillIntersectTime) {
    const auto top = place(1, 100, 20, 16);
    EXPECT_TRUE(movePointerInside(19, 20, top.top, top.top + top.height));
    const auto bottom = place(99, 100, 20, 16);
    EXPECT_TRUE(movePointerInside(61, 20, bottom.top, bottom.top + bottom.height));
    EXPECT_FALSE(movePointerInside(38, 20, top.top, top.top + top.height));
    EXPECT_FALSE(movePointerInside(0, 20, 0, 0));
}

TEST(PriceAxisLabel, EveryPointerAndPriceRowInsideThePlot) {
    for (const int priceHeight : {0, 20}) for (const int timeHeight : {0, 16}) {
        if (!(priceHeight || timeHeight)) continue;
        for (int price = 0; price < 160; ++price) {
            const auto rows = place(price + .5, 160, priceHeight, timeHeight);
            ASSERT_GE(rows.top, 0);
            ASSERT_LE(rows.top + rows.height, 160);
            ASSERT_EQ(rows.height, priceHeight + timeHeight);
            for (int hover = 0; hover < 160; ++hover) {
                const double top = std::clamp(hover + .5 - 11, 0., 138.);
                if (!movePointerInside(top, 22, rows.top, rows.top + rows.height))
                    ASSERT_TRUE(top >= rows.top + rows.height || top + 22 <= rows.top);
            }
        }
    }
}
} // namespace

namespace {
using namespace chart;
constexpr int64_t kMin = 60'000, kT0 = 1'700'000'040'000;

TEST(CandleWindow, OnlyADeliveredFormingBarEstablishesFutureTime) {
    using namespace chart::candle_readout;
    CandleWindow b{kT0, kT0 + kMin, 2, false};
    EXPECT_EQ(liveGap(b, kT0 - 1, kT0), State::Quiet);
    EXPECT_EQ(liveGap(b, kT0 + kMin, kT0), State::Future);
    EXPECT_EQ(liveGap(b, kT0 + kMin, kT0 + kMin), State::Unknown);
    b.isClosed = true;
    EXPECT_EQ(liveGap(b, kT0 + kMin, kT0), State::Unknown);
    b.isClosed = false;
    b.seq = 0;
    EXPECT_EQ(liveGap(b, kT0 + kMin, kT0), State::Unknown);
}

bar_countdown::Inputs forming(int64_t nowMs, int64_t seenMs, int64_t tf = kMin) {
    return {true, true, tf, {kT0, kT0 + tf, 1, false}, nowMs, seenMs};
}
}

TEST(BarCountdown, CountsToTheBarsOwnEndAndNeverShowsZero) {
    const auto left = [](int64_t at) { return bar_countdown::secondsLeft(forming(kT0 + at, kT0 + at)); };
    EXPECT_EQ(left(0), 60); EXPECT_EQ(left(1), 60); EXPECT_EQ(left(1000), 59);
    EXPECT_EQ(left(59'999), 1);
    EXPECT_EQ(left(60'000), 0) << "over: hidden until the next bar";
    EXPECT_EQ(left(-1), 0);
    auto shifted = forming(kT0 + 40'000, kT0 + 40'000);
    shifted.bar.timeEndMs = kT0 + 45'000; // the server's own short bar
    EXPECT_EQ(bar_countdown::secondsLeft(shifted), 5) << "not the local clock's next minute";
}

TEST(BarCountdown, HiddenWithoutAConfirmedLiveBarOfAMinuteOrMore) {
    const auto with = [](auto change) { auto in = forming(kT0 + 30'000, kT0 + 29'000); change(in); return bar_countdown::secondsLeft(in); };
    ASSERT_EQ(with([](auto&) {}), 30);
    EXPECT_EQ(with([](auto& in) { in.live = false; }), 0) << "a dropped stream";
    EXPECT_EQ(with([](auto& in) { in.bar.seq = 0; }), 0) << "history, not the live stream";
    EXPECT_EQ(with([](auto& in) { in.bar.isClosed = true; }), 0);
    EXPECT_EQ(with([](auto& in) { in.clockAxis = false; }), 0) << "tick candles, exchange sessions";
    EXPECT_EQ(with([](auto& in) { in.seenMs = 0; }), 0) << "no exchange time yet";
    EXPECT_EQ(with([](auto& in) { in.seenMs = kT0 - 1; }), 0) << "nothing has confirmed this bar";
    EXPECT_EQ(with([](auto& in) { in.timeframeMs = 1000; in.bar.timeEndMs = kT0 + 1000; in.nowMs = in.seenMs = kT0; }), 0);
    EXPECT_EQ(with([](auto& in) { in.timeframeMs = 59'999; in.bar.timeEndMs = kT0 + 59'999; }), 0) << "just under a minute";
    EXPECT_EQ(with([](auto& in) { in.bar.timeEndMs = in.bar.timeStartMs; }), 0);
}

TEST(BarCountdown, StaleAtExactlyOneMinuteWithoutATrade) {
    constexpr int64_t tf = 15 * kMin;
    EXPECT_EQ(bar_countdown::secondsLeft(forming(kT0 + 100'000 + 59'999, kT0 + 100'000, tf)), 741);
    EXPECT_EQ(bar_countdown::secondsLeft(forming(kT0 + 100'000 + 60'000, kT0 + 100'000, tf)), 0);
}
