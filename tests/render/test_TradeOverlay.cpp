#include <gtest/gtest.h>
#include <QCoreApplication>
#include <QtEndian>
#include <cstring>
#include <QDir>
#include <QTemporaryDir>
#include "protocol/SentinelStreamClientParseHelpers.hpp"
#include "servermodel/TradeOverlayPublisher.hpp"
#include "protocol/SentinelStreamClient.hpp"
#include "render/TradeOverlayMapping.hpp"
#include "render/VolumeProfileRenderer.hpp"

#include <QSGGeometryNode>
#include <cmath>
#include <map>
#include <utility>
#include <tuple>
#include "render/TpoStreamState.hpp"
#include "render/DataProcessor.hpp"

struct TradeOverlayWireTest {
    static void receive(SentinelStreamClient& client, const nlohmann::json& msg) {
        const auto type = msg.at("type");
        if (type == "trade") client.handleTradeMessage(msg);
        else if (type == "tpo_slice") client.handleTpoSliceMessage(msg);
        else if (type == "tpo_history_chunk") client.handleTpoHistoryChunkMessage(msg);
        else if (type == "volume_profile_slice") client.handleVolumeProfileSliceMessage(msg);
    }
    static void expectTpo(SentinelStreamClient& client, const std::string& id) { client.m_expectedTpoRequestId = id; }
};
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
TEST_F(TradeOverlay, WireRoundTripRetainsOwnGridAndHalfOpenTradeBuckets) {
    const auto result = build(request(), tape()); ASSERT_TRUE(result.error.empty()) << result.error;
    SentinelStreamClient client("127.0.0.1", "0");
    std::vector<TpoSlice> tpo;
    std::vector<VolumeProfileSlice> vp;
    QObject::connect(&client, &SentinelStreamClient::tpoSliceReceived, &client, [&](auto s) { tpo.push_back(s); });
    QObject::connect(&client, &SentinelStreamClient::volumeProfileSliceReceived, &client, [&](auto s) { vp.push_back(s); });
    for (const auto& message : result.messages) {
        const auto json = nlohmann::json::parse(message);
        EXPECT_TRUE(json.at("type") == "tpo_slice" || json.at("type") == "volume_profile_slice");
        TradeOverlayWireTest::receive(client, json);
    }
    ASSERT_EQ(result.messages.size(), 2u); ASSERT_EQ(tpo.size(), 1); ASSERT_EQ(vp.size(), 1);
    EXPECT_EQ(tpo[0].letters[2], 'A'); EXPECT_EQ(tpo[0].letters[4], 'A');
    EXPECT_DOUBLE_EQ(tpo[0].tickSize, 2); EXPECT_DOUBLE_EQ(vp[0].tickSize, 2);
    EXPECT_DOUBLE_EQ(vp[0].totalVolume, 9);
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
TEST_F(TradeOverlay, MappingUsesOwnBandAndClipsOnCommonViewport) {
    TradeOverlayGrid grid{60000, 180000, 120, 2, 1};
    const auto m = mapTradeOverlay(grid, 2, 10, 0, 240000, 90, 130, {0,0,800,400});
    EXPECT_EQ(m.draw, QRectF(200,100,400,200)); EXPECT_EQ(m.source, QRectF(0,0,2,10));
    // Heatmap dimensions, tick, placement and bands are deliberately absent from this API.
    const auto zoom = mapTradeOverlay(grid, 2, 10, 90000,150000,105,115,{0,0,800,400});
    EXPECT_EQ(zoom.draw, QRectF(0,0,800,400)); EXPECT_EQ(zoom.source, QRectF(.5,2.5,1,5));
    const auto disjoint = mapTradeOverlay(grid, 2,10,0,30000,90,130,{0,0,800,400});
    EXPECT_TRUE(disjoint.draw.isEmpty());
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
    TpoStreamState state; state.setSessionType(static_cast<int>(q.session));
    ASSERT_TRUE(state.ingestSlice(day + 21 * hour, day + 22 * hour, hour, 9, 10, QByteArray(10, 'I')));
    const auto before = state.snapshot();
    EXPECT_FALSE(state.ingestSlice(day + 22 * hour, day + 23 * hour, hour, 9, 10, QByteArray(10, 'J')));
    EXPECT_EQ(state.snapshot().lastSliceStartMs, before.lastSliceStartMs);
    EXPECT_EQ(state.snapshot().pendingUploads, before.pendingUploads);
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
    SentinelStreamClient client("127.0.0.1", "0");
    TradeOverlayWireTest::expectTpo(client, "tpo-1-0");
    std::vector<TpoSlice> columns;
    QObject::connect(&client, &SentinelStreamClient::tpoSliceReceived, &client, [&](auto s) { columns.push_back(s); });
    TradeOverlayWireTest::receive(client, nlohmann::json::parse(history.messages.at(0)));
    ASSERT_EQ(columns.size(), 9);
    EXPECT_EQ(columns[0].letters[1], 'A'); EXPECT_EQ(columns[0].letters[3], 'A');
    EXPECT_EQ(columns[6].letters[2], 'G');
    EXPECT_EQ(columns[7].letters[1], 'H'); EXPECT_EQ(columns[7].letters[5], 'H');
    EXPECT_EQ(columns[8].letters[1], '\0'); EXPECT_EQ(columns[8].letters[4], 'I');
    EXPECT_DOUBLE_EQ(columns[0].maxPrice, 120); EXPECT_DOUBLE_EQ(columns[0].tickSize, 2);
    // Tape covering the whole requested window needs no REST work.
    EXPECT_TRUE(fetchTpoCandles(q, day + 13 * hour, [](auto, auto, auto, auto) {
        ADD_FAILURE() << "unnecessary candle fetch"; return CandleFetchResult{};
    }).candles.empty());
}

// Periods whose letters come from REST candles carry `approximate` from the server
// builder through the wire codec and the client store to the renderer upload; trade
// periods and live slices do not.
TEST_F(TradeOverlay, CandlePeriodsAreMarkedApproximateFromServerToClientColumns) {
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

    SentinelStreamClient client("127.0.0.1", "0");
    TradeOverlayWireTest::expectTpo(client, "tpo-approx");
    DataProcessor processor;
    QObject::connect(&client, &SentinelStreamClient::tpoSliceReceived, &processor, &DataProcessor::onTpoSliceReceived);
    std::vector<TpoSlice> slices;
    QObject::connect(&client, &SentinelStreamClient::tpoSliceReceived, &client, [&](auto s) { slices.push_back(s); });
    std::map<int, bool> columns;
    QObject::connect(&processor, &DataProcessor::tpoColumnReady, &processor,
                     [&](int x, int, int, QByteArray, int64_t, int64_t, int64_t, TradeOverlayGrid, bool approximate) {
                         columns[x] = approximate;
                     });
    TradeOverlayWireTest::receive(client, chunk);
    ASSERT_EQ(slices.size(), 9u);
    ASSERT_EQ(columns.size(), 9u);
    for (int i = 0; i < 9; ++i) {
        EXPECT_EQ(slices[size_t(i)].approximate, i < 8) << "decoded slice " << i;
        EXPECT_EQ(columns.at(i), i < 8) << "client column " << i;
    }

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
    TpoStreamState state; state.setSessionType(static_cast<int>(SessionManager::SessionType::NY));
    const QByteArray letters(10, 'H');
    std::vector<TpoStreamState::PendingUpload> uploads;
    ASSERT_TRUE(state.ingestSlice(day + 20 * hour, day + 21 * hour, hour, 9, 10, letters, true));
    state.takePendingUploads(uploads);
    ASSERT_EQ(uploads.size(), 1u); EXPECT_TRUE(uploads[0].approximate);
    ASSERT_TRUE(state.ingestSlice(day + 20 * hour, day + 21 * hour, hour, 9, 10, letters, false));
    state.takePendingUploads(uploads);
    ASSERT_EQ(uploads.size(), 1u) << "same letters, new provenance: re-upload";
    EXPECT_FALSE(uploads[0].approximate);
    ASSERT_TRUE(state.ingestSlice(day + 20 * hour, day + 21 * hour, hour, 9, 10, letters, false));
    state.takePendingUploads(uploads);
    EXPECT_TRUE(uploads.empty()) << "unchanged column: no upload";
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

TEST_F(TradeOverlay, TpoHistoryChunkWithoutTheInFlightRequestIdIsDroppedBeforeAnySlice) {
    auto q = request(); q.kind = Kind::TpoHistory; q.nowMs = day + 1800001; q.requestId = "tpo-3-0";
    const auto history = build(q, tape()); ASSERT_TRUE(history.error.empty());
    auto chunk = nlohmann::json::parse(history.messages.at(0));
    SentinelStreamClient client("127.0.0.1", "0");
    int slices = 0; QStringList replies;
    QObject::connect(&client, &SentinelStreamClient::tpoSliceReceived, &client, [&](auto) { ++slices; });
    QObject::connect(&client, &SentinelStreamClient::tpoHistoryChunkReceived, &client,
                     [&](const QString&, const QString& id, qint64, int, qint64, int) { replies << id; });
    TradeOverlayWireTest::expectTpo(client, "tpo-3-1");
    TradeOverlayWireTest::receive(client, chunk);           // stale id
    chunk.erase("request_id");
    TradeOverlayWireTest::receive(client, chunk);           // untagged
    EXPECT_EQ(slices, 0); EXPECT_TRUE(replies.isEmpty());
    chunk["request_id"] = "tpo-3-1";
    TradeOverlayWireTest::receive(client, chunk);
    EXPECT_EQ(slices, 2); EXPECT_EQ(replies, QStringList{"tpo-3-1"});
    TradeOverlayWireTest::receive(client, chunk);           // a duplicate is no longer expected
    EXPECT_EQ(slices, 2);
}

TEST_F(TradeOverlay, LiveTradeWirePreservesExchangeTimeAndNormalizesMakerSide) {
    SentinelStreamClient client("127.0.0.1", "0");
    Trade received{};
    int count = 0;
    QObject::connect(&client, &SentinelStreamClient::tradeReceived, &client,
                     [&](const Trade& t) { received = t; ++count; });
    nlohmann::json message{{"type","trade"},{"product_id","BTC-USD"},{"price",100.0},
        {"size",2.0},{"side","sell"},{"time","2026-10-03T12:34:56.789123Z"},{"trade_id","123"}};
    TradeOverlayWireTest::receive(client,message);
    ASSERT_EQ(count,1);
    EXPECT_EQ(received.product_id,"BTC-USD");
    EXPECT_EQ(received.trade_id,"123");
    EXPECT_EQ(received.price,100); EXPECT_EQ(received.size,2);
    EXPECT_EQ(std::chrono::duration_cast<std::chrono::milliseconds>(received.timestamp.time_since_epoch()).count(),1791030896789LL);
    EXPECT_EQ(received.side,AggressorSide::Buy);
    message["side"]="buy";
    TradeOverlayWireTest::receive(client,message);
    EXPECT_EQ(received.side,AggressorSide::Sell);
    message["side_basis"]="aggressor";
    TradeOverlayWireTest::receive(client,message);
    EXPECT_EQ(received.side,AggressorSide::Buy);
    message["side"]="unknown"; message["time"]="bad";
    TradeOverlayWireTest::receive(client,message);
    EXPECT_EQ(received.side,AggressorSide::Unknown);
    EXPECT_EQ(received.timestamp.time_since_epoch().count(),0);
}

TEST_F(TradeOverlay, VolumeProfileDrawsOnlyFilledBarsAndReusesStorage) {
    VolumeProfileRenderer renderer;
    QSGNode root;
    VolumeProfileState::Snapshot snap;
    snap.minPrice = 100;
    snap.tickSize = 1;
    snap.gridHeight = 8;
    const std::vector<float> bins{1, 2, 3, 4, 5, 6, 7, 8};
    const QRectF surface(20, 30, 800, 400);
    renderer.render(&root, true, surface, 100, 108, bins, snap, 1.0, true);
    auto* bars = static_cast<QSGGeometryNode*>(root.firstChild()->nextSibling());
    auto* geometry = bars->geometry();
    const auto* storage = geometry->vertexData();
    const auto* indices = geometry->indexData();

    // Exercise first allocation, fewer visible bins, disjoint prices, layer
    // off/on, and a new (smaller) profile grid. Unused triangles must never
    // connect zeroed spare vertices to a live bar.
    const auto check = [&](int filledBars) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
        ASSERT_EQ(geometry->vertexCount(), filledBars * 4);
        ASSERT_EQ(geometry->indexCount(), filledBars * 6);
#endif
        const auto* vertices = geometry->vertexDataAsColoredPoint2D();
        const auto* drawnIndices = geometry->indexDataAsUShort();
        for (int i = 0; i < geometry->indexCount(); i += 3) {
            const auto a = drawnIndices[i], b = drawnIndices[i+1], c = drawnIndices[i+2];
            ASSERT_LT(a, geometry->vertexCount());
            ASSERT_LT(b, geometry->vertexCount());
            ASSERT_LT(c, geometry->vertexCount());
            if (i >= filledBars * 6) {
                EXPECT_EQ(a, b);
                EXPECT_EQ(b, c); // Qt < 6.10 retains capacity as degenerate triangles.
                continue;
            }
            for (auto index : {a, b, c}) {
                EXPECT_GE(vertices[index].x, surface.left());
                EXPECT_LE(vertices[index].x, surface.right());
                EXPECT_TRUE(std::isfinite(vertices[index].y));
            }
        }
        EXPECT_EQ(geometry->vertexData(), storage);
        EXPECT_EQ(geometry->indexData(), indices);
        EXPECT_EQ(root.childCount(), 3);
    };
    check(8);
    renderer.render(&root, true, surface, 99, 103.5, bins, snap, 1.0, true);
    check(4);
    renderer.render(&root, true, surface, 110, 118, bins, snap, 1.0, true);
    check(0);
    renderer.render(&root, false, surface, 100, 108, bins, snap, 1.0, true);
    check(0);
    snap.gridHeight = 2;
    const std::vector<float> smaller{3, 5};
    renderer.render(&root, true, surface, 100, 108, smaller, snap, 1.0, true);
    check(2);
}

TEST_F(TradeOverlay, VolumeProfileClearsInvalidValueAreaAndRetainsGrownBuffers) {
    VolumeProfileRenderer renderer;
    QSGNode root;
    VolumeProfileState::Snapshot snap;
    snap.minPrice = 100;
    snap.tickSize = 1;
    snap.gridHeight = 4097; // exceeds the initial allocation by one bin
    snap.va.valid = true;
    snap.va.valPrice = 100;
    snap.va.vahPrice = 110;
    snap.va.pocPrice = 105;
    const std::vector<float> bins(4097, 1);
    const QRectF surface(20, 30, 800, 400);
    renderer.render(&root, true, surface, 99, 4200, bins, snap, 1.0, true);
    auto* va = static_cast<QSGGeometryNode*>(root.firstChild());
    auto* bars = static_cast<QSGGeometryNode*>(va->nextSibling());
    auto* poc = static_cast<QSGGeometryNode*>(bars->nextSibling());
    const auto* storage = bars->geometry()->vertexData();
    const auto* indices = bars->geometry()->indexData();
    snap.va.valid = false;
    snap.gridHeight = 2;
    renderer.render(&root, true, surface, 99, 4200, {1, 2}, snap, 1.0, true);
    const auto hidden = [](QSGGeometry* geometry) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
        EXPECT_EQ(geometry->vertexCount(), 0);
        EXPECT_EQ(geometry->indexCount(), 0);
#else
        const auto* data = geometry->indexDataAsUShort();
        for (int i = 0; i < geometry->indexCount(); ++i) EXPECT_EQ(data[i], 0);
#endif
    };
    hidden(va->geometry());
    hidden(poc->geometry());
    renderer.render(&root, false, surface, 99, 4200, bins, snap, 1.0, true);
    hidden(bars->geometry());
    snap.gridHeight = 4097;
    renderer.render(&root, true, surface, 99, 4200, bins, snap, 1.0, true);
    EXPECT_EQ(bars->geometry()->vertexData(), storage);
    EXPECT_EQ(bars->geometry()->indexData(), indices);
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    EXPECT_EQ(bars->geometry()->vertexCount(), 4097 * 4);
    EXPECT_EQ(bars->geometry()->indexCount(), 4097 * 6);
#endif
}


