#include <gtest/gtest.h>
#include <algorithm>

#include "trading/AlgoEngine.hpp"
#include "trading/AvendellaMM.hpp"
#include "trading/LiveTradingSession.hpp"
#include "trading/TradingEngine.hpp"
#include "trading/TradingTypes.hpp"

namespace {

// Helpers
trading::AlgoParams defaultParams() {
    trading::AlgoParams p;
    p.spreadBps      = 10.0;   // 10 bps half-spread
    p.orderQty       = 1.0;
    p.maxPositionQty = 5.0;
    p.skewBps        = 0.0;    // no skew for deterministic tests
    return p;
}

trading::Position emptyPosition(const std::string& sym = "BTC-USD") {
    trading::Position p;
    p.symbol = sym;
    p.netQty = 0.0;
    p.avgPrice = 0.0;
    p.realizedPnl = 0.0;
    return p;
}

}  // namespace

// ============================================================
// TradingEngine — limit order placement and fill-on-tick
// ============================================================

TEST(TradingEngineLimitTest, LimitOrderRests) {
    trading::TradingEngine engine([](const std::string&) { return 100.0; }, 0.0);

    trading::TradeCommand cmd;
    cmd.commandId = "lim-1";
    cmd.action    = trading::TradeAction::PlaceOrder;
    cmd.symbol    = "BTC-USD";
    cmd.side      = trading::OrderSide::Buy;
    cmd.orderType = trading::OrderType::Limit;
    cmd.price      = 99.0;
    cmd.hasPrice   = true;
    cmd.qty        = 1.0;

    auto res = engine.onCommand(cmd);
    // Should emit New then Open (resting)
    ASSERT_GE(res.orderUpdates.size(), 1u);
    bool hasOpen = false;
    for (const auto& u : res.orderUpdates) {
        if (u.status == trading::OrderStatus::Open) hasOpen = true;
    }
    EXPECT_TRUE(hasOpen) << "Limit order should rest with Open status";
}

TEST(TradingEngineLimitTest, LimitBuyFillsWhenPriceCrosses) {
    trading::TradingEngine engine([](const std::string&) { return 100.0; }, 0.0);

    trading::TradeCommand cmd;
    cmd.commandId  = "lim-2";
    cmd.action     = trading::TradeAction::PlaceOrder;
    cmd.symbol     = "BTC-USD";
    cmd.side       = trading::OrderSide::Buy;
    cmd.orderType  = trading::OrderType::Limit;
    cmd.price      = 100.0;  // buy at or below 100
    cmd.hasPrice   = true;
    cmd.qty        = 1.0;
    engine.onCommand(cmd);

    // Tick with price at 100 — should fill
    auto tickRes = engine.onTick("BTC-USD", 100.0, 1000);
    bool filled = false;
    for (const auto& u : tickRes.orderUpdates) {
        if (u.status == trading::OrderStatus::Filled) filled = true;
    }
    EXPECT_TRUE(filled) << "Buy limit at 100 should fill when tick price == 100";
}

TEST(TradingEngineLimitTest, LimitBuyDoesNotFillAboveLimit) {
    trading::TradingEngine engine([](const std::string&) { return 200.0; }, 0.0);

    trading::TradeCommand cmd;
    cmd.commandId  = "lim-3";
    cmd.action     = trading::TradeAction::PlaceOrder;
    cmd.symbol     = "BTC-USD";
    cmd.side       = trading::OrderSide::Buy;
    cmd.orderType  = trading::OrderType::Limit;
    cmd.price      = 99.0;
    cmd.hasPrice   = true;
    cmd.qty        = 1.0;
    engine.onCommand(cmd);

    // Tick with price above limit — should NOT fill
    auto tickRes = engine.onTick("BTC-USD", 101.0, 1000);
    for (const auto& u : tickRes.orderUpdates) {
        EXPECT_NE(u.status, trading::OrderStatus::Filled) << "Buy limit at 99 must not fill at price 101";
    }
}

TEST(TradingEngineLimitTest, LimitSellFillsWhenPriceCrosses) {
    trading::TradingEngine engine([](const std::string&) { return 100.0; }, 0.0);

    // First go long
    trading::TradeCommand buy;
    buy.commandId = "mkt-buy";
    buy.action    = trading::TradeAction::PlaceOrder;
    buy.symbol    = "BTC-USD";
    buy.side      = trading::OrderSide::Buy;
    buy.orderType = trading::OrderType::Market;
    buy.qty       = 1.0;
    engine.onCommand(buy);

    // Now place sell limit above current price
    trading::TradeCommand sell;
    sell.commandId  = "lim-sell";
    sell.action     = trading::TradeAction::PlaceOrder;
    sell.symbol     = "BTC-USD";
    sell.side       = trading::OrderSide::Sell;
    sell.orderType  = trading::OrderType::Limit;
    sell.price      = 110.0;
    sell.hasPrice   = true;
    sell.qty        = 1.0;
    engine.onCommand(sell);

    // Tick at 110 — sell limit should fill
    auto tickRes = engine.onTick("BTC-USD", 110.0, 2000);
    bool filled = false;
    for (const auto& u : tickRes.orderUpdates) {
        if (u.status == trading::OrderStatus::Filled) filled = true;
    }
    EXPECT_TRUE(filled) << "Sell limit at 110 should fill when tick price == 110";
}

