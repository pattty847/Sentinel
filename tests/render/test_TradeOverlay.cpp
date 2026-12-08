#include <gtest/gtest.h>
#include <QCoreApplication>
#include <QtEndian>
#include <cstring>
#include <QDir>
#include <QTemporaryDir>
#include "protocol/SentinelStreamClientParseHelpers.hpp"
#include "servermodel/TradeOverlayPublisher.hpp"
#include <cmath>
#include <map>
#include <utility>
#include <tuple>

struct TradeOverlayModelTest {
    static void seed(ServerDataModel& model, const std::string& symbol,
                     std::deque<ServerDataModel::RetainedTradeSample> trades) {
        // Match onTrade's timestamp ordering, preserving arrival order for ties.
        std::stable_sort(trades.begin(), trades.end(), [](const auto& a, const auto& b) {
            return a.timestampMs < b.timestampMs;
        });
        std::lock_guard<std::mutex> lock(model.m_tradeMutex);
        model.m_recentTrades[symbol] = std::move(trades);
    }
};
namespace {
using namespace trade_overlay;
constexpr int64_t day = 172800000;
Request request() {
    Request q; q.symbol = "BTC-USD"; q.grid = {10, 2, 120};
    q.nowMs = day + 120001; q.previousMs = day + 119001; q.count = 2;
    return q;
}
std::vector<ServerDataModel::RetainedTradeSample> tape() {
    return {{day + 60000, 115, 3, AggressorSide::Buy},
            {day + 119999, 115, 1, AggressorSide::Sell},
            {day + 120000, 111, 5, AggressorSide::Sell}};
}
class TradeOverlay : public testing::Test {
protected:
    int argc = 1; char name[5] = "test"; char* argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
};
class TradeOverlayModel : public TradeOverlay {
protected:
    QTemporaryDir directory;
    QString previousDirectory = QDir::currentPath();
    std::unique_ptr<ServerDataModel> model;
    void SetUp() override {
        ASSERT_TRUE(directory.isValid());
        ASSERT_TRUE(QDir::setCurrent(directory.path()));
        ServerConfig config; config.recording.enabled = false;
        model = std::make_unique<ServerDataModel>(config);
    }
    void TearDown() override {
        model.reset();
        QDir::setCurrent(previousDirectory);
    }
};
}
namespace {
using OverlayTrade = ServerDataModel::RetainedTradeSample;
std::deque<OverlayTrade> busyTape() {
    std::deque<OverlayTrade> trades;
    // A busy full UTC day, with exact binary fractions for the oracle.
    for (size_t i = 0; i < kMaxTrades + 50001; ++i)
        trades.push_back({day + static_cast<int64_t>((i * 7919) % 86400000),
                          100.0 + (i % 24), .125 * (1 + i % 7), AggressorSide::Buy});
    std::stable_sort(trades.begin(), trades.end(), [](const auto& a, const auto& b) {
        return a.timestampMs < b.timestampMs;
    });
    return trades;
}
void expectLiveProfile(const Result& result, const Request& q, const std::deque<OverlayTrade>& trades) {
    ASSERT_TRUE(result.error.empty()) << result.error;
    ASSERT_FALSE(result.messages.empty());
    const auto wire = nlohmann::json::parse(result.messages.back());
    ASSERT_EQ(wire["type"], "volume_profile_slice");
    const auto session = SessionManager::sessionContaining(q.nowMs, volumeProfileSession(q.session));
    EXPECT_EQ(wire["session_start_ms"], session.startMs);
    std::vector<double> expected(result.grid.rows, 0);
    for (const auto& t : trades) {
        if (t.timestampMs < session.startMs || t.timestampMs >= session.endMs || t.timestampMs > q.nowMs ||
            !std::isfinite(t.price) || !std::isfinite(t.size) || t.size <= 0) continue;
        const int row = static_cast<int>(std::floor((result.grid.maxPrice - t.price) / result.grid.tick));
        if (row >= 0 && row < result.grid.rows) expected[row] += t.size;
    }
    const auto bytes = QByteArray::fromBase64(QByteArray::fromStdString(wire.at("volume_bins")));
    ASSERT_EQ(bytes.size(), expected.size() * 4);
    double total = 0;
    for (size_t i = 0; i < expected.size(); ++i) {
        const auto bits = qFromLittleEndian<uint32_t>(reinterpret_cast<const uchar*>(bytes.constData()) + 4 * i);
        float value; std::memcpy(&value, &bits, sizeof(value));
        EXPECT_FLOAT_EQ(value, static_cast<float>(expected[i])) << "row=" << i;
        total += expected[i];
    }
    EXPECT_DOUBLE_EQ(wire["total_volume"].get<double>(), total);
}
}

TEST_F(TradeOverlayModel, BusyDayLiveProfileIsExactAndSnapshotStorageIsIndependentOfTradeCount) {
    auto trades = busyTape();
    auto q = request(); q.nowMs = day + 86400000 - 1; q.previousMs = q.nowMs - q.tpoMs;
    trades.push_back({day - 1, 111, 999, AggressorSide::Buy});
    trades.push_back({q.nowMs + 1, 111, 999, AggressorSide::Buy});
    trades.push_back({q.nowMs, 111, 2, AggressorSide::Buy});
    trades.push_back({q.nowMs, 111, -1, AggressorSide::Buy});
    trades.push_back({q.nowMs, std::numeric_limits<double>::quiet_NaN(), 1, AggressorSide::Buy});
    TradeOverlayModelTest::seed(*model, q.symbol, trades);
    const auto snapshot = model->collectLiveOverlay(q);
    ASSERT_TRUE(snapshot.error.empty()) << snapshot.error;
    EXPECT_EQ(snapshot.volumeBins.size(), q.grid.rows);
    ASSERT_EQ(snapshot.columns.size(), 2);
    size_t letterCells = 0;
    for (const auto& [_, letters] : snapshot.columns) letterCells += letters.size();
    EXPECT_EQ(letterCells, 2 * q.grid.rows); // No retained raw-trade vector in this snapshot.
    expectLiveProfile(buildLive(snapshot), q, trades);
    // The pure builder has the same sorted-input contract as the model tape.
    std::stable_sort(trades.begin(), trades.end(), [](const auto& a, const auto& b) {
        return a.timestampMs < b.timestampMs;
    });
    expectLiveProfile(build(q, {trades.begin(), trades.end()}), q, trades);
}