TEST_F(TradeOverlay, VolumeProfileValueAreaPinsSeventyPercentRangeAndTranslucentGreen) {
    // Top-to-bottom rows: total 100, POC row 3 (40), then row 2 (20),
    // then row 4 (15). The smallest contiguous expansion reaching 70%
    // contains 75 and stops before either next neighbouring row (10).
    const std::vector<float> bins{1, 10, 20, 40, 15, 10, 3, 1};
    VolumeProfileState::Snapshot snap;
    snap.minPrice = 100;
    snap.tickSize = 5;
    snap.gridHeight = int(bins.size());
    snap.va = VolumeProfileState::computeValueArea(bins, snap.minPrice, snap.tickSize);
    ASSERT_TRUE(snap.va.valid);
    EXPECT_DOUBLE_EQ(snap.va.totalVolume, 100);
    EXPECT_EQ(snap.va.pocRow, 3);
    EXPECT_EQ(snap.va.vahRow, 2);
    EXPECT_EQ(snap.va.valRow, 4);
    EXPECT_DOUBLE_EQ(snap.va.pocPrice, 122.5);
    EXPECT_DOUBLE_EQ(snap.va.vahPrice, 130);
    EXPECT_DOUBLE_EQ(snap.va.valPrice, 115);

    VolumeProfileRenderer renderer;
    QSGNode root;
    const QRectF surface(20, 30, 800, 400);
    const auto check = [&](double priceMin, double priceMax, float top, float bottom) {
        renderer.render(&root, true, surface, priceMin, priceMax, bins, snap, 1.0, true);
        auto* va = static_cast<QSGGeometryNode*>(root.firstChild());
        auto* geometry = va->geometry();
        ASSERT_EQ(geometry->vertexCount(), 4);
        ASSERT_EQ(geometry->indexCount(), 6);
        const auto* v = geometry->vertexDataAsColoredPoint2D();
        for (int i = 0; i < 4; ++i) {
            EXPECT_FLOAT_EQ(v[i].x, i % 2 == 0 ? 724 : 820);
            EXPECT_FLOAT_EQ(v[i].y, i < 2 ? top : bottom);
            // QSGVertexColorMaterial consumes premultiplied RGBA. Alpha 60
            // is 24% opacity; original green (60,200,100) becomes (14,47,23).
            EXPECT_EQ(v[i].r, 14);
            EXPECT_EQ(v[i].g, 47);
            EXPECT_EQ(v[i].b, 23);
            EXPECT_EQ(v[i].a, 60);
        }
        auto* bars = static_cast<QSGGeometryNode*>(va->nextSibling());
        const auto* barVertices = bars->geometry()->vertexDataAsColoredPoint2D();
        // 120..125: the bins touching the view (115..120, 125..130) clip to no height.
        const int visibleBars = priceMin == 100 ? 8 : 1;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
        EXPECT_EQ(bars->geometry()->vertexCount(), visibleBars * 4);
#endif
        for (int i = 0; i < visibleBars * 4; ++i) {
            EXPECT_EQ(barVertices[i].r, 100 * int(barVertices[i].a) / 255);
            EXPECT_EQ(barVertices[i].g, 160 * int(barVertices[i].a) / 255);
            EXPECT_EQ(barVertices[i].b, 220 * int(barVertices[i].a) / 255);
        }
        auto* poc = static_cast<QSGGeometryNode*>(bars->nextSibling());
        const auto* pocVertices = poc->geometry()->vertexDataAsColoredPoint2D();
        for (int i = 0; i < 4; ++i) {
            EXPECT_EQ(pocVertices[i].r, 240);
            EXPECT_EQ(pocVertices[i].g, 202);
            EXPECT_EQ(pocVertices[i].b, 0);
            EXPECT_EQ(pocVertices[i].a, 240);
        }
        const auto* idx = geometry->indexDataAsUShort();
        const quint16 expected[]{0, 1, 2, 1, 3, 2};
        for (int i = 0; i < 6; ++i) EXPECT_EQ(idx[i], expected[i]);
    };
    check(100, 140, 130, 280); // VA is fully visible.
    check(120, 125, 30, 430); // Both VA edges clip to the surface.
    renderer.setVaColor(QColor(40, 180, 240, 128));
    renderer.render(&root, true, surface, 100, 140, bins, snap, 1.0, true);
    const auto* v = static_cast<QSGGeometryNode*>(root.firstChild())->geometry()->vertexDataAsColoredPoint2D();
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(v[i].r, 20);
        EXPECT_EQ(v[i].g, 90);
        EXPECT_EQ(v[i].b, 120);
        EXPECT_EQ(v[i].a, 128);
    }
}


