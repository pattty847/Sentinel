#include <gtest/gtest.h>
#include "../support/TestPaths.hpp"
#include "../support/SequencedWriter.hpp"

#include "trading/AlgoBacktestAdapter.hpp"
#include "trading/AvendellaMM.hpp"
#include "trading/IBacktestStrategy.hpp"
#include "trading/MarketEventSource.hpp"
#include "trading/ReplayEngine.hpp"
#include "trading/LiveTradingSession.hpp"
#include "trading/SimulationBroker.hpp"
#include "trading/TradeDrivenExecutionModel.hpp"

#include "capture/RawCapture.hpp"
#include "roller/JournalFeed.hpp"
#include <QTemporaryDir>
#include <QProcess>
#include <QDateTime>
#include <QTimeZone>
#include <cmath>
#include <limits>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <utility>
#include <tuple>
#include <vector>

namespace {

trading::MarketEvent tradeEvent(int64_t timestampMs, double price, double qty = 1.0, std::string symbol = "BTC-USD") {
    trading::TradeEvent trade;
    trade.symbol = std::move(symbol);
    trade.price = price;
    trade.qty = qty;
    trade.timestampMs = timestampMs;

    trading::MarketEvent event;
    event.type = trading::MarketEventType::Trade;
    event.timestampMs = timestampMs;
    event.trade = trade;
    return event;
}

class ScriptedStrategy final : public trading::IBacktestStrategy {
public:
    explicit ScriptedStrategy(std::string id)
        : m_id(std::move(id)) {}

    const std::string& id() const override { return m_id; }

    void onExecutionEvent(const trading::ExecutionEvent& event) override {
        m_seenEvents.push_back(event.type);
        if (event.orderUpdate.has_value()) {
            m_orderUpdates.push_back(*event.orderUpdate);
        }
    }

    std::vector<trading::OrderIntent> onMarketEvent(const trading::MarketEvent& event,
                                                    const trading::BrokerSnapshot& snapshot) override {
        std::vector<trading::OrderIntent> intents;
        if (!event.trade.has_value()) {
            return intents;
        }

        if (m_behavior == "market_then_flatten") {
            if (!m_placed) {
                trading::OrderIntent buy;
                buy.intentId = "buy-1";
                buy.action = trading::OrderIntentAction::PlaceOrder;
                buy.symbol = snapshot.symbol;
                buy.side = trading::OrderSide::Buy;
                buy.orderType = trading::OrderType::Market;
                buy.qty = 1.0;
                buy.timestampMs = event.timestampMs;
                intents.push_back(buy);
                m_placed = true;
            } else if (!m_flattened && snapshot.position.has_value() && snapshot.position->netQty > 0.0) {
                trading::OrderIntent flatten;
                flatten.intentId = "flatten-1";
                flatten.action = trading::OrderIntentAction::Flatten;
                flatten.symbol = snapshot.symbol;
                flatten.timestampMs = event.timestampMs;
                intents.push_back(flatten);
                m_flattened = true;
            }
        } else if (m_behavior == "resting_limit") {
            if (!m_placed) {
                trading::OrderIntent buy;
                buy.intentId = "limit-1";
                buy.action = trading::OrderIntentAction::PlaceOrder;
                buy.symbol = snapshot.symbol;
                buy.side = trading::OrderSide::Buy;
                buy.orderType = trading::OrderType::Limit;
                buy.qty = 1.0;
                buy.price = event.trade->price - 1.0;
                buy.hasPrice = true;
                buy.timestampMs = event.timestampMs;
                intents.push_back(buy);
                m_placed = true;
            }
        } else if (m_behavior == "cancel_before_fill") {
            if (!m_placed) {
                trading::OrderIntent buy;
                buy.intentId = "limit-cancel";
                buy.action = trading::OrderIntentAction::PlaceOrder;
                buy.symbol = snapshot.symbol;
                buy.side = trading::OrderSide::Buy;
                buy.orderType = trading::OrderType::Limit;
                buy.qty = 1.0;
                buy.price = event.trade->price - 1.0;
                buy.hasPrice = true;
                buy.timestampMs = event.timestampMs;
                intents.push_back(buy);
                m_placed = true;
            } else if (!m_canceled) {
                for (const auto& order : snapshot.openOrders) {
                    if (order.status == trading::OrderStatus::Open) {
                        trading::OrderIntent cancel;
                        cancel.intentId = "cancel-1";
                        cancel.action = trading::OrderIntentAction::CancelOrder;
                        cancel.symbol = snapshot.symbol;
                        cancel.targetOrderId = order.id;
                        cancel.timestampMs = event.timestampMs;
                        intents.push_back(cancel);
                        m_canceled = true;
                        break;
                    }
                }
            }
        }
        return intents;
    }

    void setBehavior(std::string behavior) { m_behavior = std::move(behavior); }

    const std::vector<trading::OrderUpdate>& orderUpdates() const { return m_orderUpdates; }

private:
    std::string m_id;
    std::string m_behavior;
    bool m_placed = false;
    bool m_flattened = false;
    bool m_canceled = false;
    std::vector<trading::ExecutionEventType> m_seenEvents;
    std::vector<trading::OrderUpdate> m_orderUpdates;
};

trading::BacktestResult runBacktest(std::vector<trading::MarketEvent> events,
                                    trading::IBacktestStrategy& strategy,
                                    const std::string& symbol = "BTC-USD") {
    trading::VectorMarketEventSource source(std::move(events));
    trading::SimulationBroker broker(
        {},
        std::make_unique<trading::TradeDrivenExecutionModel>(),
        0.0);
    trading::BacktestConfig config;
    config.symbol = symbol;
    config.strategyId = strategy.id();
    trading::ReplayEngine replay;
    return replay.run(source, strategy, broker, config);
}

} // namespace

