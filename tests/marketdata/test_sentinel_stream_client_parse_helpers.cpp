#include <gtest/gtest.h>
#include "protocol/SentinelStreamClientParseHelpers.hpp"

TEST(SentinelStreamClientParseHelpers, TradeTimeMatchesTruncatedHistoryMilliseconds) {
    using namespace std::chrono;
    // TRD1 uses duration_cast<milliseconds> on the exchange clock. In particular
    // the last microsecond in a bucket is still in that half-open bucket.
    const auto epoch = duration_cast<milliseconds>(sys_days{2026y/January/1}.time_since_epoch()).count();
    const auto check = [&](const char* time, int64_t expected) {
        SCOPED_TRACE(time);
        const auto trade = protocol::clientparse::parseTrade({{"time", time}});
        EXPECT_EQ(duration_cast<milliseconds>(trade.timestamp.time_since_epoch()).count(), expected);
    };
    check("2026-01-01T00:00:00.789600Z", epoch + 789);
    check("2026-01-01T00:00:00.999999Z", epoch + 999);
    check("2026-01-01T00:00:59.999999Z", epoch + 59'999);
    check("2026-01-01T00:59:59.999999Z", epoch + 3'599'999);
    check("2025-12-31T23:59:59.999999Z", epoch - 1);
    check("2026-01-01T05:30:00.789600+05:30", epoch + 789);
    check("2025-12-31T19:00:00.000999999-05:00", epoch);
    check("2026-01-01T00:00:00.001Z", epoch + 1);
    check("2026-01-01T00:00:00.7Z", epoch + 700);
    check("2026-01-01T00:00:00Z", epoch);
    check("2026-01-01T00:00:00.7896x0Z", 0);
    check("2026-01-01T00:00:00.789600+xx:00", 0);
    check("2026-01-01T24:00:00.000900Z", 0);
    check("2026-02-30T00:00:00.789600Z", 0);
    check("", 0);
    EXPECT_EQ(protocol::clientparse::parseTrade(nlohmann::json::object()).timestamp,
              system_clock::time_point{});
}

TEST(SentinelStreamClientParseHelpers, ParseServerConfigMapsFields) {
    nlohmann::json msg = {
        {"chart", {{"timeframes_ms", {0, 1000, -1, 60000}},
                   {"default_timeframe_ms", 60000},
                   {"served_timeframes_ms", {0, 60000, -1, 300000}}}},
        {"trade_overlays", {{"retention_columns", 4096}}},
        {"orderbook", {{"tick_size", 0.01}, {"band_pct", 0.25}}},
        {"candles", {{"update_bps_fast", 0.1}, {"update_tick_size", 0.5}, {"update_coalesce_ms", 150}}},
        {"default_symbols", nlohmann::json::array({"BTC-USD", 123, "ETH-USD"})}
    };

    const ServerConfig cfg = protocol::clientparse::parseServerConfig(msg);
    ASSERT_EQ(cfg.chart.timeframesMs.size(), 2u);
    EXPECT_EQ(cfg.chart.timeframesMs[0], 1000);
    EXPECT_EQ(cfg.chart.timeframesMs[1], 60000);
    EXPECT_EQ(cfg.tradeOverlays.retentionColumns, 4096);
    EXPECT_EQ(cfg.chart.defaultTimeframeMs, 60000);
    EXPECT_EQ(cfg.chart.servedTimeframesMs, (std::vector<int64_t>{60000, 300000}));
    EXPECT_TRUE(cfg.wasAdvertised("chart.servedTimeframesMs"));
    EXPECT_TRUE(cfg.wasAdvertised("orderbook.tickSize"));
    EXPECT_TRUE(cfg.wasAdvertised("candles.coalesceMs"));
    EXPECT_DOUBLE_EQ(cfg.orderbook.tickSize, 0.01);
    EXPECT_DOUBLE_EQ(cfg.orderbook.bandPct, 0.25);
    EXPECT_DOUBLE_EQ(cfg.candles.bpsFast, 0.1);
    EXPECT_DOUBLE_EQ(cfg.candles.tickSize, 0.5);
    EXPECT_EQ(cfg.candles.coalesceMs, 150);
    ASSERT_EQ(cfg.defaultSymbols.size(), 2u);
    EXPECT_EQ(cfg.defaultSymbols[0], "BTC-USD");
    EXPECT_EQ(cfg.defaultSymbols[1], "ETH-USD");
}

TEST(SentinelStreamClientParseHelpers, MissingServedTimeframesMeansUnknown) {
    const auto cfg = protocol::clientparse::parseServerConfig({
        {"chart", {{"timeframes_ms", {1000, 60000}}, {"default_timeframe_ms", 60000}}}
    });
    EXPECT_TRUE(cfg.chart.servedTimeframesMs.empty());
    EXPECT_FALSE(cfg.wasAdvertised("chart.servedTimeframesMs"));
}

TEST(SentinelStreamClientParseHelpers, ParseCandleBarUsesDefaults) {
    nlohmann::json item = {
        {"time_start_ms", 10},
        {"time_end_ms", 20},
        {"open", 1.0},
        {"close", 2.0}
    };
    const auto bar = protocol::clientparse::parseCandleBar(item);
    EXPECT_EQ(bar.timeStartMs, 10);
    EXPECT_EQ(bar.timeEndMs, 20);
    EXPECT_DOUBLE_EQ(bar.open, 1.0);
    EXPECT_DOUBLE_EQ(bar.high, 0.0);
    EXPECT_DOUBLE_EQ(bar.low, 0.0);
    EXPECT_DOUBLE_EQ(bar.close, 2.0);
    EXPECT_DOUBLE_EQ(bar.volume, 0.0);
    EXPECT_FALSE(bar.isClosed);
}

TEST(SentinelStreamClientParseHelpers, ParseOrderBookLevelsRequiresPAndQ) {
    nlohmann::json levels = nlohmann::json::array({
        nlohmann::json{{"p", 100.0}, {"q", 2.0}},
        nlohmann::json{{"p", 101.0}},
        nlohmann::json{{"q", 3.0}},
        nlohmann::json{{"p", 102.0}, {"q", 4.0}}
    });
    const auto out = protocol::clientparse::parseOrderBookLevels(levels);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_DOUBLE_EQ(out[0].price, 100.0);
    EXPECT_DOUBLE_EQ(out[0].size, 2.0);
    EXPECT_DOUBLE_EQ(out[1].price, 102.0);
    EXPECT_DOUBLE_EQ(out[1].size, 4.0);
}

TEST(SentinelStreamClientParseHelpers, ParseL2UpdatesMapsSidePriceSize) {
    nlohmann::json deltas = nlohmann::json::array({
        nlohmann::json{{"side", "bid"}, {"price", 100.0}, {"size", 1.5}},
        nlohmann::json{{"side", "ask"}, {"price", 101.0}, {"size", 2.5}},
        nlohmann::json{{"price", 0.0}}
    });

    const auto out = protocol::clientparse::parseL2Updates(deltas);
    ASSERT_EQ(out.size(), 3u);
    EXPECT_TRUE(out[0].isBid);
    EXPECT_FALSE(out[1].isBid);
    EXPECT_FALSE(out[2].isBid);
    EXPECT_DOUBLE_EQ(out[0].price, 100.0);
    EXPECT_DOUBLE_EQ(out[1].quantity, 2.5);
    EXPECT_DOUBLE_EQ(out[2].quantity, 0.0);
}
