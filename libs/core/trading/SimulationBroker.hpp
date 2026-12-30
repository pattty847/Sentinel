#pragma once

#include "BacktestTypes.hpp"
#include "IExecutionModel.hpp"
#include "TradingSnapshot.hpp"

#include <memory>
#include <unordered_map>

namespace trading {

// Whether a broker logs past events. A replay needs the logs for buildResult(); a live session
// runs for weeks and publishes every event as it happens, so it logs none.
enum class HistoryRetention { Full, None };

class SimulationBroker {
public:
    struct IntentOutcome {
        std::vector<ExecutionEvent> events;
        std::string rejectReason; // empty when the engine accepted the intent
    };

    SimulationBroker(TradingEngine::PriceResolver resolver,
                     std::unique_ptr<IExecutionModel> executionModel,
                     double slippageBps,
                     HistoryRetention retention = HistoryRetention::Full);

    std::vector<ExecutionEvent> onMarketEvent(const MarketEvent& event);
    std::vector<ExecutionEvent> submitIntents(const std::vector<OrderIntent>& intents);
    IntentOutcome submitIntent(const OrderIntent& intent);

    BrokerSnapshot snapshotFor(const std::string& symbol, int64_t timestampMs) const;
    // Positions, open orders and attached risk of every symbol (no algo state, no epoch).
    TradingSnapshot accountState() const;
    // Event logs and summary statistics since construction; empty with HistoryRetention::None.
    BacktestResult buildResult(const BacktestConfig& config) const;

private:
    double resolvePrice(const std::string& symbol) const;
    std::vector<ExecutionEvent> recordTradingResult(const TradingResult& result, int64_t timestampMs);
    void appendHistory(const std::vector<ExecutionEvent>& events);
    static ExecutionEventType classifyOrderEvent(const OrderUpdate& update);
    void updateSummaryFromPnl(const PnlSnapshot& snapshot);

    TradingEngine m_engine;
    std::unique_ptr<IExecutionModel> m_executionModel;
    std::unordered_map<std::string, double> m_lastTradePriceBySymbol;
    const HistoryRetention m_retention;
    BacktestResult m_result; // written only with HistoryRetention::Full
};

} // namespace trading
