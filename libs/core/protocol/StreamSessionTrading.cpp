#include "StreamSession.hpp"
#include "SentinelLogging.hpp"
#include "LogString.hpp"
#include "TradeHistoryWire.hpp"
#include "TradeHistoryPage.hpp"
#include "capture/RawCapture.hpp"
#include "../trading/LiveTradingSession.hpp"
#include <algorithm>
#include <stdexcept>

using namespace stream_session_detail;

namespace {
std::string refusedTradePage(protocol::tradewire::Page page, const std::string& reason) {
    page.rows.clear();
    page.status = "refused";
    page.reason = reason;
    page.startMs = std::max<int64_t>(0, page.startMs);
    page.coveredFromMs = page.coveredToMs = page.startMs;
    page.endMs = std::max(page.endMs, page.startMs);
    return protocol::tradewire::encode(page);
}

} // namespace

void Session::handleTradeCommand(const std::string& msg) {
        if (owner_ && owner_->tradingSessionPtr()) {
            try {
                auto cmd = trading::parseTradeCommandJson(msg);
                owner_->tradingSessionPtr()->processTradeCommand(cmd);
            } catch (const std::exception& ex) {
                sLog_Error("trade_command parse error: peer=" << peer_ << " error=" << sentinel::logging::logString(ex.what(), 256));
            }
        }
    }

void Session::handleAlgoCommand(const nlohmann::json& j) {
        if (owner_ && owner_->tradingSessionPtr()) {
            try {
                const std::string algoId = j.value("algo_id", "");
                const std::string action  = j.value("action", "");
                const std::string commandId = j.value("command_id", "");
                const std::string symbol  = j.value("symbol", "");
                auto paramsJ = j.value("params", nlohmann::json::object());
                trading::AlgoParams params;
                params.spreadBps       = paramsJ.value("spread_bps", 10.0);
                params.orderQty        = paramsJ.value("order_qty", 0.01);
                params.maxPositionQty  = paramsJ.value("max_position_qty", 0.1);
                params.skewBps         = paramsJ.value("skew_bps", 5.0);
                if (action == "start") {
                    if (owner_->tradingSessionPtr()->startAlgo(algoId, symbol, params)) {
                        sLog_App("LiveTradingSession: started algo=" << sentinel::logging::logString(algoId) << " symbol=" << sentinel::logging::logString(symbol)
                                 << " spreadBps=" << params.spreadBps << " orderQty=" << params.orderQty
                                 << " maxPositionQty=" << params.maxPositionQty
                                 << " skewBps=" << params.skewBps);
                    } else {
                        sLog_Warning("LiveTradingSession: start refused algo=" << sentinel::logging::logString(algoId)
                                     << " symbol=" << sentinel::logging::logString(symbol));
                    }
                } else if (action == "stop") {
                    owner_->tradingSessionPtr()->stopAlgo(algoId);
                    sLog_App("LiveTradingSession: stopped algo=" << sentinel::logging::logString(algoId));
                } else {
                    sLog_Warning("algo_command ignored: unknown action=" << sentinel::logging::logString(action)
                                 << " algo=" << sentinel::logging::logString(algoId));
                }
                owner_->broadcastTradingSnapshot("algo_command", commandId);
            } catch (const std::exception& ex) {
                sLog_Error("algo_command error: peer=" << peer_ << " error=" << sentinel::logging::logString(ex.what(), 256));
            }
        }
    }

void Session::onTradeHistoryReply(std::string payload) {
        if (closing_.load(std::memory_order_acquire)) return;
        enqueue({.payload = std::move(payload), .binary = true}, WriteCharge::ChunkChargeNow);
    }

void Session::handleTradeHistory(const nlohmann::json& j) {
        using namespace protocol;
        tradewire::Page page;
        try {
            if (!j.at("req").is_number_unsigned()) throw std::invalid_argument("unsigned req is required");
            page.req = j.at("req").get<uint64_t>();
            page.symbol = j.at("symbol").get<std::string>();
            sentinel::capture::validateSymbol(page.symbol);
            const auto& products = rollerProducts(owner_->serverConfig());
            if (std::find(products.begin(), products.end(), page.symbol) == products.end())
                throw std::invalid_argument("unknown symbol");
            page.startMs = int64Field(j, "start_ms");
            page.endMs = int64Field(j, "end_ms");
            if (page.startMs < 0 || page.endMs <= page.startMs ||
                page.endMs - page.startMs > SentinelProtocol::kTradeHistoryMaxWindowMs ||
                page.endMs > INT64_MAX - 60'000)
                throw std::invalid_argument("trade history window must be <= 3600000 ms (1 h)");
        } catch (const std::exception& e) {
            do_write(refusedTradePage(std::move(page), e.what()), true);
            return;
        }
        if (chunkBytes_ >= kMaxChunkBytes ||
            owner_->m_tradeHistoryBusy.exchange(true, std::memory_order_acq_rel)) {
            do_write(refusedTradePage(std::move(page), "busy"), true);
            return;
        }
        auto* owner = owner_;
        auto* model = &model_;
        const auto refusedPage = page;
        const auto queued = offload(HistoryPool::Disk,
            [model, page = std::move(page)](std::stop_token stop) mutable {
                return TradeHistoryPage::build(model, page, stop);
            }, [owner] { owner->m_tradeHistoryBusy.store(false, std::memory_order_release); },
            [](Session&) {},
            [refusedPage](Session& self, std::optional<std::string> payload, std::string error) {
                if (!payload) payload = refusedTradePage(refusedPage, error);
                if (!payload->empty()) self.onTradeHistoryReply(std::move(*payload));
            });
        if (!queued) do_write(refusedTradePage(refusedPage, "busy"), true);
    }

