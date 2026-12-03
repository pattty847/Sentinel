#include "StreamSession.hpp"
#include "SentinelLogging.hpp"
#include "LogString.hpp"
#include "../servermodel/TradeOverlayPublisher.hpp"
#include "../servermodel/SessionManager.hpp"
#include "../marketdata/rest/CoinbaseRestClient.hpp"
#include <algorithm>
#include <chrono>
#include <stdexcept>

using namespace stream_session_detail;

Session::OverlayState& Session::overlayState(const std::string& symbol) {
        auto [it, inserted] = overlays_.try_emplace(symbol);
        if (inserted) {
            it->second.generation = nextOverlayGeneration_++;
            const auto& cfg = owner_->serverConfig().tradeOverlays;
            it->second.request.symbol = symbol;
            it->second.request.grid = {cfg.gridHeight, cfg.tickSize, 0};
        }
        return it->second;
    }

trade_overlay::StopRequested Session::overlayStopRequested(const std::string& symbol,
                                                      std::shared_ptr<std::atomic_bool> request) {
        return [weak = weak_from_this(), cancelled = overlays_.at(symbol).cancelled, request] {
            const auto self = weak.lock();
            return cancelled->load() || (request && request->load()) || !self || self->closing_.load() ||
                self->closePosted_.load() || !self->owner_->m_running.load();
        };
    }

std::shared_ptr<std::atomic_bool> Session::tpoRequestFlag(const std::string& requestId) const {
        const auto it = tpoRequestCancel_.find(requestId);
        return it == tpoRequestCancel_.end() ? nullptr : it->second;
    }

    // The client abandoned or superseded a TPO history page: drop it if queued,
    // stop its REST paging if running. No reply is sent for a cancelled page.
void Session::cancelOverlayHistory(const nlohmann::json& j) {
        const auto requestId = j.value("request_id", std::string{});
        const auto it = tpoRequestCancel_.find(requestId);
        if (requestId.empty() || it == tpoRequestCancel_.end()) return;
        it->second->store(true);
        tpoRequestCancel_.erase(it);
        std::erase_if(overlayHistory_, [&](const auto& q) { return q.requestId == requestId; });
        sLog_Data("TPO history cancelled: peer=" << peer_ << " request_id=" << sentinel::logging::logString(requestId));
    }

void Session::armOverlayTimer() {
        if (closing_.load()) return;
        overlayTimer_.expires_after(std::chrono::milliseconds(trade_overlay::kRefreshMs));
        overlayTimer_.async_wait([weak = weak_from_this()](beast::error_code ec) {
            if (auto self = weak.lock(); self && !ec && !self->closing_.load()) {
                self->pumpOverlays();
                self->armOverlayTimer();
            }
        });
    }

    // Overlay errors echo the client's request_id (TPO history) so it can pace pages.
void Session::send_overlay_error(const std::string& symbol, const std::string& requestId, const std::string& message) {
        if (requestId.empty()) { send_error("trade_overlay", symbol, message); return; }
        sLog_Warning("Sending error to client: peer=" << peer_ << " context=trade_overlay symbol=" << sentinel::logging::logString(symbol)
                     << " request_id=" << sentinel::logging::logString(requestId) << " message=" << sentinel::logging::logString(message, 256));
        do_write(nlohmann::json{{"type", "error"}, {"context", "trade_overlay"}, {"symbol", symbol},
                                {"request_id", requestId}, {"message", message}}.dump());
    }

void Session::send_overlay_publish_error(const trade_overlay::Request& q, const std::string& message) {
        if (q.kind == trade_overlay::Kind::Live) {
            auto& previous = overlays_.at(q.symbol).lastLiveError;
            if (previous == message) return;
            previous = message;
        }
        send_overlay_error(q.symbol, q.requestId, message);
    }

