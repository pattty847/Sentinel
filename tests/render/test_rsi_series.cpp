#include "chart/core/RsiSeries.hpp"
#include <gtest/gtest.h>
#include <cmath>
#include <limits>
#include <string>

namespace {
using chart::RsiBar;
using chart::RsiSeries;
using Append = RsiSeries::Append;
constexpr int64_t kTf = 60'000, kT0 = 1'700'000'040'000;

RsiBar bar(int64_t slot, double close, bool closed = true) {
    return {kT0 + slot * kTf, kT0 + (slot + 1) * kTf, close, closed};
}
std::vector<RsiBar> bars(const std::vector<double>& closes) {
    std::vector<RsiBar> out;
    for (double close : closes) out.push_back(bar(int64_t(out.size()), close));
    return out;
}
std::vector<double> wave(int count) {
    std::vector<double> out;
    for (int i = 0; i < count; ++i) out.push_back(100.0 + (i * 37 % 11) - (i * 53 % 7) * 0.5);
    return out;
}
RsiSeries built(const std::vector<RsiBar>& input, int period = RsiSeries::kDefaultPeriod) {
    RsiSeries series(period);
    EXPECT_TRUE(series.rebuild(input));
    return series;
}
void expectSame(const RsiSeries& a, const RsiSeries& b) {
    ASSERT_EQ(a.points().size(), b.points().size());
    for (size_t i = 0; i < a.points().size(); ++i) {
        EXPECT_EQ(a.points()[i].startMs, b.points()[i].startMs) << i;
        EXPECT_EQ(a.points()[i].closes, b.points()[i].closes) << i;
        EXPECT_EQ(a.points()[i].value, b.points()[i].value) << i;
    }
}

struct Case {
    std::string name;
    int period;
    std::vector<double> closes, expected;
};
const std::vector<Case>& cases() {
    static const std::vector<Case> all = {
#include "reference_cases.inc"
    };
    return all;
}
} // namespace

TEST(RsiSeries, MatchesIndependentReference) {
    ASSERT_EQ(cases().size(), 8u);
    for (const auto& c : cases()) {
        SCOPED_TRACE(c.name + " period " + std::to_string(c.period));
        const auto series = built(bars(c.closes), c.period);
        ASSERT_EQ(series.points().size(), c.expected.size());
        for (size_t i = 0; i < c.expected.size(); ++i) {
            const auto& value = series.points()[i].value;
            ASSERT_EQ(value.has_value(), c.expected[i] >= 0) << i;
            if (value) EXPECT_NEAR(*value, c.expected[i], 1e-9) << i;
        }
    }
}

TEST(RsiSeries, FirstValueIsOnCloseFifteenByDefault) {
    const auto series = built(bars(wave(20)));
    EXPECT_EQ(series.period(), 14);
    for (size_t i = 0; i < 20; ++i) {
        EXPECT_EQ(series.points()[i].closes, i + 1);
        EXPECT_EQ(series.points()[i].value.has_value(), i >= 14) << i;
    }
}

TEST(RsiSeries, RisingFallingAndFlatConventions) {
    std::vector<double> up, down, flat(30, 5.0);
    for (int i = 0; i < 30; ++i) up.push_back(10 + i), down.push_back(100 - i);
    EXPECT_EQ(built(bars(up)).points().back().value, 100.0);
    EXPECT_EQ(built(bars(down)).points().back().value, 0.0);
    EXPECT_EQ(built(bars(flat)).points().back().value, 50.0);
}

TEST(RsiSeries, PeriodIsConfigurableAndBounded) {
    EXPECT_TRUE(built(bars({1, 2, 1}), 2).points().back().value.has_value());
    EXPECT_THROW(RsiSeries(1), std::invalid_argument);
    EXPECT_THROW(RsiSeries(0), std::invalid_argument);
    EXPECT_THROW(RsiSeries(501), std::invalid_argument);
}

TEST(RsiSeries, FormingAndRepeatedBarsNeverAdvance) {
    const auto closes = wave(40);
    const auto expected = built(bars(closes));
    RsiSeries live;
    for (int i = 0; i < 40; ++i) {
        const size_t before = live.points().size();
        for (double forming : {closes[i] + 9, closes[i] - 9, closes[i], closes[i]})
            EXPECT_EQ(live.append(bar(i, forming, false)), Append::Ignored);
        EXPECT_EQ(live.points().size(), before);
        EXPECT_EQ(live.append(bar(i, closes[i])), Append::Added);
        EXPECT_EQ(live.append(bar(i, closes[i])), Append::Ignored);
        EXPECT_EQ(live.append(bar(i, closes[i] + 1, false)), Append::Ignored); // late forming echo
    }
    expectSame(live, expected);
}

TEST(RsiSeries, RevisedClosedBarAsksForRebuildAndChangesNothing) {
    auto input = bars(wave(30));
    auto series = built(input);
    const auto before = series;
    EXPECT_EQ(series.append(bar(29, 500)), Append::NeedsRebuild); // newest close revised
    EXPECT_EQ(series.append(bar(3, input[3].close)), Append::NeedsRebuild); // older bar
    expectSame(series, before);
    input[29].close = 500;
    ASSERT_TRUE(series.rebuild(input));
    EXPECT_NE(series.points()[29].value, before.points()[29].value);
    EXPECT_EQ(series.points()[28].value, before.points()[28].value);
}