TEST(TradingEngineLimitTest, PnlSnapshotEmittedOnTick) {
    trading::TradingEngine engine([](const std::string&) { return 100.0; }, 0.0);

    trading::TradeCommand buy;
    buy.commandId = "mkt";
    buy.action    = trading::TradeAction::PlaceOrder;
    buy.symbol    = "BTC-USD";
    buy.side      = trading::OrderSide::Buy;
    buy.orderType = trading::OrderType::Market;
    buy.qty       = 1.0;
    engine.onCommand(buy);

    auto tickRes = engine.onTick("BTC-USD", 105.0, 3000);
    bool hasPnl = !tickRes.pnlSnapshots.empty();
    EXPECT_TRUE(hasPnl) << "onTick should emit a PnlSnapshot when position is open";
    if (hasPnl) {
        EXPECT_NEAR(tickRes.pnlSnapshots[0].unrealizedPnl, 5.0, 1e-9);
    }
}

// ============================================================
// PositionManager — realized PnL on close
// ============================================================

TEST(PositionManagerRealizedPnl, LongThenClose) {
    trading::PositionManager pm;

    auto after_buy = pm.applyFill("BTC-USD", trading::OrderSide::Buy, 1.0, 100.0, 100.0);
    EXPECT_DOUBLE_EQ(after_buy.realizedPnl, 0.0);

    auto after_sell = pm.applyFill("BTC-USD", trading::OrderSide::Sell, 1.0, 110.0, 110.0);
    EXPECT_DOUBLE_EQ(after_sell.realizedPnl, 10.0);   // closed at +10
    EXPECT_DOUBLE_EQ(after_sell.netQty, 0.0);
}

TEST(PositionManagerRealizedPnl, FlipAccumulates) {
    trading::PositionManager pm;

    pm.applyFill("BTC-USD", trading::OrderSide::Buy, 2.0, 100.0, 100.0);
    // Sell 3: closes 2 long (+20 realized) and opens 1 short
    auto p = pm.applyFill("BTC-USD", trading::OrderSide::Sell, 3.0, 110.0, 110.0);
    EXPECT_NEAR(p.realizedPnl, 20.0, 1e-9);
    EXPECT_DOUBLE_EQ(p.netQty, -1.0);
}

// ============================================================
// AvendellaMM — start/stop, quote generation, stale detection
// ============================================================

TEST(AvendellaMM, NotRunningBeforeStart) {
    trading::AvendellaMM algo;
    EXPECT_FALSE(algo.isRunning());
}

TEST(AvendellaMM, RunningAfterStart) {
    trading::AvendellaMM algo;
    algo.start("BTC-USD", defaultParams());
    EXPECT_TRUE(algo.isRunning());
    algo.stop();
    EXPECT_FALSE(algo.isRunning());
}

TEST(AvendellaMM, FirstTickProducesTwoLimitOrders) {
    trading::AvendellaMM algo;
    algo.start("BTC-USD", defaultParams());

    auto cmds = algo.onTick(100.0, 1000, {}, emptyPosition());
    // Expect bid + ask limit orders
    ASSERT_EQ(cmds.size(), 2u) << "First tick should produce exactly 2 limit orders (bid + ask)";

    bool hasBid = false, hasAsk = false;
    for (const auto& c : cmds) {
        EXPECT_EQ(c.orderType, trading::OrderType::Limit);
        EXPECT_EQ(c.action, trading::TradeAction::PlaceOrder);
        if (c.side == trading::OrderSide::Buy)  hasBid = true;
        if (c.side == trading::OrderSide::Sell) hasAsk = true;
    }
    EXPECT_TRUE(hasBid) << "First tick must include a buy (bid) limit order";
    EXPECT_TRUE(hasAsk) << "First tick must include a sell (ask) limit order";
}

TEST(AvendellaMM, QuotePricesRespectSpread) {
    trading::AvendellaMM algo;
    trading::AlgoParams p = defaultParams();
    p.spreadBps = 10.0;  // 10 bps total spread -> 5 bps per side
    algo.start("BTC-USD", p);

    auto cmds = algo.onTick(100.0, 1000, {}, emptyPosition());
    ASSERT_EQ(cmds.size(), 2u);

    double bidPrice = 0.0, askPrice = 0.0;
    for (const auto& c : cmds) {
        if (c.side == trading::OrderSide::Buy)  bidPrice = c.price;
        if (c.side == trading::OrderSide::Sell) askPrice = c.price;
    }
    // 5 bps of 100 = 0.05 per side
    EXPECT_NEAR(bidPrice, 99.95, 1e-6) << "Bid should be mid minus half-spread";
    EXPECT_NEAR(askPrice, 100.05, 1e-6) << "Ask should be mid plus half-spread";
}