void Session::requestOverlayHistory(const nlohmann::json& j) {
        const auto symbol = j.value("symbol", std::string{});
        const auto tf = j.value("timeframe_ms", int64_t{0});
        std::string requestId;
        if (j.contains("request_id") && j["request_id"].is_string())
            requestId = j["request_id"].get<std::string>();
        if (requestId.empty() || requestId.size() > trade_overlay::kMaxRequestIdLength ||
            tpoRequestCancel_.contains(requestId) || tpoRequestCancel_.size() >= 16) {
            send_error("trade_overlay", symbol, "TPO history requires a unique request_id of at most 64 characters");
            return;
        }
        if (!subscriptions_.contains(symbol) || (overlays_.size() >= 16 && !overlays_.contains(symbol)) ||
            tf < 60000 || tf > 86400000 || j.value("count", 0) <= 0 || overlayHistory_.size() >= 8) {
            send_overlay_error(symbol, requestId, "invalid request or overlay queue full"); return;
        }
        auto& state = overlayState(symbol);
        auto q = state.request;
        q.tpoMs = tf;
        const int type = j.value("session_type", static_cast<int>(q.session));
        if (type < 0 || type > static_cast<int>(SessionManager::SessionType::M1)) {
            send_overlay_error(symbol, requestId, "invalid session"); return;
        }
        q.session = static_cast<SessionManager::SessionType>(type);
        const auto duration = SessionManager::sessionDurationMs(q.session);
        if (duration % q.tpoMs != 0 || duration / q.tpoMs > trade_overlay::kMaxGridWidth) {
            send_overlay_error(symbol, requestId, "TPO timeframe must partition the session within the grid budget"); return;
        }
        if (j.contains("tick_size")) q.grid.tick = j.at("tick_size").get<double>();
        if (j.contains("rows")) q.grid.rows = j.at("rows").get<int>();
        if (j.contains("price_min")) q.grid.maxPrice = j.at("price_min").get<double>() + q.grid.rows * q.grid.tick;
        auto check = q.grid;
        if (check.maxPrice == 0) check.maxPrice = check.rows * check.tick;
        if (!check.valid()) { send_overlay_error(symbol, requestId, "invalid overlay grid"); return; }
        // A selection change invalidates worker replies and queued requests for that symbol.
        const bool changed = q.tpoMs != state.request.tpoMs ||
            q.session != state.request.session || q.grid.tick != state.request.grid.tick ||
            q.grid.rows != state.request.grid.rows || q.grid.maxPrice != state.request.grid.maxPrice;
        if (changed) {
            state.cancelled->store(true);
            state.cancelled = std::make_shared<std::atomic_bool>(false);
            state.generation = nextOverlayGeneration_++; q.previousMs = 0;
        }
        state.request = q;
        q.kind = trade_overlay::Kind::TpoHistory;
        q.endMs = j.value("end_time", int64_t{0});
        q.count = std::clamp(j.value("count", 128), 1, trade_overlay::kMaxColumns);
        q.requestId = requestId;
        tpoRequestCancel_.emplace(requestId, std::make_shared<std::atomic_bool>(false));
        overlayHistory_.push_back(std::move(q));
    }