TEST_F(TradeOverlayModel, BusyLiveRebuildsOnRolloverGridSymbolAndLateArrival) {
    auto trades = busyTape();
    auto q = request(); q.nowMs = day + 86400000 - 1;
    TradeOverlayModelTest::seed(*model, q.symbol, trades);
    expectLiveProfile(buildLive(model->collectLiveOverlay(q)), q, trades);
    q.grid = {12, 1, 118};
    expectLiveProfile(buildLive(model->collectLiveOverlay(q)), q, trades);
    // Old exchange timestamp appended after the publish, including a timestamp tie.
    trades.push_back({day + 1000, 113, 9, AggressorSide::Sell});
    trades.push_back({day + 1000, 113, 5, AggressorSide::Buy});
    TradeOverlayModelTest::seed(*model, q.symbol, trades);
    expectLiveProfile(buildLive(model->collectLiveOverlay(q)), q, trades);
    q.nowMs = day + 2 * 86400000 - 1;
    for (auto t : busyTape()) {
        t.timestampMs += 86400000;
        t.size *= 2;
        trades.push_back(t);
    }
    trades.push_back({q.nowMs, 111, 7, AggressorSide::Buy});
    TradeOverlayModelTest::seed(*model, q.symbol, trades);
    expectLiveProfile(buildLive(model->collectLiveOverlay(q)), q, trades);
    q.symbol = "ETH-USD";
    const std::deque<OverlayTrade> other{{q.nowMs, 115, 3, AggressorSide::Buy}};
    TradeOverlayModelTest::seed(*model, q.symbol, other);
    expectLiveProfile(buildLive(model->collectLiveOverlay(q)), q, other);
    // A restarted/empty tape has no cached volume from either symbol.
    TradeOverlayModelTest::seed(*model, q.symbol, {});
    expectLiveProfile(buildLive(model->collectLiveOverlay(q)), q, {});
}

TEST_F(TradeOverlayModel, LiveTpoRecentBucketsMatchSmallTapeDespiteBusySessionPrefix) {
    auto q = request(); q.tpoMs = 60000;
    const auto small = tape();
    const auto reference = build(q, small);
    ASSERT_TRUE(reference.error.empty());
    ASSERT_EQ(reference.messages.size(), 3);
    // Pin the pre-change letter bytes, including both sides of the minute boundary.
    EXPECT_EQ(nlohmann::json::parse(reference.messages[0])["letters"], "AABCAAAAAAAAAA==");
    EXPECT_EQ(nlohmann::json::parse(reference.messages[1])["letters"], "AAAAAEMAAAAAAA==");
    std::deque<OverlayTrade> trades(small.begin(), small.end());
    for (size_t i = 0; i <= kMaxTrades; ++i)
        trades.push_back({day + 1, 119, 1, AggressorSide::Buy});
    TradeOverlayModelTest::seed(*model, q.symbol, trades);
    const auto live = buildLive(model->collectLiveOverlay(q));
    ASSERT_TRUE(live.error.empty()) << live.error;
    ASSERT_EQ(live.messages.size(), 3);
    EXPECT_EQ(live.messages[0], reference.messages[0]);
    EXPECT_EQ(live.messages[1], reference.messages[1]);
}

TEST_F(TradeOverlayModel, LiveUnanchoredGridUsesNewestTimestampAndArrivalTie) {
    auto q = request(); q.grid.maxPrice = 0;
    const std::deque<OverlayTrade> trades{{q.nowMs, 111, 1, AggressorSide::Buy},
        {day + 1, 900, 1, AggressorSide::Buy}, {q.nowMs, 115, 2, AggressorSide::Buy},
        {q.nowMs + 1, 500, 1, AggressorSide::Buy}};
    TradeOverlayModelTest::seed(*model, q.symbol, trades);
    const auto live = buildLive(model->collectLiveOverlay(q));
    EXPECT_EQ(live.grid.maxPrice, 124);
    expectLiveProfile(live, q, trades);
}


TEST_F(TradeOverlayModel, LiveWindowAnchorsOnlyInsideHalfOpenSessionRange) {
    constexpr int64_t hour = 3600000;
    auto q = request(); q.session = SessionManager::SessionType::NY;
    q.nowMs = day + 15 * hour; q.tpoMs = hour; q.grid.maxPrice = 0;
    const auto window = tradeWindow(q);
    const std::deque<OverlayTrade> trades{
        {window.startMs - 1, 900, 100, AggressorSide::Buy},
        {window.startMs, 111, 3, AggressorSide::Buy},
        {window.endMs - 1, 115, 5, AggressorSide::Buy},
        {window.endMs - 1, 117, 7, AggressorSide::Buy},
        {window.endMs, 800, 100, AggressorSide::Buy}};
    TradeOverlayModelTest::seed(*model, q.symbol, trades);
    const auto result = buildLive(model->collectLiveOverlay(q));
    EXPECT_EQ(result.grid.maxPrice, 126);
    expectLiveProfile(result, q, trades);
    // Lower bounds coincide when all retained trades lie outside the window.
    TradeOverlayModelTest::seed(*model, q.symbol, {trades.front(), trades.back()});
    const auto empty = model->collectLiveOverlay(q);
    EXPECT_EQ(empty.error, "overlay grid unavailable or invalid");
    EXPECT_TRUE(empty.volumeBins.empty());
}