TEST(AvendellaMM, NoRequoteWhenMidUnchanged) {
    trading::AvendellaMM algo;
    algo.start("BTC-USD", defaultParams());

    // First tick — places bid + ask
    auto cmds1 = algo.onTick(100.0, 1000, {}, emptyPosition());
    ASSERT_EQ(cmds1.size(), 2u);

    // Simulate orders resting
    trading::OrderUpdate bidUpd;
    bidUpd.orderId = cmds1[0].commandId;
    bidUpd.status  = trading::OrderStatus::Open;
    bidUpd.side    = trading::OrderSide::Buy;
    algo.onOrderUpdate(bidUpd);

    trading::OrderUpdate askUpd;
    askUpd.orderId = cmds1[1].commandId;
    askUpd.status  = trading::OrderStatus::Open;
    askUpd.side    = trading::OrderSide::Sell;
    algo.onOrderUpdate(askUpd);

    // Build active orders list to pass in
    std::vector<trading::Order> openOrders;
    {
        trading::Order o;
        o.id     = cmds1[0].commandId;
        o.side   = trading::OrderSide::Buy;
        o.status = trading::OrderStatus::Open;
        openOrders.push_back(o);
        o.id   = cmds1[1].commandId;
        o.side = trading::OrderSide::Sell;
        openOrders.push_back(o);
    }

    // Second tick with same mid — no new commands (quotes still valid)
    auto cmds2 = algo.onTick(100.0, 2000, openOrders, emptyPosition());
    EXPECT_TRUE(cmds2.empty()) << "Same mid price should not trigger requote";
}

TEST(AvendellaMM, RequoteWhenMidMovesSignificantly) {
    trading::AvendellaMM algo;
    trading::AlgoParams p = defaultParams();
    p.spreadBps = 10.0;  // 10 bps total spread -> 5 bps per side
    p.orderQty  = 0.75;
    algo.start("BTC-USD", p);

    const auto initial = algo.onTick(100.0, 1000, {}, emptyPosition());
    ASSERT_EQ(initial.size(), 2u);

    // Acknowledge both quotes as resting, under ids assigned by the engine. Without the Open
    // updates the quotes stay pending, and a mid move cancels them without replacing them.
    const std::string bidId = "engine-bid", askId = "engine-ask";
    std::vector<trading::Order> openOrders;
    for (const auto& c : initial) {
        ASSERT_EQ(c.action, trading::TradeAction::PlaceOrder);
        ASSERT_NE(c.side, trading::OrderSide::Unknown);

        trading::Order o;
        o.id         = c.side == trading::OrderSide::Buy ? bidId : askId;
        o.symbol     = c.symbol;
        o.side       = c.side;
        o.orderType  = c.orderType;
        o.qty        = c.qty;
        o.limitPrice = c.price;
        o.status     = trading::OrderStatus::Open;
        o.algoId     = c.algoId;
        openOrders.push_back(o);

        trading::OrderUpdate ack;
        ack.orderId      = o.id;
        ack.symbol       = o.symbol;
        ack.status       = o.status;
        ack.side         = o.side;
        ack.qty          = o.qty;
        ack.remainingQty = o.qty;
        ack.limitPrice   = o.limitPrice;
        ack.algoId       = o.algoId;
        algo.onOrderUpdate(ack);
    }
    ASSERT_NE(openOrders[0].side, openOrders[1].side) << "Need one working bid and one working ask";
    ASSERT_TRUE(algo.onTick(100.0, 2000, openOrders, emptyPosition()).empty())
        << "Working quotes should rest while mid is unchanged";

    // Move mid significantly (much more than half-spread)
    const auto cmds = algo.onTick(200.0, 3000, openOrders, emptyPosition());
    ASSERT_EQ(cmds.size(), 4u) << "Requote should cancel and replace both quotes";

    struct ExpectedQuote {
        trading::OrderSide side;
        std::string canceledId;
        double price;
    };
    // 5 bps of 200 = 0.10 per side
    for (const auto& expected : {ExpectedQuote{trading::OrderSide::Buy, bidId, 199.90},
                                 ExpectedQuote{trading::OrderSide::Sell, askId, 200.10}}) {
        SCOPED_TRACE(trading::toString(expected.side));
        const auto cancel = std::find_if(cmds.begin(), cmds.end(), [&](const auto& c) {
            return c.action == trading::TradeAction::CancelOrder && c.targetOrderId == expected.canceledId;
        });
        const auto replacement = std::find_if(cmds.begin(), cmds.end(), [&](const auto& c) {
            return c.action == trading::TradeAction::PlaceOrder && c.side == expected.side;
        });
        ASSERT_NE(cancel, cmds.end()) << "Working quote should be canceled by its engine id";
        ASSERT_NE(replacement, cmds.end()) << "Canceled quote should be replaced on the same side";
        EXPECT_LT(cancel - cmds.begin(), replacement - cmds.begin()) << "Cancel should precede its replacement";
        EXPECT_EQ(cancel->symbol, "BTC-USD");
        EXPECT_EQ(replacement->symbol, "BTC-USD");
        EXPECT_EQ(replacement->orderType, trading::OrderType::Limit);
        EXPECT_TRUE(replacement->hasPrice);
        EXPECT_NEAR(replacement->price, expected.price, 1e-6);
        EXPECT_DOUBLE_EQ(replacement->qty, 0.75);
    }
}