TEST_F(TradeOverlay, VolumeProfileClipsValueAreaAndPocAndHidesDisjointRects) {
    VolumeProfileRenderer renderer;
    QSGNode root;
    VolumeProfileState::Snapshot snap;
    snap.minPrice = 100;
    snap.tickSize = 5;
    snap.gridHeight = 8;
    const std::vector<float> bins{1, 10, 20, 40, 15, 10, 3, 1};
    snap.va = VolumeProfileState::computeValueArea(bins, 100, 5);
    const QRectF surface(20, 30, 800, 400);
    const auto checkRect = [&](QSGGeometryNode* node, float top, float bottom) {
        const auto* g = node->geometry();
        ASSERT_EQ(g->vertexCount(), 4);
        ASSERT_EQ(g->indexCount(), 6);
        const auto* v = g->vertexDataAsColoredPoint2D();
        for (int i = 0; i < 4; ++i) {
            EXPECT_FLOAT_EQ(v[i].y, i < 2 ? top : bottom);
            EXPECT_GE(v[i].x, surface.left());
            EXPECT_LE(v[i].x, surface.right());
        }
    };
    const auto hidden = [](QSGGeometryNode* node) {
        const auto* g = node->geometry();
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
        EXPECT_EQ(g->vertexCount(), 0);
        EXPECT_EQ(g->indexCount(), 0);
#else
        const auto* idx = g->indexDataAsUShort();
        for (int i = 0; i < g->indexCount(); ++i) EXPECT_EQ(idx[i], 0);
#endif
    };
    renderer.render(&root, true, surface, 100, 122.5, bins, snap, 1.0, true);
    auto* va = static_cast<QSGGeometryNode*>(root.firstChild());
    auto* poc = static_cast<QSGGeometryNode*>(va->nextSibling()->nextSibling());
    checkRect(va, 30, 163);
    checkRect(poc, 30, 31); // POC centred on the top edge.
    renderer.render(&root, true, surface, 122.5, 140, bins, snap, 1.0, true);
    checkRect(va, 258, 430);
    checkRect(poc, 428, 430); // POC centred on the bottom edge.
    for (const auto view : {std::pair{140.0, 160.0}, std::pair{80.0, 100.0}}) {
        renderer.render(&root, true, surface, view.first, view.second, bins, snap, 1.0, true);
        hidden(va);
        hidden(poc);
    }
    renderer.render(&root, true, surface, 100, 140, bins, snap, 1.0, true);
    checkRect(va, 130, 280); // Restores the retained geometry after hiding.
    checkRect(poc, 203, 206);
}