TEST_F(TradeOverlayModel, OrderedMillionTradeTapeNeedsOnlyOneHeapify) {
    using Trade = ServerDataModel::RetainedTradeSample;
    constexpr size_t count = 4 * kMaxTrades;
    std::deque<Trade> retained;
    for (size_t i = 0; i < count; ++i)
        retained.push_back({day + static_cast<int64_t>(i), 115, 1, AggressorSide::Buy});
    TradeOverlayModelTest::seed(*model, "BTC-USD", std::move(retained));
    std::vector<Trade> trades;
    int64_t retainedFrom = 0;
    bool limited = false;
    size_t heapOperations = 0;
    ASSERT_TRUE(model->collectOverlayTrades("BTC-USD", day, day + count, kMaxTrades, trades,
                                           &retainedFrom, OverlayTradeBudget::Newest, &limited,
                                           &heapOperations));
    ASSERT_TRUE(limited);
    ASSERT_EQ(trades.size(), kMaxTrades);
    EXPECT_EQ(trades.front().timestampMs, day + count - kMaxTrades);
    EXPECT_EQ(trades.back().timestampMs, day + count - 1);
    EXPECT_EQ(retainedFrom, trades.front().timestampMs);
    // One O(k) make_heap and no pop/push pairs; forward scanning needs 1,500,001 calls.
    EXPECT_EQ(heapOperations, 1);
}

TEST_F(TradeOverlayModel, UnderAndAtBudgetMatchRejectTradesCandlesAndPageBytes) {
    using Trade = ServerDataModel::RetainedTradeSample;
    using FetchCall = std::tuple<int64_t, int64_t, int64_t, int>;
    constexpr int64_t hour = 3600000;
    for (const size_t count : {size_t{0}, size_t{3}, kMaxTrades}) {
        SCOPED_TRACE(count);
        auto q = request(); q.kind = Kind::TpoHistory;
        q.tpoMs = hour; q.nowMs = day + 2 * hour;
        q.previousMs = q.nowMs - 1;
        std::deque<Trade> retained;
        for (size_t i = count; i > 0; --i) {
            const auto timestamp = i == count ? day + hour / 2 : day + hour + (i % 2) * 30000;
            retained.push_back({static_cast<int64_t>(timestamp), 111.0 + i % 3, 1.0 + i % 5,
                                i % 2 ? AggressorSide::Buy : AggressorSide::Sell});
        }
        retained.push_front({day + 3 * hour, 119, 9, AggressorSide::Buy});
        retained.push_back({day + 2 * hour, 117, 8, AggressorSide::Sell});
        TradeOverlayModelTest::seed(*model, q.symbol, std::move(retained));
        const auto window = tradeWindow(q);
        std::vector<Trade> original, selected;
        int64_t originalFrom = 0, selectedFrom = 0;
        bool limited = true;
        ASSERT_TRUE(model->collectOverlayTrades(q.symbol, window.startMs, window.endMs, kMaxTrades,
                                               original, &originalFrom, OverlayTradeBudget::Reject));
        ASSERT_TRUE(model->collectOverlayTrades(q.symbol, window.startMs, window.endMs, kMaxTrades,
                                               selected, &selectedFrom, OverlayTradeBudget::Newest, &limited));
        ASSERT_FALSE(limited);
        ASSERT_EQ(original.size(), count);
        ASSERT_EQ(selected.size(), original.size());
        EXPECT_EQ(selectedFrom, originalFrom);
        for (size_t i = 0; i < original.size(); ++i) {
            ASSERT_EQ(selected[i].timestampMs, original[i].timestampMs);
            ASSERT_EQ(selected[i].price, original[i].price);
            ASSERT_EQ(selected[i].size, original[i].size);
            ASSERT_EQ(selected[i].side, original[i].side);
        }
        const auto fetch = [&](int64_t cutoff, std::vector<FetchCall>& calls) {
            return fetchTpoCandles(q, cutoff, [&](int64_t start, int64_t end, int64_t granularity, int limit) {
                calls.emplace_back(start, end, granularity, limit);
                CandleFetchResult result; result.ok = true;
                for (auto t = start * 1000; t < end * 1000; t += granularity * 1000) {
                    OHLCVBar bar; bar.timestamp_ms = t; bar.high = 117; bar.low = 113; bar.close = 115;
                    result.candles.push_back(bar);
                }
                return result;
            });
        };
        std::vector<FetchCall> originalCalls, selectedCalls;
        const auto originalCandles = fetch(originalFrom, originalCalls);
        const auto selectedCandles = fetch(selectedFrom, selectedCalls);
        ASSERT_TRUE(originalCandles.ok); ASSERT_TRUE(selectedCandles.ok);
        ASSERT_FALSE(originalCandles.candles.empty());
        EXPECT_EQ(selectedCalls, originalCalls);
        const int candleCount = count == 0 ? 2 : 1;
        EXPECT_EQ(originalCalls, (std::vector<FetchCall>{{day / 1000, (day + candleCount * hour) / 1000 - 1,
                                                       hour / 1000, candleCount}}));
        for (const auto kind : {Kind::TpoHistory, Kind::Live}) {
            q.kind = kind;
            const auto expected = build(q, original, originalCandles.candles, originalFrom);
            const auto actual = build(q, selected, selectedCandles.candles, selectedFrom);
            ASSERT_TRUE(expected.error.empty()) << expected.error;
            EXPECT_EQ(actual.error, expected.error);
            EXPECT_EQ(actual.messages, expected.messages);
        }
    }
}