TEST(BacktestCore, MarketOrderLifecycleAndPnlAreDeterministic) {
    ScriptedStrategy strategy("Scripted");
    strategy.setBehavior("market_then_flatten");

    auto result = runBacktest({
        tradeEvent(1000, 100.0),
        tradeEvent(2000, 110.0),
    }, strategy);

    EXPECT_EQ(result.summary.fillCount, 2);
    EXPECT_DOUBLE_EQ(result.summary.realizedPnl, 10.0);
    ASSERT_FALSE(result.pnlCurve.empty());
    EXPECT_EQ(result.pnlCurve.back().timestampMs, 2000);
}

TEST(BacktestCore, RestingLimitOrderFillsOnLaterTrade) {
    ScriptedStrategy strategy("LimitStrategy");
    strategy.setBehavior("resting_limit");

    auto result = runBacktest({
        tradeEvent(1000, 100.0),
        tradeEvent(2000, 99.0),
    }, strategy);

    bool sawOpen = false;
    bool sawFill = false;
    for (const auto& update : result.orderLifecycleLog) {
        sawOpen = sawOpen || update.status == trading::OrderStatus::Open;
        sawFill = sawFill || update.status == trading::OrderStatus::Filled;
    }
    EXPECT_TRUE(sawOpen);
    EXPECT_TRUE(sawFill);
}

TEST(BacktestCore, CancelPreventsLaterLimitFill) {
    ScriptedStrategy strategy("CancelStrategy");
    strategy.setBehavior("cancel_before_fill");

    auto result = runBacktest({
        tradeEvent(1000, 100.0),
        tradeEvent(1500, 100.5),
        tradeEvent(2000, 99.0),
    }, strategy);

    bool sawCancel = false;
    bool sawFill = false;
    for (const auto& update : result.orderLifecycleLog) {
        sawCancel = sawCancel || update.status == trading::OrderStatus::Canceled;
        sawFill = sawFill || update.status == trading::OrderStatus::Filled;
    }
    EXPECT_TRUE(sawCancel);
    EXPECT_FALSE(sawFill);
}

TEST(BacktestCore, ReplayResultIsStableAcrossRuns) {
    ScriptedStrategy first("Deterministic");
    first.setBehavior("market_then_flatten");
    auto firstResult = runBacktest({
        tradeEvent(1000, 100.0),
        tradeEvent(2000, 101.0),
        tradeEvent(3000, 102.0),
    }, first);

    ScriptedStrategy second("Deterministic");
    second.setBehavior("market_then_flatten");
    auto secondResult = runBacktest({
        tradeEvent(1000, 100.0),
        tradeEvent(2000, 101.0),
        tradeEvent(3000, 102.0),
    }, second);

    EXPECT_EQ(firstResult.summary.eventCount, secondResult.summary.eventCount);
    EXPECT_EQ(firstResult.summary.fillCount, secondResult.summary.fillCount);
    EXPECT_DOUBLE_EQ(firstResult.summary.totalPnl, secondResult.summary.totalPnl);
    ASSERT_EQ(firstResult.orderLifecycleLog.size(), secondResult.orderLifecycleLog.size());
    for (std::size_t i = 0; i < firstResult.orderLifecycleLog.size(); ++i) {
        EXPECT_EQ(firstResult.orderLifecycleLog[i].status, secondResult.orderLifecycleLog[i].status);
        EXPECT_EQ(firstResult.orderLifecycleLog[i].orderId, secondResult.orderLifecycleLog[i].orderId);
    }
}

TEST(BacktestCore, DefaultBrokerKeepsFullHistoryAndDrawdown) {
    using Type = trading::ExecutionEventType;
    trading::SimulationBroker broker({}, std::make_unique<trading::TradeDrivenExecutionModel>(), 0.0);
    std::vector<trading::ExecutionEvent> emitted;
    const auto keep = [&emitted](std::vector<trading::ExecutionEvent> events) {
        emitted.insert(emitted.end(), events.begin(), events.end());
    };
    keep(broker.onMarketEvent(tradeEvent(1000, 100.0)));
    trading::OrderIntent buy;
    buy.intentId = "buy-1";
    buy.symbol = "BTC-USD";
    buy.side = trading::OrderSide::Buy;
    buy.qty = 1.0;
    buy.timestampMs = 1500;
    keep(broker.submitIntents({buy}));
    trading::OrderIntent risk;
    risk.action = trading::OrderIntentAction::SetAttachedRisk;
    risk.symbol = "BTC-USD";
    risk.hasTakeProfit = true;
    risk.takeProfitPrice = 125.0;
    risk.timestampMs = 1600;
    keep(broker.submitIntents({risk}));
    trading::OrderIntent cancel;
    cancel.intentId = "cancel-1";
    cancel.action = trading::OrderIntentAction::CancelOrder;
    cancel.symbol = "BTC-USD";
    cancel.targetOrderId = "ord-404";
    cancel.timestampMs = 1700;
    keep(broker.submitIntents({cancel}));
    keep(broker.onMarketEvent(tradeEvent(2000, 120.0)));
    keep(broker.onMarketEvent(tradeEvent(3000, 90.0)));
    keep(broker.onMarketEvent(tradeEvent(4000, 130.0)));  // take profit exits at 125

    trading::BacktestConfig config;
    config.symbol = "BTC-USD";
    config.strategyId = "Scripted";
    const auto result = broker.buildResult(config);

    std::vector<Type> logged;
    for (const auto& event : result.executionEvents) logged.push_back(event.type);
    EXPECT_EQ(logged, (std::vector<Type>{
        Type::OrderAccepted, Type::OrderFilled, Type::PositionUpdated, Type::PnlSnapshot,  // buy
        Type::RiskUpdated, Type::TradeRejected,
        Type::PositionUpdated, Type::PnlSnapshot,  // 120
        Type::PositionUpdated, Type::PnlSnapshot,  // 90
        Type::OrderAccepted, Type::OrderFilled,    // 130: mark, then exit
        Type::PositionUpdated, Type::PositionUpdated, Type::PnlSnapshot, Type::PnlSnapshot, Type::RiskUpdated}));
    ASSERT_EQ(emitted.size(), logged.size());
    for (std::size_t i = 0; i < emitted.size(); ++i) EXPECT_EQ(emitted[i].type, logged[i]) << i;

    ASSERT_EQ(result.marketEvents.size(), 4u);
    EXPECT_DOUBLE_EQ(result.marketEvents[2].trade->price, 90.0);
    EXPECT_EQ(result.orderLifecycleLog.size(), 4u);
    EXPECT_EQ(result.fillLog.size(), 2u);
    EXPECT_EQ(result.positionTimeline.size(), 5u);
    EXPECT_EQ(result.riskOrderLog.size(), 2u);
    std::vector<double> curve;
    for (const auto& point : result.pnlCurve) curve.push_back(point.totalPnl);
    EXPECT_EQ(curve, (std::vector<double>{0.0, 20.0, -10.0, 30.0, 25.0}));

    EXPECT_EQ(result.summary.symbol, "BTC-USD");
    EXPECT_EQ(result.summary.strategyId, "Scripted");
    EXPECT_EQ(result.summary.startedAtMs, 1000);
    EXPECT_EQ(result.summary.finishedAtMs, 4000);
    EXPECT_EQ(result.summary.eventCount, 4);
    EXPECT_EQ(result.summary.orderEventCount, 4);
    EXPECT_EQ(result.summary.fillCount, 2);
    EXPECT_DOUBLE_EQ(result.summary.realizedPnl, 25.0);
    EXPECT_DOUBLE_EQ(result.summary.unrealizedPnl, 0.0);
    EXPECT_DOUBLE_EQ(result.summary.totalPnl, 25.0);
    EXPECT_DOUBLE_EQ(result.summary.maxDrawdown, 30.0);
}