void Session::pumpOverlays() {
        if (overlayBusy_ || !owner_ || closing_.load()) return;
        // Bound per-session state, and round-robin live symbols. Never enqueue refresh backlog.
        for (const auto& symbol : subscriptions_) {
            if (overlays_.size() >= 16) break;
            overlayState(symbol);
        }
        std::erase_if(overlays_, [&](const auto& entry) { return !subscriptions_.contains(entry.first); });
        if (overlays_.empty()) return;
        trade_overlay::Request q;
        if (!overlayHistory_.empty() && overlayHistoryTurn_) {
            const auto pending = overlayHistory_.front(); overlayHistory_.pop_front();
            if (!overlays_.contains(pending.symbol)) { tpoRequestCancel_.erase(pending.requestId); return; }
            q = overlays_.at(pending.symbol).request;
            q.kind = pending.kind; q.endMs = pending.endMs; q.count = pending.count; q.requestId = pending.requestId;
            overlayHistoryTurn_ = false;
        } else {
            auto it = overlays_.begin(); std::advance(it, overlayCursor_++ % overlays_.size());
            q = it->second.request; q.kind = trade_overlay::Kind::Live;
            overlayHistoryTurn_ = true;
        }
        q.nowMs = model_.exchangeNowMs();
        const auto generation = overlays_.at(q.symbol).generation;
        auto* model = &model_;
        auto* rest = &owner_->restClient();
        const auto requestFlag = q.requestId.empty() ? nullptr : tpoRequestFlag(q.requestId);
        auto cancelled = overlayStopRequested(q.symbol, requestFlag);
        const bool queued = offload(q.kind == trade_overlay::Kind::Live ? HistoryPool::Disk : HistoryPool::Network,
            [model, rest, q, cancelled](std::stop_token stop) {
                const auto stopped = [stop, cancelled] {
                    return stop.stop_requested() || cancelled();
                };
                trade_overlay::Result result;
                std::vector<ServerDataModel::RetainedTradeSample> trades;
                const auto window = trade_overlay::tradeWindow(q);
                int64_t retainedFromMs = 0;
                bool budgetExceeded = false;
                if (stopped()) {
                    result.error = "overlay history cancelled";
                } else if (q.kind == trade_overlay::Kind::Live) {
                    result = trade_overlay::buildLive(model->collectLiveOverlay(q));
                } else if (!model->collectOverlayTrades(q.symbol, window.startMs, window.endMs,
                                                 trade_overlay::kMaxTrades, trades, &retainedFromMs,
                                                 OverlayTradeBudget::Newest, &budgetExceeded)) {
                    result.error = "overlay trade budget exceeded";
                } else {
                    if (budgetExceeded)
                        sLog_Data("TPO history trade budget: symbol=" << sentinel::logging::logString(q.symbol)
                                  << " window_start_ms=" << window.startMs << " window_end_ms=" << window.endMs
                                  << " trades_kept=" << trades.size() << " retained_from_ms=" << retainedFromMs
                                  << " request_id=" << sentinel::logging::logString(q.requestId));
                    const auto candles = trade_overlay::fetchTpoCandles(q, retainedFromMs,
                        [rest, &q](int64_t startSec, int64_t endSec, int64_t granularitySec, int limit) {
                            const char* name = trade_overlay::candleGranularityName(granularitySec);
                            if (!name) { CandleFetchResult bad; bad.error = "unsupported candle granularity"; return bad; }
                            return rest->fetchProductCandles(q.symbol, startSec, endSec, name, limit);
                        }, stopped);
                    if (stopped()) {
                        result.error = "overlay history cancelled";
                    } else if (!candles.ok) {
                        result.error = "TPO candle history fetch failed: " + candles.error;
                        sLog_Warning("Trade overlay candle fetch failed: symbol=" << sentinel::logging::logString(q.symbol) << " error=" << sentinel::logging::logString(candles.error, 256));
                    } else result = trade_overlay::build(q, trades, candles.candles, retainedFromMs);
                }
                return result;
            }, [] {}, [](Session& self) { self.overlayBusy_ = false; },
            [q, generation, requestFlag](Session& self, std::optional<trade_overlay::Result> value,
                                         std::string error) {
                auto result = value ? std::move(*value) : trade_overlay::Result{};
                if (!value) result.error = std::move(error);
                if (requestFlag && requestFlag->load()) return;  // cancelled by the client: no reply
                const auto it = self.overlays_.find(q.symbol);
                if (it == self.overlays_.end() || !self.subscriptions_.contains(q.symbol)) {
                    self.tpoRequestCancel_.erase(q.requestId);
                    return;
                }
                if (it->second.generation != generation) {
                    if (q.kind != trade_overlay::Kind::Live && self.overlayHistory_.size() < 8)
                        self.overlayHistory_.push_front(q); // rebuilt against the latest selection
                    else self.tpoRequestCancel_.erase(q.requestId);
                    return;
                }
                if (!q.requestId.empty()) self.tpoRequestCancel_.erase(q.requestId);
                if (!result.error.empty()) {
                    sLog_DataN(5000, "Trade overlay not published: symbol=" << sentinel::logging::logString(q.symbol) << " error=" << sentinel::logging::logString(result.error, 256));
                    self.send_overlay_publish_error(q, result.error);
                    return;
                }
                it->second.request.grid = result.grid;
                if (q.kind == trade_overlay::Kind::Live) {
                    it->second.request.previousMs = q.nowMs;
                    it->second.lastLiveError.clear();
                }
                for (const auto& message : result.messages) self.do_write(message);
                sLog_Probe("overlay.publish", "symbol=" << sentinel::logging::logString(q.symbol) << " messages=" << result.messages.size()
                           << " tf=" << q.tpoMs << " tick=" << result.grid.tick);
            });
        overlayBusy_ = queued;
        if (!queued) {
            tpoRequestCancel_.erase(q.requestId);
            send_overlay_publish_error(q, "overlay worker queue full");
        }
    }