TEST(RsiSeries, UnknownGapWarmsUpAgain) {
    auto input = bars(wave(60));
    input.erase(input.begin() + 30);
    const auto series = built(input);
    EXPECT_TRUE(series.points()[29].value);
    for (size_t i = 30; i < 44; ++i) EXPECT_FALSE(series.points()[i].value) << i;
    EXPECT_TRUE(series.points()[44].value);
    // The run after the gap owes nothing to the time before it.
    const auto alone = built({input.begin() + 30, input.end()});
    for (size_t i = 0; i < alone.points().size(); ++i)
        EXPECT_EQ(series.points()[30 + i].value, alone.points()[i].value) << i;
}

TEST(RsiSeries, KnownGapAndQuietBarsAgreeAndGetNoPoint) {
    const auto closes = wave(40);
    std::vector<RsiBar> omitted, carried;
    for (int i = 0; i < 40; ++i) {
        const int slot = i < 20 ? i : i + 3;
        omitted.push_back(bar(slot, closes[i]));
        if (i == 20) {
            omitted.back().gapBeforeKnown = true;
            for (int q = 20; q < 23; ++q) {
                carried.push_back(bar(q, closes[19]));
                carried.back().quiet = true;
            }
        }
        carried.push_back(bar(slot, closes[i]));
    }
    const auto series = built(omitted);
    expectSame(series, built(carried));
    EXPECT_EQ(series.points().size(), 40u);
    EXPECT_EQ(series.points().back().value, built(bars(closes)).points().back().value);
}

TEST(RsiSeries, BarThatNeverClosedOrIsNotFiniteBreaksTheRun) {
    for (const bool finite : {true, false}) {
        auto input = bars(wave(60));
        if (finite) input[30].closed = false;
        else input[30].close = std::numeric_limits<double>::quiet_NaN();
        // Even a caller that vouches for the time cannot vouch for the missing close.
        input[31].gapBeforeKnown = true;
        const auto series = built(input);
        ASSERT_EQ(series.points().size(), 59u);
        EXPECT_FALSE(series.points()[30].value);
        EXPECT_EQ(series.points()[30].closes, 1u);
        for (const auto& p : series.points())
            if (p.value) EXPECT_TRUE(std::isfinite(*p.value));
    }
}

TEST(RsiSeries, LateCloseOfASkippedBarHealsByRebuild) {
    const auto closes = wave(40);
    RsiSeries live;
    ASSERT_TRUE(live.rebuild(bars({closes.begin(), closes.begin() + 20})));
    live.append(bar(20, 1, false));
    live.append(bar(21, 1, false));
    EXPECT_EQ(live.append(bar(21, closes[21])), Append::Added);
    EXPECT_FALSE(live.points().back().value);
    EXPECT_EQ(live.append(bar(20, closes[20])), Append::NeedsRebuild);
}

TEST(RsiSeries, UnsortedInputIsRejected) {
    auto input = bars(wave(20));
    std::swap(input[4], input[5]);
    RsiSeries series;
    EXPECT_FALSE(series.rebuild(input));
    EXPECT_TRUE(series.points().empty());
}

TEST(RsiSeries, PanningSlicesAndNeverRecomputes) {
    const auto input = bars(wave(300));
    const auto series = built(input);
    for (int first = 0; first + 40 <= 300; first += 7) {
        const auto view = series.slice(bar(first, 0).startMs, bar(first + 40, 0).startMs);
        ASSERT_EQ(view.size(), 40u);
        for (int i = 0; i < 40; ++i) EXPECT_EQ(view[i].value, series.points()[first + i].value);
    }
    EXPECT_TRUE(series.slice(kT0, kT0).empty());
    // Negative control: seeding from the viewport gives other values, and a blank start.
    const auto fromView = built({input.begin() + 100, input.begin() + 140});
    EXPECT_FALSE(fromView.points()[0].value);
    EXPECT_TRUE(series.points()[100].value);
    EXPECT_GT(std::abs(*fromView.points()[14].value - *series.points()[114].value), 0.1);
}

TEST(RsiSeries, OlderHistoryChangesEarlyValuesByABoundedAmount) {
    const auto input = bars(wave(400));
    const auto full = built(input);
    const auto late = built({input.begin() + 100, input.end()});
    double previous = 101;
    for (const size_t depth : {20u, 100u, 250u}) {
        const auto& p = late.points()[depth];
        const double weight = std::pow(13.0 / 14.0, double(p.closes) - 15);
        const double error = std::abs(*p.value - *full.points()[100 + depth].value);
        EXPECT_LE(error, 100 * weight + 1e-9) << depth;
        EXPECT_LT(error, previous);
        previous = error;
    }
    EXPECT_LT(previous, 1e-5);
}

TEST(RsiSeries, TrimDropsPointsButKeepsState) {
    const auto closes = wave(60);
    auto series = built(bars(closes));
    series.trimBefore(bar(50, 0).startMs);
    EXPECT_EQ(series.points().size(), 10u);
    series.append(bar(60, 123));
    auto longer = closes;
    longer.push_back(123);
    EXPECT_EQ(series.points().back().value, built(bars(longer)).points().back().value);
}