TEST_F(TradeOverlay, VolumeProfileCapsBarsAtUnsignedShortIndexLimit) {
    constexpr int maxBars = 16384;
    VolumeProfileRenderer renderer;
    QSGNode root;
    VolumeProfileState::Snapshot snap;
    snap.minPrice = 100;
    snap.tickSize = 1;
    snap.gridHeight = maxBars + 1;
    const std::vector<float> bins(maxBars + 1, 1);
    const QRectF surface(20, 30, 800, 400);
    renderer.render(&root, true, surface, 100, 100.0 + static_cast<double>(bins.size()), bins, snap, 1.0, true);
    auto* g = static_cast<QSGGeometryNode*>(root.firstChild()->nextSibling())->geometry();
    ASSERT_EQ(g->vertexCount(), maxBars * 4);
    ASSERT_EQ(g->indexCount(), maxBars * 6);
    const auto* idx = g->indexDataAsUShort();
    for (int bar = 0; bar < maxBars; ++bar) {
        const int first = bar * 4;
        const int expected[]{first, first+1, first+2, first+1, first+3, first+2};
        for (int i = 0; i < 6; ++i) EXPECT_EQ(int(idx[bar * 6 + i]), expected[i]);
    }
    EXPECT_EQ(idx[maxBars * 6 - 2], 65535);
}