TEST_F(TradeOverlay, CadenceClosesPreviousThenRefreshesFormingWithoutBacklog) {
    EXPECT_EQ(liveBuckets(120001, 119001, 60000), (std::vector<int64_t>{60000,120000}));
    EXPECT_EQ(liveBuckets(121001, 120001, 60000), (std::vector<int64_t>{120000}));
    EXPECT_EQ(liveBuckets(600001, 120001, 60000), (std::vector<int64_t>{540000,600000}));
    EXPECT_EQ(liveBuckets(180001, 0, 60000, 30000), (std::vector<int64_t>{150000}));
    EXPECT_EQ(kRefreshMs, 1000);
}
TEST_F(TradeOverlay, TpoHistoryRetainsGridAndHalfOpenBuckets) {
    auto q = request(); q.kind = Kind::TpoHistory; q.nowMs = day + 1800001;
    const auto result = build(q, tape()); ASSERT_TRUE(result.error.empty());
    ASSERT_EQ(result.messages.size(), 1u);
    const auto j = nlohmann::json::parse(result.messages.at(0));
    EXPECT_EQ(j.at("type"), "tpo_history_chunk"); ASSERT_EQ(j["columns"].size(), 2);
    EXPECT_EQ(j["columns"][0]["time_start"], day);
    EXPECT_EQ(j["columns"][1]["time_start"], day + 900000);
    EXPECT_EQ(j["columns"][1]["max_price"], q.grid.maxPrice);
}
TEST_F(TradeOverlay, InvalidGridAndTradeBudgetNeverYieldPartialMessages) {
    auto q = request(); q.grid.tick = std::numeric_limits<double>::quiet_NaN();
    auto r = build(q, tape()); EXPECT_FALSE(r.error.empty()); EXPECT_TRUE(r.messages.empty());
    q = request(); q.grid.rows = kMaxRows + 1;
    EXPECT_FALSE(build(q, tape()).error.empty());
    q = request(); q.kind = Kind::TpoHistory;
    std::vector<ServerDataModel::RetainedTradeSample> tooMany(kMaxTrades + 1);
    EXPECT_FALSE(build(q, tooMany).error.empty());
    q.tpoMs = 70000; EXPECT_FALSE(build(q, tape()).error.empty());
}
TEST_F(TradeOverlay, AdvertisedOverlayGridIsIndependentOfRetention) {
    const auto config = protocol::clientparse::parseServerConfig({
        {"trade_overlays", {{"retention_columns", 8192}, {"grid_height", 100}, {"tick_size", 2.5}}}});
    EXPECT_EQ(config.tradeOverlays.gridHeight,100);
    EXPECT_DOUBLE_EQ(config.tradeOverlays.tickSize,2.5);
}

TEST_F(TradeOverlay, SnapshotBudgetsOnlyRequestedWindowAndSortsOnlyMatches) {
    QTemporaryDir directory; ASSERT_TRUE(directory.isValid());
    struct RestoreDirectory {
        QString path = QDir::currentPath();
        ~RestoreDirectory() { QDir::setCurrent(path); }
    } restore;
    ASSERT_TRUE(QDir::setCurrent(directory.path()));
    ServerConfig config; config.recording.enabled = false;
    ServerDataModel model(config);
    using Trade = ServerDataModel::RetainedTradeSample;
    std::deque<Trade> retained(kMaxTrades + 1, Trade{day, 100, 1, AggressorSide::Buy});
    // Deliberately out of arrival order; both endpoints of the query are tested.
    retained.push_back({day + 119999, 111, 2, AggressorSide::Sell});
    retained.push_back({day + 120000, 119, 9, AggressorSide::Buy});
    retained.push_back({day + 60000, 115, 3, AggressorSide::Buy});
    TradeOverlayModelTest::seed(model, "BTC-USD", std::move(retained));
    std::vector<Trade> trades; int64_t retainedFrom = 0;
    ASSERT_TRUE(model.collectOverlayTrades("BTC-USD", day + 60000, day + 120000,
                                           kMaxTrades, trades, &retainedFrom));
    EXPECT_EQ(retainedFrom, day);
    ASSERT_EQ(trades.size(), 2);
    EXPECT_EQ(trades[0].timestampMs, day + 60000); EXPECT_DOUBLE_EQ(trades[0].price, 115);
    EXPECT_EQ(trades[1].timestampMs, day + 119999); EXPECT_DOUBLE_EQ(trades[1].size, 2);
    EXPECT_TRUE(model.collectOverlayTrades("BTC-USD", day + 60000, day + 120000, 2, trades));
    EXPECT_FALSE(model.collectOverlayTrades("BTC-USD", day + 60000, day + 120000, 1, trades));
    EXPECT_TRUE(trades.empty());
    EXPECT_FALSE(model.collectOverlayTrades("BTC-USD", day, day + 120000, kMaxTrades, trades));
    EXPECT_TRUE(trades.empty());
    bool limited = false;
    ASSERT_TRUE(model.collectOverlayTrades("BTC-USD", day, day + 120000, kMaxTrades, trades,
                                          &retainedFrom, OverlayTradeBudget::Newest, &limited));
    EXPECT_TRUE(limited); ASSERT_EQ(trades.size(), kMaxTrades);
    EXPECT_EQ(retainedFrom, day + 1);
    EXPECT_EQ(trades.back().timestampMs, day + 119999);
    EXPECT_EQ(trades[trades.size() - 2].timestampMs, day + 60000);
    auto q = request(); q.kind = Kind::TpoHistory; q.tpoMs = 60000;
    EXPECT_EQ(tradeWindow(q).startMs, day); EXPECT_EQ(tradeWindow(q).endMs, day + 120000);
}