TEST(BacktestCore, DefaultBrokerKeepsRiskTickRejectionInHistory) {
    // 100% slippage: the stop's market exit would fill at zero, so the broker refuses it.
    trading::SimulationBroker broker([](const std::string&) { return 100.0; },
                                     std::make_unique<trading::TradeDrivenExecutionModel>(), 10000.0);
    trading::OrderIntent buy;
    buy.symbol = "BTC-USD";
    buy.side = trading::OrderSide::Buy;
    buy.qty = 1.0;
    broker.submitIntents({buy});
    trading::OrderIntent risk;
    risk.action = trading::OrderIntentAction::SetAttachedRisk;
    risk.symbol = "BTC-USD";
    risk.hasStopLoss = true;
    risk.stopLossPrice = 150.0;
    broker.submitIntents({risk});
    broker.onMarketEvent(tradeEvent(1234, 140.0));
    broker.onMarketEvent(tradeEvent(1235, 139.0));

    std::vector<trading::TradeRejection> logged;
    for (const auto& event : broker.buildResult({}).executionEvents) {
        if (event.type != trading::ExecutionEventType::TradeRejected) continue;
        ASSERT_TRUE(event.rejection.has_value());
        logged.push_back(*event.rejection);
    }
    ASSERT_EQ(logged.size(), 1u) << "one refusal per trigger, kept in the replay history";
    EXPECT_EQ(logged[0].reason, "invalid_fill_price");
    EXPECT_EQ(logged[0].symbol, "BTC-USD");
    EXPECT_EQ(logged[0].timestampMs, 1234);
}

TEST(BacktestCore, AvendellaRunsThroughAdapter) {
    trading::AlgoParams params;
    params.spreadBps = 10.0;
    params.orderQty = 1.0;
    params.maxPositionQty = 5.0;
    params.skewBps = 0.0;

    trading::AlgoBacktestAdapter strategy(
        std::make_unique<trading::AvendellaMM>(),
        "BTC-USD",
        params);

    auto result = runBacktest({
        tradeEvent(1000, 100.0),
        tradeEvent(2000, 100.0),
        tradeEvent(3000, 101.0),
    }, strategy);

    EXPECT_FALSE(result.orderLifecycleLog.empty());
    bool sawOpen = false;
    for (const auto& update : result.orderLifecycleLog) {
        sawOpen = sawOpen || update.status == trading::OrderStatus::Open;
    }
    EXPECT_TRUE(sawOpen);
}

TEST(BacktestCore, CsvTradeEventSourceParsesRows) {
    std::istringstream input(
        "timestamp_ms,symbol,price,qty\n"
        "1000,BTC-USD,100.0,1.5\n");

    trading::CsvTradeEventSource source(input);
    auto event = source.next();
    ASSERT_TRUE(event.has_value());
    ASSERT_TRUE(event->trade.has_value());
    EXPECT_EQ(event->trade->symbol, "BTC-USD");
    EXPECT_DOUBLE_EQ(event->trade->price, 100.0);
    EXPECT_DOUBLE_EQ(event->trade->qty, 1.5);
}

TEST(BacktestCore, LiveTradingSessionProcessesManualCommand) {
    trading::LiveTradingSession session(
        [](const std::string&) { return 100.0; },
        0.0);

    trading::TradingResult captured;
    std::vector<trading::AlgoOrderEvent> algoEvents;
    session.setResultCallback([&](trading::TradingResult result, std::vector<trading::AlgoOrderEvent> events) {
        captured = std::move(result);
        algoEvents = std::move(events);
    });

    trading::TradeCommand cmd;
    cmd.commandId = "manual-1";
    cmd.action = trading::TradeAction::PlaceOrder;
    cmd.symbol = "BTC-USD";
    cmd.side = trading::OrderSide::Buy;
    cmd.orderType = trading::OrderType::Market;
    cmd.qty = 1.0;
    cmd.timestamp = 1000;

    session.processTradeCommand(cmd);

    EXPECT_FALSE(captured.orderUpdates.empty());
    EXPECT_FALSE(captured.positionUpdates.empty());
    EXPECT_TRUE(algoEvents.empty());
}