namespace {
QStringList* g_vpLog = nullptr;
void captureVpLog(QtMsgType, const QMessageLogContext&, const QString& message) {
    if (g_vpLog && message.contains("Volume profile")) g_vpLog->append(message);
}
}

TEST_F(TradeOverlay, VolumeProfileReportsBarsDroppedAtTheIndexLimitOnce) {
    constexpr int maxBars = 16384;
    VolumeProfileRenderer renderer;
    QSGNode root;
    VolumeProfileState::Snapshot snap;
    snap.minPrice = 100;
    snap.tickSize = 1;
    snap.gridHeight = maxBars + 3;
    const std::vector<float> bins(size_t(maxBars + 3), 1);
    const QRectF surface(20, 30, 800, 400);
    QStringList log;
    g_vpLog = &log;
    const auto previous = qInstallMessageHandler(captureVpLog);
    renderer.render(&root, true, surface, 100, 100.0 + double(bins.size()), bins, snap, 1.0, true);
    renderer.render(&root, true, surface, 99, 100.0 + double(bins.size()), bins, snap, 1.0, true); // rebuilt, still capped
    snap.gridHeight = 4;
    renderer.render(&root, true, surface, 100, 104, {1, 2, 3, 4}, snap, 1.0, true); // under the cap
    qInstallMessageHandler(previous);
    g_vpLog = nullptr;
    ASSERT_EQ(log.size(), 1) << log.join('\n').toStdString();
    EXPECT_TRUE(log[0].contains("visible=16387")) << log[0].toStdString();
    EXPECT_TRUE(log[0].contains("drawn=16384")) << log[0].toStdString();
    EXPECT_TRUE(log[0].contains("dropped=3")) << log[0].toStdString();
}