TEST_F(TradeOverlay, ClosedSessionKeepsFirstHistoryPeriodAndSuppressesExtraLivePeriod) {
    constexpr int64_t hour = 3600000;
    auto q = request(); q.kind = Kind::TpoHistory; q.session = SessionManager::SessionType::NY;
    q.tpoMs = hour; q.nowMs = day + 23 * hour; q.count = 9;
    const auto history = build(q, {{day + 13 * hour, 115, 1, AggressorSide::Buy}});
    ASSERT_TRUE(history.error.empty()) << history.error;
    auto j = nlohmann::json::parse(history.messages.at(0));
    ASSERT_EQ(j["columns"].size(), 9);
    EXPECT_EQ(j["columns"][0]["time_start"], day + 13 * hour);
    EXPECT_EQ(j["columns"][8]["time_end"], day + 22 * hour);
    const auto letters = QByteArray::fromBase64(QByteArray::fromStdString(j["columns"][0]["letters"].get<std::string>()));
    EXPECT_EQ(letters[2], 'A');
    EXPECT_EQ(tradeWindow(q).endMs, day + 22 * hour);
    q.kind = Kind::Live; q.previousMs = day + 22 * hour - 1;
    for (const auto now : {day + 22 * hour, day + 23 * hour}) {
        q.nowMs = now;
        const auto live = build(q, {}); ASSERT_TRUE(live.error.empty());
        int tpoCount = 0;
        for (const auto& message : live.messages) {
            const auto col = nlohmann::json::parse(message);
            if (col["type"] != "tpo_slice") continue;
            ++tpoCount;
            EXPECT_EQ(col["time_start"], day + 21 * hour);
            EXPECT_EQ(col["time_end"], day + 22 * hour);
        }
        EXPECT_EQ(tpoCount, now == day + 22 * hour ? 1 : 0);
    }
}

TEST_F(TradeOverlay, CandleHistoryFillsOlderPeriodsAndPartialRetentionMinuteOnOwnGrid) {
    constexpr int64_t hour = 3600000;
    auto q = request(); q.kind = Kind::TpoHistory; q.session = SessionManager::SessionType::NY;
    q.tpoMs = hour; q.nowMs = day + 23 * hour; q.count = 9;
    const auto retainedFrom = day + 20 * hour + 30000;
    std::vector<std::pair<int64_t, int64_t>> pages;
    const auto candles = fetchTpoCandles(q, retainedFrom, [&](int64_t startSec, int64_t endSec, int64_t granSec, int limit) {
        pages.emplace_back(startSec * 1000, endSec * 1000);
        EXPECT_EQ(granSec, 3600);  // hourly periods from 13:00: ONE_HOUR candles
        EXPECT_LE(limit, 350); EXPECT_EQ(endSec - startSec + 1, limit * granSec);
        CandleFetchResult r; r.ok = true;
        for (auto t = startSec * 1000; t < endSec * 1000; t += granSec * 1000) {
            OHLCVBar bar; bar.timestamp_ms = t; bar.high = 117; bar.low = 113; bar.close = 115;
            r.candles.push_back(bar);
        }
        return r;
    });
    // One call covers the session up to the candle holding the first retained trade.
    ASSERT_TRUE(candles.ok); ASSERT_EQ(pages.size(), 1);
    EXPECT_EQ(pages.front().first, day + 13 * hour);
    EXPECT_EQ(pages.front().second, day + 21 * hour - 1000);
    q.requestId = "tpo-1-0";
    const auto history = build(q, {{retainedFrom, 109, 1, AggressorSide::Buy},
                                  {day + 21 * hour, 111, 2, AggressorSide::Sell}}, candles.candles, retainedFrom);
    ASSERT_TRUE(history.error.empty()) << history.error;
    const auto chunk = nlohmann::json::parse(history.messages.at(0));
    ASSERT_EQ(chunk["columns"].size(), 9);
    const auto letters = [&](int column) {
        return QByteArray::fromBase64(QByteArray::fromStdString(chunk["columns"][column]["letters"].get<std::string>()));
    };
    EXPECT_EQ(letters(0)[1], 'A'); EXPECT_EQ(letters(0)[3], 'A');
    EXPECT_EQ(letters(6)[2], 'G');
    EXPECT_EQ(letters(7)[1], 'H'); EXPECT_EQ(letters(7)[5], 'H');
    EXPECT_EQ(letters(8)[1], '\0'); EXPECT_EQ(letters(8)[4], 'I');
    EXPECT_DOUBLE_EQ(chunk["columns"][0]["max_price"].get<double>(), 120);
    EXPECT_DOUBLE_EQ(chunk["columns"][0]["tick_size"].get<double>(), 2);
    // Tape covering the whole requested window needs no REST work.
    EXPECT_TRUE(fetchTpoCandles(q, day + 13 * hour, [](auto, auto, auto, auto) {
        ADD_FAILURE() << "unnecessary candle fetch"; return CandleFetchResult{};
    }).candles.empty());
}