TEST(BacktestCore, LiveTradingSessionRunsAvendellaOnTradeTicks) {
    trading::LiveTradingSession session(
        [](const std::string&) { return 100.0; },
        0.0);
    session.registerAlgo(std::make_unique<trading::AvendellaMM>());

    trading::AlgoParams params;
    params.spreadBps = 10.0;
    params.orderQty = 1.0;
    params.maxPositionQty = 5.0;
    params.skewBps = 0.0;
    ASSERT_TRUE(session.startAlgo("AvendellaMM", "BTC-USD", params));

    trading::TradingResult captured;
    std::vector<trading::AlgoOrderEvent> algoEvents;
    session.setResultCallback([&](trading::TradingResult result, std::vector<trading::AlgoOrderEvent> events) {
        captured = std::move(result);
        algoEvents = std::move(events);
    });

    session.onTradeTick("BTC-USD", 100.0, 1000);

    EXPECT_FALSE(captured.orderUpdates.empty());
    EXPECT_FALSE(algoEvents.empty());
}

TEST(BacktestCore, LiveTradingSessionTakeProfitClosesPositionAndClearsSiblingRisk) {
    trading::LiveTradingSession session(
        [](const std::string&) { return 100.0; },
        0.0);

    trading::TradingResult captured;
    session.setResultCallback([&](trading::TradingResult result, std::vector<trading::AlgoOrderEvent>) {
        captured = std::move(result);
    });

    trading::TradeCommand entry;
    entry.commandId = "entry-1";
    entry.action = trading::TradeAction::PlaceOrder;
    entry.symbol = "BTC-USD";
    entry.side = trading::OrderSide::Buy;
    entry.orderType = trading::OrderType::Market;
    entry.qty = 1.0;
    entry.timestamp = 1000;
    session.processTradeCommand(entry);

    trading::TradeCommand risk;
    risk.commandId = "risk-1";
    risk.action = trading::TradeAction::SetAttachedRisk;
    risk.symbol = "BTC-USD";
    risk.hasTakeProfit = true;
    risk.takeProfitPrice = 110.0;
    risk.hasStopLoss = true;
    risk.stopLossPrice = 95.0;
    risk.timestamp = 1100;
    session.processTradeCommand(risk);
    ASSERT_FALSE(captured.riskOrderUpdates.empty());
    EXPECT_TRUE(captured.riskOrderUpdates.back().hasTakeProfit);
    EXPECT_TRUE(captured.riskOrderUpdates.back().hasStopLoss);

    session.onTradeTick("BTC-USD", 110.0, 1200);

    ASSERT_FALSE(captured.positionUpdates.empty());
    EXPECT_DOUBLE_EQ(captured.positionUpdates.back().positionQty, 0.0);
    ASSERT_FALSE(captured.riskOrderUpdates.empty());
    EXPECT_FALSE(captured.riskOrderUpdates.back().hasTakeProfit);
    EXPECT_FALSE(captured.riskOrderUpdates.back().hasStopLoss);
}

TEST(BacktestCore, LiveTradingSessionStopLossUsesStopMarketExit) {
    trading::LiveTradingSession session(
        [](const std::string&) { return 100.0; },
        10.0);

    trading::TradingResult captured;
    session.setResultCallback([&](trading::TradingResult result, std::vector<trading::AlgoOrderEvent>) {
        captured = std::move(result);
    });

    trading::TradeCommand entry;
    entry.commandId = "entry-2";
    entry.action = trading::TradeAction::PlaceOrder;
    entry.symbol = "BTC-USD";
    entry.side = trading::OrderSide::Buy;
    entry.orderType = trading::OrderType::Market;
    entry.qty = 1.0;
    entry.timestamp = 1000;
    session.processTradeCommand(entry);

    trading::TradeCommand risk;
    risk.commandId = "risk-2";
    risk.action = trading::TradeAction::SetAttachedRisk;
    risk.symbol = "BTC-USD";
    risk.hasStopLoss = true;
    risk.stopLossPrice = 95.0;
    risk.timestamp = 1100;
    session.processTradeCommand(risk);

    session.onTradeTick("BTC-USD", 94.0, 1200);

    ASSERT_FALSE(captured.orderUpdates.empty());
    EXPECT_EQ(captured.orderUpdates.back().status, trading::OrderStatus::Filled);
    EXPECT_NEAR(captured.orderUpdates.back().avgPrice, 93.906, 1e-6);
    ASSERT_FALSE(captured.positionUpdates.empty());
    EXPECT_DOUBLE_EQ(captured.positionUpdates.back().positionQty, 0.0);
}

namespace {
namespace capture = sentinel::capture;
constexpr int64_t JournalEpoch = 1791331200000; // 2026-10-07 UTC
capture::WriterConfig journalConfig(const QTemporaryDir& temp) {
    capture::WriterConfig c;
    c.root = temp.path();
    c.fsyncBlocks = 0;
    return c;
}
nlohmann::json journalMetadata() {
    return {{"product_metadata", {{"product_id", "BTC-USD"}, {"quote_increment", "0.01"},
                                   {"base_increment", "0.00000001"}}}};
}
capture::Record journalRecord(int64_t ms, capture::Kind kind, std::string payload = "{}", uint64_t connection = 1) {
    return {kind, {ms * 1'000'000, ms * 1'000'000}, connection, std::move(payload)};
}
std::string tradesFrame(const std::string& id, int64_t ms, const std::string& side = "BUY",
                       bool nested = false, const std::string& product = "BTC-USD") {
    const auto time = QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC).toString("yyyy-MM-ddTHH:mm:ss.zzz").toStdString() + "456Z";
    const auto trades = nlohmann::json::array({{{"product_id", product}, {"trade_id", id},
                                              {"time", time}, {"side", side}, {"price", "123.45"}, {"size", "0.75"}}});
    nlohmann::json j = {{"channel", "market_trades"}};
    if (nested) j["events"] = nlohmann::json::array({{{"trades", trades}}});
    else j["trades"] = trades;
    return j.dump();
}
}

