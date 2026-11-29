// Capture the production broadcaster's bytes without starting a listener.
#include "protocol/SentinelStreamServer.hpp"
#include "marketdata/auth/Authenticator.hpp"
#include "../support/TestPaths.hpp"
#include <QCoreApplication>
#include <gtest/gtest.h>
#include <thread>

struct HeatmapChunkWireTest {
    static uint64_t capture(SentinelStreamServer& server, std::function<void(const std::string&)> sink) {
        return server.registerTradingBroadcaster(std::move(sink));
    }
    static void release(SentinelStreamServer& server, uint64_t id) {
        server.unregisterTradingBroadcaster(id);
    }
};

namespace {
class TradingBroadcastWire : public testing::Test {
protected:
    int argc = 1;
    char name[24] = "trading-broadcast-wire";
    char* argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
    Authenticator auth{"/nonexistent-sentinel-test-credentials"};
    ServerConfig config;
    std::unique_ptr<ServerDataModel> model;
    std::unique_ptr<SentinelStreamServer> server;
    std::vector<std::string> frames;
    uint64_t broadcaster = 0;

    void SetUp() override {
        config.recording.enabled = false;
        config.rollerShadow.products = {"BTC-USD"};
        config.mdc.sslCaBundle = testpaths::source() + "/resources/certs/ca-bundle.crt";
        model = std::make_unique<ServerDataModel>(config);
        server = std::make_unique<SentinelStreamServer>(*model, auth, config, 0);
        broadcaster = HeatmapChunkWireTest::capture(*server, [this, caller = std::this_thread::get_id()](const auto& bytes) {
            EXPECT_EQ(std::this_thread::get_id(), caller);
            frames.push_back(bytes);
        });
    }
    void TearDown() override { HeatmapChunkWireTest::release(*server, broadcaster); }
};

TEST_F(TradingBroadcastWire, OrderUpdateBytes) {
    server->broadcastOrderUpdate({"order\"1", "BTC-USD", trading::OrderStatus::Partial,
        trading::OrderSide::Sell, 3.5, 1.25, 2.25, 101.125, 102.5, "algo\\1"});
    server->broadcastOrderUpdate({});
    EXPECT_EQ(frames, (std::vector<std::string>{
        R"({"algo_id":"algo\\1","avg_price":101.125,"filled_qty":1.25,"limit_price":102.5,"order_id":"order\"1","qty":3.5,"remaining_qty":2.25,"side":"SELL","status":"PARTIAL","symbol":"BTC-USD","type":"order_update"})",
        R"({"algo_id":"","avg_price":0.0,"filled_qty":0.0,"limit_price":0.0,"order_id":"","qty":0.0,"remaining_qty":0.0,"side":"UNKNOWN","status":"NEW","symbol":"","type":"order_update"})"}));
}

TEST_F(TradingBroadcastWire, PositionUpdateBytes) {
    server->broadcastPositionUpdate({"BTC-USD", -2.5, 101.125, -3.25, 4.5});
    server->broadcastPositionUpdate({});
    EXPECT_EQ(frames, (std::vector<std::string>{
        R"({"avg_price":101.125,"position_qty":-2.5,"realized_pnl":4.5,"symbol":"BTC-USD","type":"position_update","unrealized_pnl":-3.25})",
        R"({"avg_price":0.0,"position_qty":0.0,"realized_pnl":0.0,"symbol":"","type":"position_update","unrealized_pnl":0.0})"}));
}

TEST_F(TradingBroadcastWire, RiskOrderUpdateBytes) {
    server->broadcastRiskOrderUpdate({"BTC-USD", true, 110.25, true, 90.5});
    server->broadcastRiskOrderUpdate({});
    EXPECT_EQ(frames, (std::vector<std::string>{
        R"({"has_stop_loss":true,"has_take_profit":true,"stop_loss_price":90.5,"symbol":"BTC-USD","take_profit_price":110.25,"type":"risk_order_update"})",
        R"({"has_stop_loss":false,"has_take_profit":false,"stop_loss_price":0.0,"symbol":"","take_profit_price":0.0,"type":"risk_order_update"})"}));
}

TEST_F(TradingBroadcastWire, AlgoOrderEventBytes) {
    server->broadcastAlgoOrderEvent({"algo\n1", "order-2", "BTC-USD", trading::OrderSide::Buy,
        trading::OrderType::Market, 101.125, 2.5, trading::OrderStatus::Filled, 1'700'000'000'123});
    server->broadcastAlgoOrderEvent({});
    EXPECT_EQ(frames, (std::vector<std::string>{
        R"({"algo_id":"algo\n1","order_id":"order-2","order_type":"MARKET","price":101.125,"qty":2.5,"side":"BUY","status":"FILLED","symbol":"BTC-USD","timestamp_ms":1700000000123,"type":"algo_order_event"})",
        R"({"algo_id":"","order_id":"","order_type":"LIMIT","price":0.0,"qty":0.0,"side":"UNKNOWN","status":"NEW","symbol":"","timestamp_ms":0,"type":"algo_order_event"})"}));
}

TEST_F(TradingBroadcastWire, PnlSnapshotBytes) {
    server->broadcastPnlSnapshot({"BTC-USD", 1'700'000'000'123, -3.25, 4.5, 1.25, "algo-1"});
    server->broadcastPnlSnapshot({});
    EXPECT_EQ(frames, (std::vector<std::string>{
        R"({"algo_id":"algo-1","realized_pnl":4.5,"symbol":"BTC-USD","timestamp_ms":1700000000123,"total_pnl":1.25,"type":"pnl_snapshot","unrealized_pnl":-3.25})",
        R"({"algo_id":"","realized_pnl":0.0,"symbol":"","timestamp_ms":0,"total_pnl":0.0,"type":"pnl_snapshot","unrealized_pnl":0.0})"}));
}
} // namespace