TEST(AvendellaMM, StopsQuotingWhenNotRunning) {
    trading::AvendellaMM algo;
    algo.start("BTC-USD", defaultParams());
    algo.stop();

    auto cmds = algo.onTick(100.0, 1000, {}, emptyPosition());
    EXPECT_TRUE(cmds.empty()) << "Stopped algo must not generate any commands";
}

TEST(AvendellaMM, MaxPositionGuardSuppressesBidWhenLong) {
    trading::AvendellaMM algo;
    trading::AlgoParams p = defaultParams();
    p.orderQty       = 1.0;
    p.maxPositionQty = 1.0;   // already at max if netQty >= 1
    algo.start("BTC-USD", p);

    // Position already at max long
    trading::Position pos = emptyPosition();
    pos.netQty = 1.0;

    auto cmds = algo.onTick(100.0, 1000, {}, pos);
    // Should not place a bid (would push past max)
    for (const auto& c : cmds) {
        if (c.action == trading::TradeAction::PlaceOrder) {
            EXPECT_NE(c.side, trading::OrderSide::Buy)
                << "Should not bid when already at max long position";
        }
    }
}

// ============================================================
// AlgoEngine — registration, start/stop, tick routing
// ============================================================

TEST(AlgoEngineTest, RegisterAndStart) {
    trading::TradingEngine engine([](const std::string&) { return 100.0; }, 0.0);
    trading::AlgoEngine algoEngine(engine);
    algoEngine.registerAlgo(std::make_unique<trading::AvendellaMM>());

    EXPECT_TRUE(algoEngine.startAlgo("AvendellaMM", "BTC-USD", defaultParams()));
    auto running = algoEngine.runningAlgos();
    EXPECT_EQ(running.size(), 1u);
    EXPECT_EQ(running[0], "AvendellaMM");
}

TEST(AlgoEngineTest, StartUnknownAlgoReturnsFalse) {
    trading::TradingEngine engine([](const std::string&) { return 100.0; }, 0.0);
    trading::AlgoEngine algoEngine(engine);

    EXPECT_FALSE(algoEngine.startAlgo("NonExistentAlgo", "BTC-USD", defaultParams()));
    EXPECT_TRUE(algoEngine.runningAlgos().empty());
}

TEST(AlgoEngineTest, StopAlgo) {
    trading::TradingEngine engine([](const std::string&) { return 100.0; }, 0.0);
    trading::AlgoEngine algoEngine(engine);
    algoEngine.registerAlgo(std::make_unique<trading::AvendellaMM>());
    algoEngine.startAlgo("AvendellaMM", "BTC-USD", defaultParams());

    algoEngine.stopAlgo("AvendellaMM");
    EXPECT_TRUE(algoEngine.runningAlgos().empty());
}

TEST(AlgoEngineTest, TickProducesCallbackWithEvents) {
    trading::TradingEngine engine([](const std::string&) { return 100.0; }, 0.0);
    trading::AlgoEngine algoEngine(engine);
    algoEngine.registerAlgo(std::make_unique<trading::AvendellaMM>());
    algoEngine.startAlgo("AvendellaMM", "BTC-USD", defaultParams());

    int callbackCount = 0;
    int totalEvents   = 0;
    algoEngine.setResultCallback([&](trading::TradingResult result,
                                     std::vector<trading::AlgoOrderEvent> events) {
        ++callbackCount;
        totalEvents += static_cast<int>(events.size());
    });

    algoEngine.onTick("BTC-USD", 100.0, 1000);
    EXPECT_GE(callbackCount, 1) << "Callback should fire at least once per tick";
    EXPECT_GE(totalEvents, 2) << "First tick should generate at least 2 algo order events";
}

