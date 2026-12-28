#include "chart/core/CandleInterval.hpp"
#include "models/ChartTimeframes.hpp"
#include <gtest/gtest.h>
#include <string>

TEST(CandleInterval, MemoryHistoryIsOnlyHundredMillisecondsAndOneSecond) {
    for (int64_t tf : {100, 1000}) EXPECT_TRUE(chart::candleHistoryFromMemory(tf));
    for (int64_t tf : {-1, 0, 250, 1500, 60000}) EXPECT_FALSE(chart::candleHistoryFromMemory(tf));
}
TEST(CandleInterval, QuietBucketsStartAtOneSecond) {
    for (int64_t tf : {-1, 0, 100, 999}) {
        EXPECT_FALSE(chart::drawsTradeFreeBuckets(tf));
        EXPECT_FALSE(chart::synthesizesQuietBars(tf));
    }
    for (int64_t tf : {1000, 60000, 86400000}) {
        EXPECT_TRUE(chart::drawsTradeFreeBuckets(tf));
        EXPECT_TRUE(chart::synthesizesQuietBars(tf));
    }
}
TEST(CandleInterval, TradeFreeBarsAreDrawnOnlyFromOneSecond) {
    EXPECT_TRUE(chart::drawsCandle(100, 0.5));
    EXPECT_FALSE(chart::drawsCandle(100, 0));
    EXPECT_FALSE(chart::drawsCandle(100, -1));
    for (int64_t tf : {1000, 60000}) {
        EXPECT_TRUE(chart::drawsCandle(tf, 0));
        EXPECT_TRUE(chart::drawsCandle(tf, 2));
    }
}

TEST(TimeframeEntry, OnlyMinutesHaveAnImplicitUnitAndMonthsAreDistinct) {
    using chartheader::matchesTimeframeEntry;
    for (auto label : {u"100ms", u"1s", u"1m", u"5m", u"15m", u"1h", u"4h", u"1D", u"1W", u"1M"})
        EXPECT_TRUE(matchesTimeframeEntry(label, label));
    for (auto entry : {u"1", u"5", u"15"})
        EXPECT_TRUE(matchesTimeframeEntry(entry, std::u16string(entry) + u"m"));
    EXPECT_TRUE(matchesTimeframeEntry(u"1d", u"1D"));
    EXPECT_TRUE(matchesTimeframeEntry(u"1w", u"1W"));
    EXPECT_FALSE(matchesTimeframeEntry(u"1M", u"1m"));
    EXPECT_FALSE(matchesTimeframeEntry(u"1m", u"1M"));
    for (auto label : {u"1s", u"1h", u"1D", u"1W", u"1M"})
        EXPECT_FALSE(matchesTimeframeEntry(u"1", label));
    EXPECT_FALSE(matchesTimeframeEntry(u"100", u"100ms"));
    for (auto entry : {u"", u"15.0", u"015", u"15ms", u"15 m", u"15m!", u"900s", u"15000000000000000000"})
        EXPECT_FALSE(matchesTimeframeEntry(entry, u"15m"));
}