TEST(BacktestCore, B1JournalTradesIdentitySideAndMilliseconds) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch, capture::Kind::Frame, "not JSON l2_data"));
        writer.append(journalRecord(JournalEpoch + 123, capture::Kind::Frame, tradesFrame("p1", JournalEpoch + 123)));
        writer.append(journalRecord(JournalEpoch + 124, capture::Kind::Frame, tradesFrame("p2", JournalEpoch + 124, "SELL", true)));
        writer.append(journalRecord(JournalEpoch + 125, capture::Kind::Frame, tradesFrame("foreign", JournalEpoch + 125, "BUY", false, "ETH-USD")));
        writer.close();
    }
    trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", JournalEpoch, JournalEpoch + 1000);
    auto e = source.next(); ASSERT_TRUE(e && e->trade);
    EXPECT_EQ(e->trade->tradeId, "p1");
    EXPECT_EQ(e->trade->timestampMs, JournalEpoch + 123);
    EXPECT_EQ(e->trade->side, AggressorSide::Sell);
    EXPECT_DOUBLE_EQ(e->trade->price, 123.45);
    EXPECT_DOUBLE_EQ(e->trade->qty, 0.75);
    e = source.next(); ASSERT_TRUE(e && e->trade);
    EXPECT_EQ(e->trade->tradeId, "p2");
    EXPECT_EQ(e->trade->side, AggressorSide::Buy);
    EXPECT_FALSE(source.next());
}

TEST(BacktestCore, KalshiJournalTradeHistoryRefusesInsteadOfReturningEmpty) {
    for (bool empty : {false, true}) {
        SCOPED_TRACE(empty);
        QTemporaryDir temp;
        ASSERT_TRUE(temp.isValid());
        const nlohmann::json metadata = {{"venue", "kalshi"},
            {"product_metadata", {{"product_id", "BTC-USD"}}},
            {"instrument", {{"price_min", "0.0000"}, {"price_max", "1.0000"}, {"size_increment", "0.01"},
                {"price_ranges", nlohmann::json::array({{{"start", "0.0000"}, {"end", "1.0000"}, {"step", "0.0001"}}})}}}};
        {
            capture::Writer writer(journalConfig(temp), metadata);
            writer.append(journalRecord(JournalEpoch, capture::Kind::CaptureStarted));
            if (!empty) writer.append(journalRecord(JournalEpoch + 1, capture::Kind::Frame,
                R"({"type":"trade","msg":{"market_ticker":"BTC-USD","yes_price_dollars":"0.5600","count_fp":"1.00","taker_side":"yes","trade_id":"k1","ts_ms":1791331200001}})"));
            writer.close();
        }
        try {
            auto source = trading::openTradeHistory("BTC-USD", JournalEpoch, JournalEpoch + 1000,
                                                    temp.path().toStdString());
            while (source->next()) {}
            FAIL() << "Kalshi trade history silently accepted";
        } catch (const std::runtime_error& error) {
            EXPECT_STREQ(error.what(), "Kalshi journal trade history is not supported");
        }
    }
}

TEST(BacktestCore, B2WindowStartsInEarlierFileAndToIsExclusive) {
    QTemporaryDir temp;
    const auto from = JournalEpoch + 30 * 60 * 1000, to = JournalEpoch + 2 * 60 * 60 * 1000;
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch, capture::Kind::Frame, tradesFrame("before", from - 1)));
        writer.append(journalRecord(from + 1, capture::Kind::Frame, tradesFrame("inside", from + 1)));
        writer.append(journalRecord(JournalEpoch + 60 * 60 * 1000, capture::Kind::Frame, tradesFrame("at-to", to)));
        writer.close();
    }
    trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", from, to);
    const auto e = source.next(); ASSERT_TRUE(e && e->trade);
    EXPECT_EQ(e->trade->tradeId, "inside");
    EXPECT_FALSE(source.next());
}

TEST(BacktestCore, B3TransportGapsAndConnectionBoundaries) {
    QTemporaryDir temp;
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch, capture::Kind::TransportUp));
        writer.append(journalRecord(JournalEpoch + 10, capture::Kind::TransportDown));
        writer.append(journalRecord(JournalEpoch + 20, capture::Kind::TransportUp));
        writer.close();
    }
    trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", JournalEpoch, JournalEpoch + 100);
    EXPECT_FALSE(source.next());
    const std::vector<std::pair<int64_t, int64_t>> expected{{JournalEpoch + 10, JournalEpoch + 20}};
    EXPECT_EQ(source.gaps(), expected);
}

TEST(BacktestCore, B4JournalFeedAggressorParity) {
    QTemporaryDir temp;
    {
        testsupport::SequencedWriter writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch, capture::Kind::TransportUp));
        writer.append(journalRecord(JournalEpoch + 123, capture::Kind::Frame, tradesFrame("p1", JournalEpoch + 123)));
        writer.append(journalRecord(JournalEpoch + 124, capture::Kind::Frame, tradesFrame("p2", JournalEpoch + 124, "SELL", true)));
        writer.close();
    }
    using Identity = std::tuple<std::string, AggressorSide, int64_t>;
    std::vector<Identity> actual, expected;
    sentinel::roller::JournalFeed feed("BTC-USD");
    feed.onTrade = [&](const Trade& t) { expected.emplace_back(t.trade_id, t.side,
        std::chrono::duration_cast<std::chrono::milliseconds>(t.timestamp.time_since_epoch()).count()); };
    sentinel::roller::JournalReader reader(temp.path().toStdString(), "BTC-USD");
    sentinel::roller::JournalRecord record;
    while (reader.next(record)) feed.apply(record);
    trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", JournalEpoch, JournalEpoch + 1000);
    while (auto e = source.next()) actual.emplace_back(e->trade->tradeId, e->trade->side, e->timestampMs);
    ASSERT_EQ(actual.size(), 2u);
    ASSERT_EQ(expected.size(), 2u);
    EXPECT_EQ(actual[0], (Identity{"p1", AggressorSide::Sell, JournalEpoch + 123}));
    EXPECT_EQ(actual[1], (Identity{"p2", AggressorSide::Buy, JournalEpoch + 124}));
    EXPECT_EQ(actual, expected);
}