TEST(AlgoEngineTest, TickOnWrongSymbolDoesNothing) {
    trading::TradingEngine engine([](const std::string&) { return 100.0; }, 0.0);
    trading::AlgoEngine algoEngine(engine);
    algoEngine.registerAlgo(std::make_unique<trading::AvendellaMM>());
    algoEngine.startAlgo("AvendellaMM", "BTC-USD", defaultParams());

    int callbackCount = 0;
    int orderEvents = 0;
    algoEngine.setResultCallback([&](trading::TradingResult result, std::vector<trading::AlgoOrderEvent> events) {
        ++callbackCount;
        orderEvents += static_cast<int>(result.orderUpdates.size() + events.size());
    });

    // Tick on different symbol — AvendellaMM is watching BTC-USD
    algoEngine.onTick("ETH-USD", 2000.0, 1000);
    EXPECT_EQ(callbackCount, 0);
    EXPECT_EQ(orderEvents, 0);
}

// ============================================================
// LiveTradingSession — manual close after an algo run (server path)
// ============================================================

namespace {

trading::AlgoParams liveAlgoParams() {
    trading::AlgoParams p = defaultParams();
    p.orderQty = 1.0;
    p.maxPositionQty = 2.0;
    return p;
}

trading::TradeCommand flattenCommand(const std::string& symbol) {
    trading::TradeCommand cmd;
    cmd.commandId = "flatten-1";
    cmd.action = trading::TradeAction::Flatten;
    cmd.symbol = symbol;
    cmd.orderType = trading::OrderType::Market;
    cmd.timestamp = 5000;
    return cmd;
}

double sessionNetQty(const trading::LiveTradingSession& session, const std::string& symbol) {
    const auto snap = session.broker().snapshotFor(symbol, 0);
    return snap.position.has_value() ? snap.position->netQty : 0.0;
}

trading::TradeCommand marketBuyCommand(const std::string& symbol) {
    trading::TradeCommand cmd;
    cmd.commandId = "buy-" + symbol;
    cmd.action = trading::TradeAction::PlaceOrder;
    cmd.symbol = symbol;
    cmd.side = trading::OrderSide::Buy;
    cmd.orderType = trading::OrderType::Market;
    cmd.qty = 1.0;
    cmd.timestamp = 1000;
    return cmd;
}

// Every record the session's broker still holds from past ticks and commands.
std::size_t retainedRecords(const trading::LiveTradingSession& session) {
    const auto r = session.broker().buildResult({});
    return r.marketEvents.size() + r.executionEvents.size() + r.orderLifecycleLog.size() + r.fillLog.size() +
           r.positionTimeline.size() + r.pnlCurve.size() + r.riskOrderLog.size();
}

}  // namespace

TEST(LiveTradingSessionClose, StopAlgoCancelsItsRestingQuotes) {
    double mark = 100.0;
    trading::LiveTradingSession session([&mark](const std::string&) { return mark; }, 0.0);
    session.registerAlgo(std::make_unique<trading::AvendellaMM>());
    ASSERT_TRUE(session.startAlgo("AvendellaMM", "BTC-USD", liveAlgoParams()));

    session.onTradeTick("BTC-USD", 100.0, 1000);
    ASSERT_EQ(session.broker().snapshotFor("BTC-USD", 0).openOrders.size(), 2u);

    std::vector<trading::OrderUpdate> broadcast;
    session.setResultCallback([&broadcast](trading::TradingResult r, std::vector<trading::AlgoOrderEvent>) {
        broadcast.insert(broadcast.end(), r.orderUpdates.begin(), r.orderUpdates.end());
    });
    session.stopAlgo("AvendellaMM");

    EXPECT_TRUE(session.broker().snapshotFor("BTC-USD", 0).openOrders.empty())
        << "a stopped algo must not leave quotes resting in the shared paper account";
    ASSERT_EQ(broadcast.size(), 2u) << "clients must see the quote cancellations";
    for (const auto& u : broadcast) {
        EXPECT_EQ(u.status, trading::OrderStatus::Canceled);
        EXPECT_EQ(u.algoId, "AvendellaMM");
    }
}

TEST(LiveTradingSessionClose, FlattenAfterAlgoFillStaysFlat) {
    double mark = 100.0;
    trading::LiveTradingSession session([&mark](const std::string&) { return mark; }, 0.0);
    session.registerAlgo(std::make_unique<trading::AvendellaMM>());
    ASSERT_TRUE(session.startAlgo("AvendellaMM", "BTC-USD", liveAlgoParams()));

    session.onTradeTick("BTC-USD", 100.0, 1000);   // quotes 99.95 / 100.05
    session.onTradeTick("BTC-USD", 100.10, 2000);  // ask fills -> short 1, algo requotes
    ASSERT_DOUBLE_EQ(sessionNetQty(session, "BTC-USD"), -1.0);
    session.stopAlgo("AvendellaMM");

    mark = 100.10;
    session.processTradeCommand(flattenCommand("BTC-USD"));
    ASSERT_DOUBLE_EQ(sessionNetQty(session, "BTC-USD"), 0.0);

    // Market moves through every price the algo ever quoted; each orphan fill would reopen.
    session.onTradeTick("BTC-USD", 99.0, 3000);
    EXPECT_DOUBLE_EQ(sessionNetQty(session, "BTC-USD"), 0.0)
        << "a closed position must not reopen from the stopped algo's bid";
    session.onTradeTick("BTC-USD", 101.0, 4000);
    EXPECT_DOUBLE_EQ(sessionNetQty(session, "BTC-USD"), 0.0)
        << "a closed position must not reopen from the stopped algo's ask";
}