TEST_F(TradeOverlay, VolumeProfileBarsClipToThePlotWithoutAPaneClip) {
    // With the CVD pane off, PaneChartLayer adds no clip node: bars straddling the top or
    // bottom of the plot must be clipped by the renderer, as the VA band and POC are.
    VolumeProfileRenderer renderer;
    QSGNode root;
    VolumeProfileState::Snapshot snap;
    snap.minPrice = 100;
    snap.tickSize = 1;
    snap.gridHeight = 8;
    const std::vector<float> bins{1, 2, 3, 4, 5, 6, 7, 8};
    const QRectF surface(20, 30, 800, 400);
    for (bool snapY : {true, false}) {
        SCOPED_TRACE(snapY);
        renderer.render(&root, true, surface, 100.5, 107.5, bins, snap, 1.0, snapY);
        auto* bars = static_cast<QSGGeometryNode*>(root.firstChild()->nextSibling());
        const auto* g = bars->geometry();
        const auto* v = g->vertexDataAsColoredPoint2D();
        const auto* idx = g->indexDataAsUShort();
        int drawn = 0;
        float top = 1e9f, bottom = -1e9f;
        for (int i = 0; i < g->indexCount(); i += 3) {
            if (idx[i] == idx[i + 1] && idx[i + 1] == idx[i + 2]) continue; // degenerate spare
            ++drawn;
            for (int k = 0; k < 3; ++k) {
                const float y = v[idx[i + k]].y;
                EXPECT_GE(y, surface.top());
                EXPECT_LE(y, surface.bottom());
                top = std::min(top, y); bottom = std::max(bottom, y);
            }
        }
        EXPECT_EQ(drawn, 16) << "all 8 bins, the two partial edge bins included";
        EXPECT_FLOAT_EQ(top, float(surface.top()));
        EXPECT_FLOAT_EQ(bottom, float(surface.bottom()));
        renderer.render(&root, true, surface, 100, 108, bins, snap, 1.0, snapY); // reset the cache key
    }
}