TEST(BacktestCore, B5HistoryUsesOnlyJournalAcrossMissingDays) {
    QTemporaryDir journal;
    constexpr int64_t day = 86'400'000;
    {
        capture::Writer writer(journalConfig(journal), journalMetadata());
        writer.append(journalRecord(JournalEpoch, capture::Kind::Frame, tradesFrame("d1", JournalEpoch)));
        writer.append(journalRecord(JournalEpoch + 2 * day, capture::Kind::Frame, tradesFrame("d3", JournalEpoch + 2 * day)));
        writer.close();
    }
    auto source = trading::openTradeHistory("BTC-USD", JournalEpoch, JournalEpoch + 3 * day,
                                           journal.path().toStdString());
    std::vector<std::string> ids, sources;
    while (const auto e = source->next()) { ids.push_back(e->trade->tradeId); sources.emplace_back(source->sourceName()); }
    EXPECT_EQ(ids, (std::vector<std::string>{"d1", "d3"}));
    EXPECT_EQ(sources, (std::vector<std::string>{"journal", "journal"}));
}

TEST(BacktestCore, OpenJournalStopsWithoutPolling) {
    QTemporaryDir journal;
    capture::Writer writer(journalConfig(journal), journalMetadata());
    writer.append(journalRecord(JournalEpoch, capture::Kind::Frame, tradesFrame("open", JournalEpoch)));
    writer.flush();
    trading::JournalTradeEventSource source(journal.path().toStdString(), "BTC-USD", JournalEpoch, JournalEpoch + 1000);
    ASSERT_TRUE(source.next());
    EXPECT_FALSE(source.next());
    EXPECT_FALSE(source.next());
}

TEST(BacktestCore, B7CliHistoryDumpAndPositionalCsv) {
    QTemporaryDir temp;
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch + 1000, capture::Kind::Frame, tradesFrame("cli", JournalEpoch + 1000)));
        writer.close();
    }
    QProcess process;
    process.start(testpaths::qenv("BACKTEST_CLI"), {"--product", "BTC-USD", "--from", "2026-10-07T00:00:00Z",
        "--to", "2026-10-07T01:00:00Z", "--journal", temp.path(), "--dump"});
    ASSERT_TRUE(process.waitForFinished(10000));
    EXPECT_EQ(process.exitCode(), 0) << process.readAllStandardError().toStdString();
    const auto dump = process.readAllStandardOutput();
    EXPECT_TRUE(dump.contains("trade_id,ms,price,size,side,source"));
    EXPECT_TRUE(dump.contains("\"cli\",1791331201000,"));
    const auto csv = temp.path() + "/trades.csv";
    { std::ofstream out(csv.toStdString()); out << "timestamp_ms,symbol,price,qty\n1000,BTC-USD,100,1\n"; }
    process.start(testpaths::qenv("BACKTEST_CLI"), {csv, "BTC-USD"});
    ASSERT_TRUE(process.waitForFinished(10000));
    EXPECT_EQ(process.exitCode(), 0);
    EXPECT_TRUE(process.readAllStandardOutput().contains("events=1"));
    process.start(testpaths::qenv("BACKTEST_CLI"), {"--product", "BTC-USD", "--from", "2026-10-07",
        "--to", "2026-10-08", "--journal", temp.path(), "--dump"});
    ASSERT_TRUE(process.waitForFinished(10000)); EXPECT_EQ(process.exitCode(), 0);
    EXPECT_TRUE(process.readAllStandardOutput().contains("\"cli\""));
    process.start(testpaths::qenv("BACKTEST_CLI"), {"--product", "BTC-USD", "--from", "2026-10-07T00:00:00",
        "--to", "2026-10-08", "--dump"});
    ASSERT_TRUE(process.waitForFinished(10000)); EXPECT_NE(process.exitCode(), 0);
}

TEST(BacktestCore, JournalConnectionChangeAndCaptureStopAreGaps) {
    QTemporaryDir temp;
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch, capture::Kind::TransportUp));
        writer.append(journalRecord(JournalEpoch + 10, capture::Kind::Frame, tradesFrame("a", JournalEpoch + 10)));
        writer.append(journalRecord(JournalEpoch + 20, capture::Kind::TransportUp, "{}", 2));
        writer.append(journalRecord(JournalEpoch + 30, capture::Kind::CaptureStopped, "{}", 2));
        writer.close();
    }
    trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", JournalEpoch, JournalEpoch + 100);
    ASSERT_TRUE(source.next()); EXPECT_FALSE(source.next());
    EXPECT_EQ(source.gaps(), (std::vector<std::pair<int64_t, int64_t>>{
        {JournalEpoch + 10, JournalEpoch + 20}, {JournalEpoch + 30, JournalEpoch + 100}}));
}

namespace {
std::vector<std::string> collectIds(trading::IMarketEventSource& source) {
    std::vector<std::string> ids;
    while (auto e = source.next()) ids.push_back(e->trade->tradeId);
    return ids;
}
std::string batchFrame(const std::vector<std::pair<std::string, int64_t>>& ids, bool snapshot = false) {
    auto trades = nlohmann::json::array();
    for (const auto& [id, ms] : ids)
        trades.push_back(nlohmann::json::parse(tradesFrame(id, ms))["trades"][0]);
    return nlohmann::json{{"channel", "market_trades"}, {"events", nlohmann::json::array({
        {{"type", snapshot ? "snapshot" : "update"}, {"trades", trades}}})}}.dump();
}
}