TEST(LiveTradingSessionClose, ManualCancelAllWithAlgoIdKeepsOtherOrders) {
    trading::TradingEngine engine([](const std::string&) { return 100.0; }, 0.0);
    trading::TradeCommand manual;
    manual.action = trading::TradeAction::PlaceOrder;
    manual.symbol = "BTC-USD";
    manual.side = trading::OrderSide::Buy;
    manual.orderType = trading::OrderType::Limit;
    manual.price = 90.0;
    manual.hasPrice = true;
    manual.qty = 1.0;
    engine.onCommand(manual);
    auto algoOrder = manual;
    algoOrder.algoId = "AvendellaMM";
    engine.onCommand(algoOrder);
    auto otherAlgoOrder = manual;
    otherAlgoOrder.algoId = "OtherAlgo";
    engine.onCommand(otherAlgoOrder);

    trading::TradeCommand cancelAlgo;
    cancelAlgo.action = trading::TradeAction::CancelAll;
    cancelAlgo.algoId = "AvendellaMM";
    const auto res = engine.onCommand(cancelAlgo);
    ASSERT_EQ(res.orderUpdates.size(), 1u);
    EXPECT_EQ(res.orderUpdates.front().algoId, "AvendellaMM");
    EXPECT_EQ(engine.getOpenOrders("BTC-USD").size(), 2u);
    EXPECT_TRUE(engine.getOpenOrders("BTC-USD", "AvendellaMM").empty());
    EXPECT_EQ(engine.getOpenOrders("BTC-USD", "OtherAlgo").size(), 1u)
        << "an algo-scoped cancel must not touch another algo's orders";
}

TEST(LiveTradingSessionClose, AlgoScopedCancelKeepsManualAttachedRisk) {
    trading::TradingEngine engine([](const std::string&) { return 100.0; }, 0.0);
    trading::TradeCommand buy;
    buy.action = trading::TradeAction::PlaceOrder;
    buy.symbol = "BTC-USD";
    buy.side = trading::OrderSide::Buy;
    buy.orderType = trading::OrderType::Market;
    buy.qty = 1.0;
    engine.onCommand(buy);

    trading::TradeCommand risk;
    risk.action = trading::TradeAction::SetAttachedRisk;
    risk.symbol = "BTC-USD";
    risk.hasTakeProfit = true;
    risk.takeProfitPrice = 110.0;
    risk.hasStopLoss = true;
    risk.stopLossPrice = 90.0;
    ASSERT_EQ(engine.onCommand(risk).riskOrderUpdates.size(), 1u);

    trading::TradeCommand algoQuote;
    algoQuote.action = trading::TradeAction::PlaceOrder;
    algoQuote.symbol = "BTC-USD";
    algoQuote.side = trading::OrderSide::Buy;
    algoQuote.orderType = trading::OrderType::Limit;
    algoQuote.price = 80.0;
    algoQuote.hasPrice = true;
    algoQuote.qty = 1.0;
    algoQuote.algoId = "AvendellaMM";
    engine.onCommand(algoQuote);

    trading::TradeCommand cancelAlgo;
    cancelAlgo.action = trading::TradeAction::CancelAll;
    cancelAlgo.algoId = "AvendellaMM";
    const auto res = engine.onCommand(cancelAlgo);
    EXPECT_TRUE(res.riskOrderUpdates.empty()) << "algo-scoped cancel must not clear manual TP/SL";

    engine.onTick("BTC-USD", 89.0, 1000);  // stop loss still armed: exits the long
    EXPECT_DOUBLE_EQ(engine.getPosition("BTC-USD")->netQty, 0.0);
}

TEST(LiveTradingSessionClose, StopRestartSameAlgoIdIsClean) {
    trading::LiveTradingSession session([](const std::string&) { return 100.0; }, 0.0);
    session.registerAlgo(std::make_unique<trading::AvendellaMM>());

    for (int run = 0; run < 2; ++run) {
        ASSERT_TRUE(session.startAlgo("AvendellaMM", "BTC-USD", liveAlgoParams()));
        session.onTradeTick("BTC-USD", 100.0, 1000 + run);
        const auto open = session.broker().snapshotFor("BTC-USD", 0).openOrders;
        ASSERT_EQ(open.size(), 2u) << "run " << run << " must quote exactly one bid and one ask";
        for (const auto& o : open) {
            EXPECT_EQ(o.algoId, "AvendellaMM");
        }
        session.stopAlgo("AvendellaMM");
        EXPECT_TRUE(session.broker().snapshotFor("BTC-USD", 0).openOrders.empty()) << "run " << run;
        EXPECT_TRUE(session.runningAlgos().empty());
    }
    EXPECT_DOUBLE_EQ(sessionNetQty(session, "BTC-USD"), 0.0);
}