TEST_F(TradeOverlay, VolumeProfileDropsBarsClippedToNoHeightOnAFractionalPlotOrigin) {
    // Plot at y = 30.25: bin 107..108 lies above a 100..107 view; its bottom edge snaps
    // to 30, above the plot. Clamping must not leave an inverted bar (30.25 -> 30).
    VolumeProfileRenderer renderer;
    QSGNode root;
    VolumeProfileState::Snapshot snap;
    snap.minPrice = 100;
    snap.tickSize = 1;
    snap.gridHeight = 8;
    const std::vector<float> bins{1, 2, 3, 4, 5, 6, 7, 8};
    const QRectF surface(20, 30.25, 800, 400);
    renderer.render(&root, true, surface, 100, 107, bins, snap, 1.0, true);
    const auto* g = static_cast<QSGGeometryNode*>(root.firstChild()->nextSibling())->geometry();
    const auto* v = g->vertexDataAsColoredPoint2D();
    const auto* idx = g->indexDataAsUShort();
    int drawn = 0;
    for (int i = 0; i < g->indexCount(); i += 6) {
        if (idx[i] == idx[i + 1] && idx[i + 1] == idx[i + 2]) continue; // degenerate spare
        ++drawn;
        const auto& topLeft = v[idx[i]];
        const auto& bottomLeft = v[idx[i + 2]];
        EXPECT_GT(bottomLeft.y, topLeft.y) << "bar " << i / 6;
        EXPECT_GE(topLeft.y, float(surface.top()));
        EXPECT_LE(bottomLeft.y, float(surface.bottom()));
    }
    EXPECT_EQ(drawn, 7) << "bins 100..107 draw; 107..108 has no height left";
}