TEST(BacktestCore, R2JournalDedupeSurvivesUpdatesAndReconnectSnapshots) {
    QTemporaryDir temp;
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch, capture::Kind::Frame, batchFrame({{"1", JournalEpoch}})));
        writer.append(journalRecord(JournalEpoch + 10, capture::Kind::Frame, batchFrame({{"1", JournalEpoch + 10}})));
        writer.append(journalRecord(JournalEpoch + 20, capture::Kind::TransportUp, "{}", 2));
        writer.append(journalRecord(JournalEpoch + 30, capture::Kind::Frame,
            batchFrame({{"2", JournalEpoch + 30}, {"1", JournalEpoch + 20}}, true), 2));
        writer.append(journalRecord(JournalEpoch + 40, capture::Kind::Frame,
            batchFrame({{"", JournalEpoch + 40}, {"text", JournalEpoch + 40}}), 2));
        writer.append(journalRecord(JournalEpoch + 50, capture::Kind::Frame,
            batchFrame({{"", JournalEpoch + 50}, {"text", JournalEpoch + 50}}), 2));
        writer.close();
    }
    trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", JournalEpoch, JournalEpoch + 1000);
    const auto first = source.next(); ASSERT_TRUE(first);
    EXPECT_EQ(first->trade->tradeId, "1");
    EXPECT_EQ(first->timestampMs, JournalEpoch); // Keep the first occurrence.
    EXPECT_EQ(collectIds(source), (std::vector<std::string>{"2", "", "text", "", "text"}));
}

TEST(BacktestCore, R3JournalFramesSortNumericIdsBeforeDedupe) {
    QTemporaryDir temp;
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch + 100, capture::Kind::Frame,
            batchFrame({{"3", JournalEpoch + 3}, {"2", JournalEpoch + 2}, {"1", JournalEpoch + 1},
                        {"1", JournalEpoch + 9}, {"10", JournalEpoch + 10}})));
        writer.close();
    }
    trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", JournalEpoch, JournalEpoch + 1000);
    const auto first = source.next(); ASSERT_TRUE(first);
    EXPECT_EQ(first->trade->tradeId, "1");
    EXPECT_EQ(first->timestampMs, JournalEpoch + 1); // Stable order for equal IDs.
    EXPECT_EQ(collectIds(source), (std::vector<std::string>{"2", "3", "10"}));
}

TEST(BacktestCore, R4M3ReceiveSlackKeepsLateTradesAndStopsAtSixtySeconds) {
    QTemporaryDir temp;
    const auto to = JournalEpoch + 1000;
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch, capture::Kind::TransportUp));
        writer.append(journalRecord(to + 30'000, capture::Kind::Frame, tradesFrame("1", to - 1)));
        writer.append(journalRecord(to + 60'001, capture::Kind::Frame, tradesFrame("2", to - 2)));
        writer.close();
    }
    trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", JournalEpoch, to);
    EXPECT_EQ(collectIds(source), (std::vector<std::string>{"1"}));
}

TEST(BacktestCore, R4M6UnsealedSegmentAddsGapBeforeSuccessor) {
    QTemporaryDir temp;
    std::filesystem::path first;
    uintmax_t durableBytes = 0;
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch, capture::Kind::Frame, tradesFrame("1", JournalEpoch)));
        writer.flush();
        first = writer.currentPath().toStdString();
        durableBytes = std::filesystem::file_size(first);
        writer.sealSegment();
        writer.append(journalRecord(JournalEpoch + 100, capture::Kind::Frame, tradesFrame("2", JournalEpoch + 100)));
        writer.close();
    }
    std::filesystem::resize_file(first, durableBytes); // Same run/connection/ordinals, missing seal only.
    trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", JournalEpoch, JournalEpoch + 1000);
    EXPECT_EQ(collectIds(source), (std::vector<std::string>{"1", "2"}));
    EXPECT_EQ(source.gaps(), (std::vector<std::pair<int64_t, int64_t>>{{JournalEpoch, JournalEpoch + 100}}));
}

TEST(BacktestCore, R5JournalGapsAreClippedToRequestedWindow) {
    QTemporaryDir temp;
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        for (const auto& [offset, kind] : std::vector<std::pair<int64_t, capture::Kind>>{
            {0, capture::Kind::TransportUp}, {10, capture::Kind::TransportDown}, {150, capture::Kind::TransportUp},
            {450, capture::Kind::TransportDown}, {600, capture::Kind::TransportUp},
            {700, capture::Kind::TransportDown}, {800, capture::Kind::TransportUp}})
            writer.append(journalRecord(JournalEpoch + offset, kind));
        writer.close();
    }
    trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", JournalEpoch + 100, JournalEpoch + 500);
    EXPECT_FALSE(source.next());
    EXPECT_EQ(source.gaps(), (std::vector<std::pair<int64_t, int64_t>>{
        {JournalEpoch + 100, JournalEpoch + 150}, {JournalEpoch + 450, JournalEpoch + 500}}));
}

TEST(BacktestCore, R6JournalLeadingCoverageGapAppearsInDump) {
    QTemporaryDir temp;
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch + 100, capture::Kind::TransportUp));
        writer.append(journalRecord(JournalEpoch + 120, capture::Kind::Frame, tradesFrame("1", JournalEpoch + 120)));
        writer.close();
    }
    for (const auto from : {JournalEpoch - 1000, JournalEpoch + 10}) {
        trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", from, JournalEpoch + 1000);
        EXPECT_EQ(collectIds(source), (std::vector<std::string>{"1"}));
        EXPECT_EQ(source.gaps(), (std::vector<std::pair<int64_t, int64_t>>{{std::max(from, JournalEpoch), JournalEpoch + 100}}));
    }
    QProcess process;
    process.start(testpaths::qenv("BACKTEST_CLI"), {"--product", "BTC-USD", "--from", "2026-10-07", "--to", "2026-10-08",
        "--journal", temp.path(), "--dump"});
    ASSERT_TRUE(process.waitForFinished(10000)); EXPECT_EQ(process.exitCode(), 0);
    EXPECT_TRUE(process.readAllStandardOutput().contains("# gap,1791331200000,1791331200100"));
}