TEST(LiveTradingSessionClose, UnknownActionThroughSessionIsRejected) {
    trading::LiveTradingSession session([](const std::string&) { return 100.0; }, 0.0);
    std::size_t callbacks = 0;
    session.setResultCallback([&callbacks](trading::TradingResult result, std::vector<trading::AlgoOrderEvent>) {
        ++callbacks;
        EXPECT_TRUE(result.orderUpdates.empty());
        EXPECT_TRUE(result.positionUpdates.empty());
        ASSERT_EQ(result.rejections.size(), 1u);
        EXPECT_EQ(result.rejections[0].reason, "unknown_action");
        EXPECT_EQ(result.rejections[0].commandId, "bogus-1");
    });
    const auto cmd = trading::parseTradeCommandJson(
        R"({"type":"trade_command","command_id":"bogus-1","action":"BOGUS","symbol":"BTC-USD",)"
        R"("side":"BUY","order_type":"MARKET","qty":1.0})");
    ASSERT_EQ(cmd.action, trading::TradeAction::Unknown);
    session.processTradeCommand(cmd);

    EXPECT_EQ(callbacks, 1u) << "an unknown action must publish its refusal without trading";
    EXPECT_DOUBLE_EQ(sessionNetQty(session, "BTC-USD"), 0.0) << "an unknown action must not trade";
}

TEST(LiveTradingSessionClose, CommandRejectReasons) {
    trading::TradingEngine engine([](const std::string&) { return 0.0; }, 0.0);
    EXPECT_EQ(engine.onCommand(flattenCommand("BTC-USD")).rejectReason, "no_position");

    trading::TradeCommand market;
    market.action = trading::TradeAction::PlaceOrder;
    market.symbol = "BTC-USD";
    market.side = trading::OrderSide::Sell;
    market.orderType = trading::OrderType::Market;
    market.qty = 1.0;
    EXPECT_EQ(engine.onCommand(market).rejectReason, "no_mark_price");

    trading::TradeCommand cancel;
    cancel.action = trading::TradeAction::CancelOrder;
    cancel.targetOrderId = "ord-404";
    EXPECT_EQ(engine.onCommand(cancel).rejectReason, "unknown_order");

    trading::TradeCommand unknown;
    EXPECT_EQ(engine.onCommand(unknown).rejectReason, "unknown_action");
}

TEST(LiveTradingSessionClose, RiskTickRejectionSurvivesBrokerAndSession) {
    trading::LiveTradingSession session([](const std::string&) { return 100.0; }, 10000.0);
    trading::TradeCommand buy;
    buy.action = trading::TradeAction::PlaceOrder;
    buy.symbol = "BTC-USD"; buy.side = trading::OrderSide::Buy;
    buy.orderType = trading::OrderType::Market; buy.qty = 1;
    session.processTradeCommand(buy);
    trading::TradeCommand risk;
    risk.action = trading::TradeAction::SetAttachedRisk;
    risk.symbol = "BTC-USD"; risk.hasStopLoss = true; risk.stopLossPrice = 150;
    session.processTradeCommand(risk);
    std::vector<trading::TradeRejection> rejected;
    session.setResultCallback([&](trading::TradingResult result, auto) {
        rejected.insert(rejected.end(), result.rejections.begin(), result.rejections.end());
        EXPECT_TRUE(result.orderUpdates.empty());
        EXPECT_TRUE(result.riskOrderUpdates.empty());
    });
    session.onTradeTick("BTC-USD", 140, 1234);
    session.onTradeTick("BTC-USD", 139, 1235);
    ASSERT_EQ(rejected.size(), 1u);
    EXPECT_EQ(rejected[0].reason, "invalid_fill_price");
    EXPECT_EQ(rejected[0].symbol, "BTC-USD");
    EXPECT_EQ(rejected[0].timestampMs, 1234);
    EXPECT_TRUE(rejected[0].commandId.empty());
    EXPECT_DOUBLE_EQ(sessionNetQty(session, "BTC-USD"), 1);
    EXPECT_EQ(retainedRecords(session), 0u) << "the live path publishes the refusal, it does not log it";
}

// ============================================================
// LiveTradingSession — a server runs for weeks: past ticks must not accumulate
// ============================================================