TEST_F(TradeOverlay, VolumeProfileEdgesUseDevicePixelsOnlyAtRest) {
    VolumeProfileRenderer renderer;
    QSGNode root;
    VolumeProfileState::Snapshot snap;
    snap.minPrice = 100;
    snap.tickSize = 1;
    snap.gridHeight = 8;
    snap.va.valid = true;
    snap.va.vahPrice = 106;
    snap.va.valPrice = 102;
    snap.va.pocPrice = 104.5;
    const std::vector<float> bins(8, 1);
    const QRectF surface(0, 0, 800, 400);
    for (double dpr : {1.0, 2.0}) {
        for (bool free : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "dpr=" << dpr << " free=" << free);
            renderer.render(&root, true, surface, 99.3, 109.1, bins, snap, dpr, !free);
            const auto y = [&](double price) { return (109.1 - price) / 9.8 * 400; };
            const auto edge = [&](double value) { return free ? value : std::floor(value * dpr) / dpr; };
            auto* va = static_cast<QSGGeometryNode*>(root.firstChild());
            auto* bars = static_cast<QSGGeometryNode*>(va->nextSibling());
            auto* poc = static_cast<QSGGeometryNode*>(bars->nextSibling());
            const auto check = [&](QSGGeometryNode* node, int offset, double top, double bottom) {
                const auto* v = node->geometry()->vertexDataAsColoredPoint2D() + offset;
                EXPECT_FLOAT_EQ(v[0].y, edge(top));
                EXPECT_FLOAT_EQ(v[2].y, edge(bottom));
                if (!free) {
                    EXPECT_FLOAT_EQ(v[0].y * dpr, std::round(v[0].y * dpr));
                    EXPECT_FLOAT_EQ(v[2].y * dpr, std::round(v[2].y * dpr));
                }
            };
            check(va, 0, y(106), y(102));
            for (int i = 0; i < 8; ++i) check(bars, 4 * i, y(108 - i), y(107 - i));
            check(poc, 0, y(104.5) - 1.5, y(104.5) + 1.5);
        }
    }
}