// Periods whose letters come from REST candles carry `approximate` on the wire; trade
// periods and live slices do not.
TEST_F(TradeOverlay, CandlePeriodsAreMarkedApproximateOnTheWire) {
    constexpr int64_t hour = 3600000;
    auto q = request(); q.kind = Kind::TpoHistory; q.session = SessionManager::SessionType::NY;
    q.tpoMs = hour; q.nowMs = day + 23 * hour; q.count = 9; q.requestId = "tpo-approx";
    const auto retainedFrom = day + 20 * hour + 30000;
    std::vector<OHLCVBar> candles;
    for (auto t = day + 13 * hour; t < day + 21 * hour; t += hour) {
        OHLCVBar bar; bar.timestamp_ms = t; bar.high = 117; bar.low = 113; bar.close = 115;
        candles.push_back(bar);
    }
    // Periods 0-6 candles only, 7 the partially retained boundary candle plus a trade, 8 trades only.
    const auto history = build(q, {{retainedFrom, 109, 1, AggressorSide::Buy},
                                   {day + 21 * hour, 111, 2, AggressorSide::Sell}}, candles, retainedFrom);
    ASSERT_TRUE(history.error.empty()) << history.error;
    const auto chunk = nlohmann::json::parse(history.messages.at(0));
    ASSERT_EQ(chunk["columns"].size(), 9);
    for (int i = 0; i < 9; ++i)
        EXPECT_EQ(chunk["columns"][i].value("approximate", false), i < 8) << "server column " << i;


    // Live slices are built from trades: never approximate. A live slice that replaces
    // a candle period with the same letters still re-uploads it as exact.
    q.kind = Kind::Live; q.nowMs = day + 21 * hour + 1; q.previousMs = day + 21 * hour - 1;
    const auto live = build(q, {{day + 20 * hour + 1, 115, 1, AggressorSide::Buy}});
    ASSERT_TRUE(live.error.empty()) << live.error;
    int liveSlices = 0;
    for (const auto& message : live.messages) {
        const auto j = nlohmann::json::parse(message);
        if (j["type"] != "tpo_slice") continue;
        ++liveSlices;
        EXPECT_EQ(j.value("approximate", true), false);
    }
    EXPECT_GT(liveSlices, 0);
}

TEST_F(TradeOverlay, RestartWithoutTradesBackfillsClosedSessionAndAnchorsGridFromCandles) {
    constexpr int64_t hour = 3600000;
    auto q = request(); q.kind = Kind::TpoHistory; q.session = SessionManager::SessionType::NY;
    q.tpoMs = hour; q.nowMs = day + 23 * hour; q.count = 9; q.grid.maxPrice = 0;
    int64_t lastEnd = 0;
    const auto candles = fetchTpoCandles(q, 0, [&](int64_t startSec, int64_t endSec, int64_t granSec, int) {
        lastEnd = endSec * 1000;
        CandleFetchResult r; r.ok = true;
        for (auto t = startSec * 1000; t < endSec * 1000; t += granSec * 1000) {
            OHLCVBar b; b.timestamp_ms = t; b.high = 117; b.low = 113; b.close = 115;
            r.candles.push_back(b);
        }
        return r;
    });
    ASSERT_TRUE(candles.ok); EXPECT_EQ(lastEnd, day + 22 * hour - 1000);
    const auto history = build(q, {}, candles.candles);
    ASSERT_TRUE(history.error.empty()) << history.error; EXPECT_TRUE(history.grid.valid());
    const auto j = nlohmann::json::parse(history.messages.at(0));
    ASSERT_EQ(j["columns"].size(), 9);
    for (int i = 0; i < 9; ++i) {
        const auto letters = QByteArray::fromBase64(QByteArray::fromStdString(j["columns"][i]["letters"].get<std::string>()));
        EXPECT_TRUE(letters.contains(char('A' + i)));
    }
    const auto failed = fetchTpoCandles(q, 0, [](auto, auto, auto, auto) {
        CandleFetchResult r; r.error = "REST unavailable"; return r;
    });
    EXPECT_FALSE(failed.ok); EXPECT_EQ(failed.error, "REST unavailable"); EXPECT_TRUE(failed.candles.empty());
}

TEST_F(TradeOverlay, CoinbaseInclusiveEndKeepsFirstCandleAcrossPages) {
    constexpr int64_t minute = 60000;
    for (const int count : {350, 371, 17}) {
        auto q = request(); q.kind = Kind::TpoHistory; q.tpoMs = minute;
        q.nowMs = day + count * minute; q.count = count;
        std::vector<int64_t> requested;
        int calls = 0;
        const auto candles = fetchTpoCandles(q, 0,
            [&](int64_t startSec, int64_t endSec, int64_t granSec, int limit) {
                ++calls;
                EXPECT_EQ(granSec, 60);
                CandleFetchResult page; page.ok = true;
                // Coinbase includes the end bucket, returns newest first, then applies limit.
                for (auto t = endSec / granSec * granSec; t >= startSec; t -= granSec) {
                    requested.push_back(t * 1000);
                    if (static_cast<int>(page.candles.size()) < limit) {
                        OHLCVBar bar; bar.timestamp_ms = t * 1000;
                        bar.high = 117; bar.low = 113; bar.close = 115;
                        page.candles.push_back(bar);
                    }
                }
                return page;
            });
        ASSERT_TRUE(candles.ok) << count << ": " << candles.error;
        EXPECT_EQ(calls, (count + 349) / 350);
        std::vector<int64_t> expected;
        for (int i = 0; i < count; ++i) expected.push_back(day + i * minute);
        std::sort(requested.begin(), requested.end());
        EXPECT_EQ(requested, expected) << "requested buckets, count=" << count;
        std::vector<int64_t> actual;
        for (const auto& bar : candles.candles) actual.push_back(bar.timestamp_ms);
        EXPECT_EQ(actual, expected) << "returned buckets, count=" << count;
        const auto history = build(q, {}, candles.candles);
        ASSERT_TRUE(history.error.empty()) << count << ": " << history.error;
        ASSERT_FALSE(history.messages.empty());
        const auto chunk = nlohmann::json::parse(history.messages.front());
        const auto letters = QByteArray::fromBase64(
            QByteArray::fromStdString(chunk["columns"][0]["letters"].get<std::string>()));
        EXPECT_TRUE(letters.contains('A')) << "first TPO period, count=" << count;
    }
}