TEST(LiveTradingSessionRetention, LongStreamWithoutClientKeepsOnlyCurrentPrices) {
    constexpr int kMarkets = 100;
    constexpr int kTicksPerMarket = 1000;
    trading::LiveTradingSession session({}, 0.0);  // no resolver: market orders fill at the broker's own last price
    std::vector<std::string> symbols;
    for (int m = 0; m < kMarkets; ++m) symbols.push_back("MKT" + std::to_string(m) + "-USD");

    for (int t = 0; t < kTicksPerMarket; ++t)
        for (int m = 0; m < kMarkets; ++m) session.onTradeTick(symbols[m], 100.0 + m + t, 1000 + t);

    EXPECT_EQ(retainedRecords(session), 0u);
    for (int m = 0; m < kMarkets; ++m)
        ASSERT_DOUBLE_EQ(session.broker().snapshotFor(symbols[m], 0).lastTradePrice, 100.0 + m + kTicksPerMarket - 1)
            << symbols[m];

    session.processTradeCommand(marketBuyCommand(symbols[7]));
    const auto snap = session.snapshot();
    const auto* position = snap.positionFor(symbols[7]);
    ASSERT_NE(position, nullptr);
    EXPECT_DOUBLE_EQ(position->positionQty, 1.0);
    EXPECT_DOUBLE_EQ(position->avgPrice, 100.0 + 7 + kTicksPerMarket - 1);
}

TEST(LiveTradingSessionRetention, OpenPositionEmitsEveryTickWithoutGrowingHistory) {
    constexpr int kTicks = 5000;
    trading::LiveTradingSession session([](const std::string&) { return 100.0; }, 0.0);
    session.processTradeCommand(marketBuyCommand("BTC-USD"));

    int callbacks = 0;
    trading::TradingResult last;
    session.setResultCallback([&](trading::TradingResult result, std::vector<trading::AlgoOrderEvent>) {
        ++callbacks;
        last = std::move(result);
    });
    for (int t = 0; t < kTicks; ++t) {
        const double price = 90.0 + (t % 21);  // swings both sides of the entry
        session.onTradeTick("BTC-USD", price, 2000 + t);
        ASSERT_EQ(callbacks, t + 1);
        ASSERT_EQ(last.positionUpdates.size(), 1u);
        ASSERT_DOUBLE_EQ(last.positionUpdates[0].positionQty, 1.0);
        ASSERT_EQ(last.pnlSnapshots.size(), 1u);
        ASSERT_DOUBLE_EQ(last.pnlSnapshots[0].totalPnl, price - 100.0);
        ASSERT_EQ(last.pnlSnapshots[0].timestampMs, 2000 + t);
        const auto snap = session.snapshot();
        ASSERT_NE(snap.positionFor("BTC-USD"), nullptr);
        ASSERT_DOUBLE_EQ(snap.positionFor("BTC-USD")->unrealizedPnl, price - 100.0);
    }
    EXPECT_EQ(retainedRecords(session), 0u);

    trading::TradeCommand risk;
    risk.action = trading::TradeAction::SetAttachedRisk;
    risk.symbol = "BTC-USD";
    risk.hasTakeProfit = true;
    risk.takeProfitPrice = 120.0;
    session.processTradeCommand(risk);
    session.onTradeTick("BTC-USD", 121.0, 10000);
    EXPECT_DOUBLE_EQ(sessionNetQty(session, "BTC-USD"), 0.0) << "take profit still closes after a long stream";
    ASSERT_EQ(last.riskOrderUpdates.size(), 1u);
    EXPECT_FALSE(last.riskOrderUpdates[0].hasTakeProfit);
    ASSERT_FALSE(last.pnlSnapshots.empty());
    EXPECT_DOUBLE_EQ(last.pnlSnapshots.back().realizedPnl, 20.0);
    EXPECT_EQ(retainedRecords(session), 0u);
}

TEST(LiveTradingSessionRetention, AlgoRequotesEveryTickWithoutGrowingHistory) {
    trading::LiveTradingSession session({}, 0.0);
    session.registerAlgo(std::make_unique<trading::AvendellaMM>());
    ASSERT_TRUE(session.startAlgo("AvendellaMM", "BTC-USD", liveAlgoParams()));
    std::vector<trading::AlgoOrderEvent> last;
    session.setResultCallback([&](trading::TradingResult, std::vector<trading::AlgoOrderEvent> events) {
        last = std::move(events);
    });

    double price = 100.0;
    for (int t = 0; t < 1000; ++t, price *= 1.001) {
        last.clear();
        session.onTradeTick("BTC-USD", price, 1000 + t);
        if (t < 3) continue;  // the first rises fill the ask until the short limit; then only the bid requotes
        ASSERT_EQ(last.size(), 2u) << "tick " << t;
        ASSERT_EQ(last[0].status, trading::OrderStatus::Canceled);
        ASSERT_EQ(last[1].status, trading::OrderStatus::Open);
        ASSERT_EQ(last[1].timestampMs, 1000 + t);
    }
    EXPECT_DOUBLE_EQ(sessionNetQty(session, "BTC-USD"), -2.0);
    EXPECT_EQ(session.snapshot().openOrders.size(), 1u);
    EXPECT_EQ(retainedRecords(session), 0u);
}