TEST(BacktestCore, R7EmptyRangeFailsWithRootsAndUsageListsParameters) {
    QTemporaryDir temp;
    // A missing root and an existing empty root must reach the same CLI error.
    for (const auto& root : {temp.path() + "/journal", temp.path()}) {
        for (const bool dump : {false, true}) {
            SCOPED_TRACE(root.toStdString() + (dump ? " dump" : " replay"));
            QStringList args{"--product", "DB2A-EMPTY-USD", "--from", "2026-10-07", "--to", "2026-10-08",
                "--journal", root};
            if (dump) args << "--dump";
            QProcess process;
            process.start(testpaths::qenv("BACKTEST_CLI"), args);
            ASSERT_TRUE(process.waitForFinished(10000)); EXPECT_NE(process.exitCode(), 0);
            const auto error = process.readAllStandardError();
            EXPECT_TRUE(error.contains("no trades in range")) << error.toStdString();
            EXPECT_TRUE(error.contains(root.toUtf8()));
        }
    }
    QProcess process;
    process.start(testpaths::qenv("BACKTEST_CLI"), QStringList{});
    ASSERT_TRUE(process.waitForFinished(10000));
    const auto usage = process.readAllStandardError();
    EXPECT_TRUE(usage.contains("--spread")); EXPECT_TRUE(usage.contains("--qty")); EXPECT_TRUE(usage.contains("--maxpos"));
}

TEST(BacktestCore, MissingProductHistoryIsEmptyButCorruptJournalStillFails) {
    QTemporaryDir temp;
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch, capture::Kind::Frame, tradesFrame("1", JournalEpoch)));
        writer.close();
    }
    auto empty = trading::openTradeHistory("DB2A-EMPTY-USD", JournalEpoch, JournalEpoch + 1000,
                                          temp.path().toStdString());
    EXPECT_FALSE(empty->next().has_value());
    // Only the typed no-files condition becomes empty history, not damaged input.
    QFile corrupt(temp.path() + "/bad.rawl2");
    ASSERT_TRUE(corrupt.open(QIODevice::WriteOnly));
    corrupt.write("invalid journal header");
    corrupt.close();
    EXPECT_THROW(trading::openTradeHistory("DB2A-EMPTY-USD", JournalEpoch, JournalEpoch + 1000,
                                           temp.path().toStdString()), std::runtime_error);
}

TEST(BacktestCore, R8EmptyOrUndurableStartFilesSkipWithoutInvalidCursor) {
    for (int tailBytes : {0, 24, 49}) {
        for (const bool following : {false, true}) {
            SCOPED_TRACE(tailBytes);
            SCOPED_TRACE(following);
            QTemporaryDir temp;
            std::filesystem::path first;
            uintmax_t headerBytes = 0;
            {
                capture::Writer writer(journalConfig(temp), journalMetadata());
                writer.append(journalRecord(JournalEpoch, capture::Kind::Frame, tradesFrame("1", JournalEpoch)));
                first = writer.currentPath().toStdString();
                headerBytes = std::filesystem::file_size(first); // Append is buffered; only the header is durable.
                writer.sealSegment();
                if (following) writer.append(journalRecord(JournalEpoch + 3'600'000, capture::Kind::Frame,
                                                            tradesFrame("2", JournalEpoch + 3'600'000)));
                writer.close();
            }
            std::filesystem::resize_file(first, headerBytes + tailBytes);
            trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", JournalEpoch + 1000, JournalEpoch + 7'200'000);
            EXPECT_NO_THROW({
                EXPECT_EQ(collectIds(source), (following ? std::vector<std::string>{"2"} : std::vector<std::string>{}));
                EXPECT_FALSE(source.next());
            });
        }
    }
}

TEST(BacktestCore, R6FirstRecordBeyondStopSlackReportsWholeLeadingGap) {
    QTemporaryDir temp;
    {
        capture::Writer writer(journalConfig(temp), journalMetadata());
        writer.append(journalRecord(JournalEpoch + 120'000, capture::Kind::TransportUp));
        writer.close();
    }
    trading::JournalTradeEventSource source(temp.path().toStdString(), "BTC-USD", JournalEpoch, JournalEpoch + 1000);
    EXPECT_FALSE(source.next());
    EXPECT_EQ(source.gaps(), (std::vector<std::pair<int64_t, int64_t>>{{JournalEpoch, JournalEpoch + 1000}}));
    QProcess process;
    process.start(testpaths::qenv("BACKTEST_CLI"), {"--product", "BTC-USD", "--from", "2026-10-07T00:00:00Z",
        "--to", "2026-10-07T00:00:01Z", "--journal", temp.path(), "--dump"});
    ASSERT_TRUE(process.waitForFinished(10000)); EXPECT_NE(process.exitCode(), 0);
    EXPECT_TRUE(process.readAllStandardOutput().contains("# gap,1791331200000,1791331201000"));
}

TEST(BacktestCore, R2EmptyPositionalInputsKeepZeroEventSuccess) {
    QTemporaryDir temp;
    const auto root = std::filesystem::path(temp.path().toStdString());
    std::ofstream(root / "empty.csv").close();
    for (const auto& name : {"empty.csv"}) {
        SCOPED_TRACE(name);
        QProcess process;
        process.start(testpaths::qenv("BACKTEST_CLI"), {temp.path() + '/' + name, "BTC-USD"});
        ASSERT_TRUE(process.waitForFinished(10000));
        EXPECT_EQ(process.exitCode(), 0);
        EXPECT_TRUE(process.readAllStandardOutput().contains("events=0 "));
        EXPECT_TRUE(process.readAllStandardError().isEmpty());
    }
}