TEST_F(TradeOverlay, CancelledCandleHistoryDoesNotFetchAnotherPageOrReturnPartialHistory) {
    auto q = request(); q.kind = Kind::TpoHistory; q.nowMs = day + 86400000; q.count = 96;
    bool stopped = false; int calls = 0;
    const auto fetch = [&](auto, auto, auto, auto) {
        ++calls; stopped = true;
        CandleFetchResult page; page.ok = true; page.candles.push_back({}); return page;
    };
    auto result = fetchTpoCandles(q, 0, fetch, [&] { return stopped; });
    EXPECT_EQ(calls, 1); EXPECT_FALSE(result.ok); EXPECT_TRUE(result.candles.empty());
    result = fetchTpoCandles(q, 0, fetch, [&] { return stopped; });
    EXPECT_EQ(calls, 1); EXPECT_FALSE(result.ok); EXPECT_TRUE(result.candles.empty());
}

TEST_F(TradeOverlay, WeeklyAndMonthlyTpoUseCoarserCentredGridVolumeProfileKeepsBase) {
    const Grid base{10, 2, 120};  // [100, 120)
    EXPECT_DOUBLE_EQ(tpoGridFor(base, SessionManager::SessionType::H24).tick, 2);
    const auto week = tpoGridFor(base, SessionManager::SessionType::W1);
    EXPECT_EQ(week.rows, 10);
    EXPECT_DOUBLE_EQ(week.tick, 10);
    EXPECT_DOUBLE_EQ(week.maxPrice, 160);  // centre 110, +/- 50, aligned to 10
    EXPECT_DOUBLE_EQ(week.minPrice(), 60);
    const auto month = tpoGridFor(base, SessionManager::SessionType::M1);
    EXPECT_DOUBLE_EQ(month.tick, 20);
    EXPECT_GE(month.minPrice(), 0);  // never below zero
    EXPECT_TRUE(month.valid());

    // Monday 2026-09-28 00:00 UTC is a W1 session open.
    constexpr int64_t monday = 1790553600000;
    auto q = request(); q.kind = Kind::Live; q.session = SessionManager::SessionType::W1;
    q.tpoMs = 3600000; q.nowMs = monday + 120001; q.previousMs = monday + 119001;
    const std::vector<ServerDataModel::RetainedTradeSample> trades{
        {monday + 60000, 115, 3, AggressorSide::Buy}, {monday + 119999, 111, 1, AggressorSide::Sell}};
    const auto result = build(q, trades);
    ASSERT_TRUE(result.error.empty()) << result.error;
    bool sawTpo = false, sawProfile = false;
    for (const auto& message : result.messages) {
        const auto j = nlohmann::json::parse(message);
        if (j["type"] == "tpo_slice") {
            sawTpo = true;
            EXPECT_DOUBLE_EQ(j["tick_size"].get<double>(), 10);
            EXPECT_DOUBLE_EQ(j["max_price"].get<double>(), 160);
            const auto letters = QByteArray::fromBase64(QByteArray::fromStdString(j["letters"].get<std::string>()));
            // 115 and 111 fall in row floor((160 - p) / 10) = 4.
            EXPECT_NE(letters[4], '\0');
            EXPECT_EQ(letters[3], '\0');
        } else if (j["type"] == "volume_profile_slice") {
            sawProfile = true;
            EXPECT_DOUBLE_EQ(j["tick_size"].get<double>(), 2);
        }
    }
    EXPECT_TRUE(sawTpo);
    EXPECT_TRUE(sawProfile);
}

TEST_F(TradeOverlay, WeekendTradeLandsInWeeklyProfileAndVolumeProfileStaysOnTheUtcDay) {
    constexpr int64_t hour = 3600000;
    constexpr int64_t monday = 1790553600000;          // 2026-09-28 00:00 UTC, W1 open
    constexpr int64_t saturday = monday + 5 * 86400000; // 2026-10-03 00:00 UTC
    auto q = request(); q.kind = Kind::TpoHistory; q.session = SessionManager::SessionType::W1;
    q.tpoMs = 4 * hour; q.nowMs = saturday + 13 * hour; q.count = 512;
    const auto history = build(q, {{saturday + 10 * hour, 115, 1, AggressorSide::Buy}});
    ASSERT_TRUE(history.error.empty()) << history.error;
    const auto j = nlohmann::json::parse(history.messages.at(0));
    EXPECT_EQ(j["grid_width"], 42);  // 7 days of 4 h periods
    bool found = false;
    for (const auto& column : j["columns"]) {
        if (column["time_start"] != saturday + 8 * hour) continue;
        const auto letters = QByteArray::fromBase64(QByteArray::fromStdString(column["letters"].get<std::string>()));
        for (char c : letters) found = found || c != '\0';
        // Saturday 08:00 is period 32 of the week; the server's letter cycles A..Z.
        for (char c : letters) if (c != '\0') EXPECT_EQ(c, 'A' + 32 % 26);
    }
    EXPECT_TRUE(found) << "Saturday trade missing from the weekly profile";

    // The client letters by period index (A-Z, a-z); weekend days are inside W1:
    const auto w = SessionManager::sessionContaining(saturday + 10 * hour, SessionManager::SessionType::W1);
    EXPECT_EQ(w.startMs, monday);
    EXPECT_EQ(w.endMs, monday + 7 * 86400000);

    // A monthly TPO selection never widens the live volume profile beyond its UTC day.
    auto live = request(); live.kind = Kind::Live; live.session = SessionManager::SessionType::M1;
    live.tpoMs = 30 * 60000; live.nowMs = saturday + 13 * hour; live.previousMs = live.nowMs - 1000;
    EXPECT_EQ(tradeWindow(live).startMs, saturday);
    const auto result = build(live, {{saturday + 12 * hour, 115, 2, AggressorSide::Buy}});
    ASSERT_TRUE(result.error.empty()) << result.error;
    bool sawVp = false;
    for (const auto& message : result.messages) {
        const auto m = nlohmann::json::parse(message);
        if (m["type"] != "volume_profile_slice") continue;
        sawVp = true;
        EXPECT_EQ(m["session_type"], static_cast<int>(SessionManager::SessionType::H24));
        EXPECT_EQ(m["session_start_ms"], saturday);
        EXPECT_EQ(m["session_end_ms"], saturday + 86400000);
    }
    EXPECT_TRUE(sawVp);
}

