// RsiFeed against the real CandleSeriesBuffer and CandleCoverage.
#include "chart/feeds/RsiFeed.hpp"
#include <gtest/gtest.h>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace {
using Bar = CandleSeriesBuffer::CandleBar;
constexpr qint64 kTf = 60'000, kT0 = 1'700'000'040'000;
const QString kSym = "BTC-USD";

Bar bar(int slot, double close, bool closed = true, double volume = 1) {
    Bar b;
    b.timeStartMs = kT0 + slot * kTf;
    b.timeEndMs = b.timeStartMs + kTf;
    b.open = b.high = b.low = b.close = close;
    b.volume = volume;
    b.isClosed = closed;
    return b;
}
double price(int slot) { return 100 + slot * 37 % 11 - slot * 53 % 7 * 0.5; }
std::vector<Bar> page(int from, int to) {
    std::vector<Bar> out;
    for (int i = from; i < to; ++i) out.push_back(bar(i, price(i)));
    return out;
}
struct Rig {
    CandleSeriesBuffer buffer;
    chart::RsiFeed feed;
    Rig() {
        QObject::connect(&buffer, &CandleSeriesBuffer::candlesDirty,
                         [this](const QString&, int64_t, qint64 start, qint64) { feed.sync(buffer, start); });
    }
    void select(chart::RsiFeed::Gaps gaps = chart::RsiFeed::Gaps::Coverage) {
        feed.select(buffer, kSym, kTf, 14, gaps);
    }
    void live(const Bar& b, bool closed) { buffer.applyUpdate(kSym, kTf, b, ++seq, closed); }
    // What a from-scratch read of the same buffer gives.
    void expectFresh() {
        chart::RsiFeed fresh;
        fresh.select(buffer, kSym, kTf, 14, chart::RsiFeed::Gaps::Coverage);
        const auto &a = feed.series().points(), &b = fresh.series().points();
        ASSERT_EQ(a.size(), b.size());
        for (size_t i = 0; i < a.size(); ++i) EXPECT_EQ(a[i].value, b[i].value) << i;
    }
    int64_t seq = 0;
};
} // namespace

TEST(RsiSeam, LiveUpdatesAdvanceOncePerCloseWithoutRebuild) {
    Rig rig;
    rig.select();
    rig.buffer.applyHistory(kSym, kTf, page(0, 100));
    const int rebuilds = rig.feed.rebuilds();
    for (int i = 100; i < 130; ++i) {
        for (int k = 0; k < 5; ++k) rig.live(bar(i, price(i) + k, false), false);
        EXPECT_EQ(rig.feed.series().points().size(), size_t(i));
        rig.live(bar(i, price(i)), true);
        EXPECT_EQ(rig.feed.series().points().size(), size_t(i + 1));
    }
    EXPECT_EQ(rig.feed.rebuilds(), rebuilds);
    rig.expectFresh();
}

TEST(RsiSeam, OlderPageRebuildsAndFillsPrehistory) {
    Rig rig;
    rig.select();
    rig.buffer.applyHistory(kSym, kTf, page(100, 200));
    EXPECT_FALSE(rig.feed.series().points().front().value);
    rig.buffer.applyHistory(kSym, kTf, page(0, 100));
    EXPECT_TRUE(rig.feed.series().points()[100].value);
    rig.expectFresh();
}

TEST(RsiSeam, OnlyProvenGapsAreBridged) {
    Rig rig;
    rig.select();
    rig.buffer.applyHistory(kSym, kTf, page(0, 50));
    rig.buffer.applyHistory(kSym, kTf, page(53, 100));
    EXPECT_FALSE(rig.feed.series().points()[50].value); // slots 50..52 never fetched
    rig.buffer.applyHistory(kSym, kTf, {}, kT0 + 50 * kTf, kT0 + 53 * kTf); // fetched: no trades
    EXPECT_TRUE(rig.feed.series().points()[50].value);
    rig.expectFresh();
}

TEST(RsiSeam, CarriedLiveBarsEqualOmittedHistoryBars) {
    Rig carried, omitted;
    for (Rig* rig : {&carried, &omitted}) {
        rig->select();
        rig->buffer.applyHistory(kSym, kTf, page(0, 40));
    }
    for (int i = 40; i < 43; ++i) carried.live(bar(i, price(39), true, 0), true);
    for (int i = 43; i < 60; ++i) carried.live(bar(i, price(i)), true);
    omitted.buffer.applyHistory(kSym, kTf, page(43, 60), kT0 + 40 * kTf, kT0 + 60 * kTf);
    EXPECT_EQ(carried.feed.series().points().back().value, omitted.feed.series().points().back().value);
    carried.expectFresh();
}

TEST(RsiSeam, BarLeftUnclosedByADisconnectBreaksThenRefreshHeals) {
    Rig rig;
    rig.select();
    rig.buffer.applyHistory(kSym, kTf, page(0, 50));
    rig.live(bar(50, 1, false), false);
    rig.buffer.endLiveCoverage();
    rig.buffer.resetSequences();
    rig.seq = 0;
    rig.live(bar(51, price(51)), true);
    EXPECT_FALSE(rig.feed.series().points().back().value);
    rig.buffer.applyHistory(kSym, kTf, page(48, 51)); // refresh brings the final close
    EXPECT_TRUE(rig.feed.series().points().back().value);
    rig.expectFresh();
}

TEST(RsiSeam, VendorSessionGapsNeedTheObservedPolicy) {
    std::vector<Bar> weeks; // five bars, two missing days
    for (int i = 0; i < 100; ++i) weeks.push_back(bar(i / 5 * 7 + i % 5, price(i)));
    Rig rig;
    rig.buffer.replaceObserved(kSym, kTf, weeks);
    rig.select(chart::RsiFeed::Gaps::Observed);
    EXPECT_TRUE(rig.feed.series().points().back().value);
    rig.select(); // coverage policy: no run ever reaches 15 closes
    EXPECT_FALSE(rig.feed.series().points().back().value);
}

TEST(RsiSeam, FullRingKeepsPointsBoundedAndReportsCost) {
    Rig rig;
    rig.select();
    rig.buffer.applyHistory(kSym, kTf, page(0, 20000)); // capacityFor(1m)
    const int rebuilds = rig.feed.rebuilds();
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 20000; i < 20500; ++i) rig.live(bar(i, price(i)), true);
    const auto t1 = std::chrono::steady_clock::now();
    rig.select();
    const auto t2 = std::chrono::steady_clock::now();
    EXPECT_EQ(rebuilds + 1, rig.feed.rebuilds());
    EXPECT_EQ(rig.feed.series().points().size(), 20000u);
    using us = std::chrono::duration<double, std::micro>;
    std::printf("cost: append+trim %.1f us/close, rebuild of 20000 bars %.0f us\n",
                us(t1 - t0).count() / 500, us(t2 - t1).count());
}