TEST_F(TradeOverlay, TpoHistoryChunkEchoesRequestId) {
    auto q = request(); q.kind = Kind::TpoHistory; q.nowMs = day + 1800001; q.requestId = "tpo-7-2";
    const auto tpo = build(q, tape()); ASSERT_TRUE(tpo.error.empty());
    EXPECT_EQ(nlohmann::json::parse(tpo.messages.at(0))["request_id"], "tpo-7-2");
    q.requestId.clear();
    EXPECT_FALSE(nlohmann::json::parse(build(q, tape()).messages.at(0)).contains("request_id"));
}

TEST_F(TradeOverlay, CandleFallbackUsesCoarsestAlignedGranularityAndOneCallPerWeek) {
    constexpr int64_t minute = 60000, hour = 3600000;
    EXPECT_EQ(tpoCandleGranularityMs(30 * minute, 0), 30 * minute);
    EXPECT_EQ(tpoCandleGranularityMs(15 * minute, 0), 15 * minute);
    EXPECT_EQ(tpoCandleGranularityMs(4 * hour, 0), 2 * hour);       // 6h does not divide 4h
    EXPECT_EQ(tpoCandleGranularityMs(24 * hour, 0), 24 * hour);
    EXPECT_EQ(tpoCandleGranularityMs(2 * hour, 13 * hour), hour);   // NY opens at 13:00
    EXPECT_EQ(tpoCandleGranularityMs(24 * hour, 22 * hour), 2 * hour);  // Australia 22:00
    EXPECT_EQ(tpoCandleGranularityMs(7 * minute, 0), minute);
    EXPECT_STREQ(candleGranularityName(1800), "THIRTY_MINUTE");
    EXPECT_EQ(candleGranularityName(123), nullptr);

    // A whole 7-day W1 page at 30-minute periods is one THIRTY_MINUTE call.
    constexpr int64_t monday = 1790553600000;
    auto q = request(); q.kind = Kind::TpoHistory; q.session = SessionManager::SessionType::W1;
    q.tpoMs = 30 * minute; q.nowMs = monday + 7 * 86400000 + hour; q.endMs = monday + 7 * 86400000; q.count = 336;
    int calls = 0;
    const auto candles = fetchTpoCandles(q, 0, [&](int64_t startSec, int64_t endSec, int64_t granSec, int limit) {
        ++calls;
        EXPECT_EQ(granSec, 1800); EXPECT_EQ(limit, 336);
        EXPECT_EQ(startSec * 1000, monday); EXPECT_EQ(endSec * 1000, monday + 7 * 86400000 - 1000);
        CandleFetchResult r; r.ok = true;
        for (auto t = startSec * 1000; t < endSec * 1000; t += granSec * 1000) {
            OHLCVBar b; b.timestamp_ms = t; b.high = 117; b.low = 113; b.close = 115;
            r.candles.push_back(b);
        }
        return r;
    });
    ASSERT_TRUE(candles.ok); EXPECT_EQ(calls, 1); EXPECT_EQ(candles.candles.size(), 336u);
    // Each period's letters are exactly its own candle's high/low range.
    const auto history = build(q, {}, candles.candles);
    ASSERT_TRUE(history.error.empty()) << history.error;
    const auto j = nlohmann::json::parse(history.messages.at(0));
    ASSERT_EQ(j["columns"].size(), 336);
    const auto letters = QByteArray::fromBase64(QByteArray::fromStdString(j["columns"][5]["letters"].get<std::string>()));
    const double tick = j["columns"][5]["tick_size"].get<double>();
    const double top = j["columns"][5]["max_price"].get<double>();
    for (int row = 0; row < letters.size(); ++row) {
        const double high = top - row * tick, low = high - tick;
        const bool inside = high > 113 && low <= 117;
        EXPECT_EQ(letters[row] != '\0', inside) << "row " << row;
    }
}

TEST_F(TradeOverlay, VolumeProfileFollowsIntradayTpoSessionsAndFallsBackToUtcDay) {
    using SessionManager::SessionType;
    EXPECT_EQ(volumeProfileSession(SessionType::NY), SessionType::NY);
    EXPECT_EQ(volumeProfileSession(SessionType::London), SessionType::London);
    EXPECT_EQ(volumeProfileSession(SessionType::Australia), SessionType::Australia);
    EXPECT_EQ(volumeProfileSession(SessionType::H24), SessionType::H24);
    EXPECT_EQ(volumeProfileSession(SessionType::W1), SessionType::H24);
    EXPECT_EQ(volumeProfileSession(SessionType::M1), SessionType::H24);

    constexpr int64_t hour = 3600000;
    auto q = request(); q.kind = Kind::Live; q.session = SessionType::NY; q.tpoMs = hour;
    q.nowMs = day + 15 * hour; q.previousMs = q.nowMs - 1000;
    EXPECT_EQ(tradeWindow(q).startMs, day + 13 * hour);
    const auto result = build(q, {{day + 14 * hour, 115, 2, AggressorSide::Buy}});
    ASSERT_TRUE(result.error.empty()) << result.error;
    bool sawVp = false;
    for (const auto& message : result.messages) {
        const auto m = nlohmann::json::parse(message);
        if (m["type"] != "volume_profile_slice") continue;
        sawVp = true;
        EXPECT_EQ(m["session_type"], static_cast<int>(SessionType::NY));
        EXPECT_EQ(m["session_start_ms"], day + 13 * hour);
        EXPECT_EQ(m["session_end_ms"], day + 22 * hour);
    }
    EXPECT_TRUE(sawVp);
}
