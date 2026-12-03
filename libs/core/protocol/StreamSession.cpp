// Keep chunk, candle and overlay history work on production workers.
// RecordingPage and LiveBuilder are test-only oracles, never serving paths.
// Session candle state and its single coalescing timer stay on the WebSocket executor;
// model callbacks enter through postModelEvent, so timer turns need no cross-thread lock.
// A candle's close tick is cached from its symbol's live-book wire tick and
// refreshed on book messages; trade callbacks never query the book.
// Only the explicitly selected (symbol, timeframe) emits 1m+ candles. Selection
// seeds on the model thread, FIFO with live callbacks; identical seeds are omitted.
// History never changes selection. Sub-minute streams retain their original gates.
// Selection symbols use subscription casing; malformed fields receive an error.
#include "StreamSession.hpp"
#include "metrics/MetricsRegistry.hpp"
#include "SentinelStreamServer.hpp"
#include "../servermodel/TradeOverlayPublisher.hpp"
#include <boost/asio/steady_timer.hpp>
#include "SentinelStreamProtocol.hpp"
#include "TradeHistoryWire.hpp"
#include "FlowHistoryPage.hpp"
#include "TradeHistoryPage.hpp"
#include "TradeRejectionWire.hpp"
#include "flow/FlowCodec.hpp"
#include "flow/FlowCompose.hpp"
#include "capture/RawCapture.hpp"
#include "RecordingCapability.hpp"
#include "ChunkWire.hpp"
#include "FlowChunkWire.hpp"
#include <list>
#include "SentinelLogging.hpp"
#include "LogString.hpp"
#include "../servermodel/SessionManager.hpp"
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/strand.hpp>
#include <algorithm>
#include <cmath>
#include <deque>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include <unordered_set>
#include <nlohmann/json.hpp>
#include <QByteArray>
#include <QHostAddress>
#include <QNetworkInterface>
#include "../marketdata/auth/Authenticator.hpp"
#include "../marketdata/rest/CoinbaseRestClient.hpp"
#include "../marketdata/model/TradeData.h"
#include "../trading/LiveTradingSession.hpp"
#include "Cpp20Utils.hpp"

#include <filesystem>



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

nlohmann::json candleItem(const OHLCVBar &bar, int64_t tfMs, bool isClosed) {
    nlohmann::json item;
    item["time_start_ms"] = bar.timestamp_ms;
    item["time_end_ms"] = bar.timestamp_ms + tfMs;
    item["open"] = bar.open;
    item["high"] = bar.high;
    item["low"] = bar.low;
    item["close"] = bar.close;
    item["volume"] = bar.volume;
    item["is_closed"] = isClosed;
    return item;
}

nlohmann::json candleFrame(const char* type, const std::string& symbol, int64_t timeframeMs,
                           const OHLCVBar& bar, int64_t seq, uint64_t selection, bool isClosed) {
    nlohmann::json payload;
    payload["type"] = type;
    payload["schema_version"] = protocol::SentinelProtocol::kCandleSchemaVersion;
    payload["symbol"] = symbol;
    payload["timeframe_ms"] = timeframeMs;
    payload["bucket_start_ms"] = bar.timestamp_ms;
    payload["seq"] = seq;
    if (timeframeMs >= 60000) payload["selection"] = selection;
    payload["candle"] = candleItem(bar, timeframeMs, isClosed);
    return payload;
}

nlohmann::json candleHistoryChunk(const std::string& symbol, int64_t timeframeMs,
                                  int64_t startTimeMs, int64_t endTimeMs,
                                  nlohmann::json candles, bool warming = false) {
    nlohmann::json payload;
    payload["type"] = "candle_history_chunk";
    payload["schema_version"] = protocol::SentinelProtocol::kCandleSchemaVersion;
    payload["symbol"] = symbol;
    payload["timeframe_ms"] = timeframeMs;
    payload["start_time_ms"] = startTimeMs;
    payload["end_time_ms"] = endTimeMs;
    if (warming) payload["status"] = "warming";
    payload["candles"] = std::move(candles);
    return payload;
}

} // namespace

void Session::recordPeak(std::atomic<size_t> &peak, size_t value) {
        auto old = peak.load(std::memory_order_relaxed);
        while (old < value && !peak.compare_exchange_weak(old, value, std::memory_order_relaxed)) {
        }
    }

void Session::releaseWrite(const PendingWrite& write) {
        if (write.rawLive) rawWriteSlot_->release(write.payload.size());
        else if (write.chunk) chunkBytes_ -= std::min(chunkBytes_, write.payload.size());
        else releasePendingWriteBytes(write.payload.size());
    }

void Session::releasePendingWriteBytes(size_t bytes) {
        size_t current = pendingWriteBytes_.load(std::memory_order_relaxed);
        while (!pendingWriteBytes_.compare_exchange_weak(
            current,
            (bytes >= current) ? 0U : current - bytes,
            std::memory_order_relaxed)) {
        }
    }

void Session::disconnectModelSignals() {
        QObject::disconnect(tradeConn_);
        QObject::disconnect(bookConn_);
        QObject::disconnect(bookSnapshotConn_);
        QObject::disconnect(barUpdatedConn_);
        QObject::disconnect(barClosedConn_);
        QObject::disconnect(liveRollupsConn_);
        tradeConn_ = {};
        bookConn_ = {};
        bookSnapshotConn_ = {};
        barUpdatedConn_ = {};
        barClosedConn_ = {};
        liveRollupsConn_ = {};
    }

void Session::requestClose(const char* reason) {
        flowReplayStop_.request_stop();
        if (closing_.load(std::memory_order_acquire) || closePosted_.exchange(true)) {
            return;
        }
        auto self = shared_from_this();
        net::post(ws_.get_executor(), [self, reason = std::string(reason)] {
            self->beginClose(reason.c_str());
        });
    }

    // Teardown is idempotent and executor-confined. Keep callback ownership weak,
    // close/drain on failure and bound queued bytes so disconnected sessions cannot linger.
void Session::beginClose(const char* reason) {
        flowReplayStop_.request_stop();
        if (closing_.exchange(true)) {
            return;
        }

        disconnectModelSignals();
        overlayTimer_.cancel();
        availabilityTimer_.cancel();
        candleTimer_.cancel();
        availability_.clear();
        overlayHistory_.clear();
        for (const auto& [symbol, view] : rawViews_) view->active.store(false);
        rawViews_.clear();
        for (const auto& [id, view] : flowViews_) view->active.store(false);
        flowViews_.clear();
        flowReplays_.clear();
        if (owner_ && m_tradingBroadcasterRegistered) {
            owner_->unregisterTradingBroadcaster(m_tradingBroadcasterId);
            m_tradingBroadcasterRegistered = false;
        }
        const size_t subscriptionCount = subscriptions_.size();
        subscriptions_.clear();

        beast::error_code ignored;
        beast::get_lowest_layer(ws_).cancel();
        beast::get_lowest_layer(ws_).socket().shutdown(tcp::socket::shutdown_both, ignored);
        beast::get_lowest_layer(ws_).socket().close(ignored);

        if (write_queue_.size() > 1) {
            for (auto it = std::next(write_queue_.begin()); it != write_queue_.end(); ++it)
                releaseWrite(*it);
            write_queue_.erase(std::next(write_queue_.begin()), write_queue_.end());
        }

        if (owner_) {
            owner_->unregisterSession(this);
        }
        sLog_App("Sentinel client session closed: peer=" << peer_ << " reason=" << reason
                 << " subscriptions=" << subscriptionCount);
    }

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

std::shared_ptr<recording::ChunkService> Session::chunkService() const {
        return owner_ ? owner_->m_chunks : nullptr;
    }

std::string Session::chunkEnvelope(uint64_t req, const std::vector<uint8_t>& body) {
        const auto wire = heatmap::encodeChunkEnvelope(req, body);
        return std::string(reinterpret_cast<const char*>(wire.data()), wire.size());
    }

    // Immediate refusals are small and go through the ordinary write limit.
void Session::sendChunkError(uint64_t req, const heatmap::ChunkKey& key, heatmap::ChunkError code,
                        const std::string& message) {
        sLog_Probe("chunks.refuse", "peer=" << peer_ << " req=" << req << " start=" << key.startMs
                   << " code=" << heatmap::chunkErrorName(code) << " message=" << sentinel::logging::logString(message, 256));
        do_write(chunkEnvelope(req, *recording::chunkErrorFrame(key, code, message)), true);
    }

void Session::handleHeatmapChunkRequest(const nlohmann::json& j) {
        protocol::chunkwire::Request q;
        if (const auto error = protocol::chunkwire::parseRequest(j, q)) {
            sLog_Warning("Chunk request rejected: peer=" << peer_ << " req=" << q.req << " reason=" << sentinel::logging::logString(*error, 256));
            sendChunkError(q.req, {q.symbol, q.source, q.levelMs, 0}, heatmap::ChunkError::InvalidRequest, *error);
            return;
        }
        const auto service = chunkService();
        size_t admitted = 0;
        for (size_t i = 0; i < q.starts.size(); ++i) {
            const auto key = q.key(i);
            if (!service) {
                sendChunkError(q.req, key, heatmap::ChunkError::Unavailable, "recording chunks unavailable");
                continue;
            }
            if (chunkJobs_ >= kMaxChunkJobs || chunkBytes_ >= kMaxChunkBytes) {
                sendChunkError(q.req, key, heatmap::ChunkError::Busy,
                               "session chunk budget exhausted: jobs=" + std::to_string(chunkJobs_) +
                               " bytes=" + std::to_string(chunkBytes_));
                continue;
            }
            ++chunkJobs_;
            const bool queued = offload(HistoryPool::Disk,
                [service, key, have = q.haveHash[i], req = q.req](std::stop_token) {
                    return chunkEnvelope(req, *service->serve(key, have));
                }, [] {}, [](Session& self) { if (self.chunkJobs_) --self.chunkJobs_; },
                [key, req = q.req](Session& self, std::optional<std::string> payload, std::string error) {
                    if (!payload) {
                        sLog_Warning("Heatmap chunk request failed: symbol=" << sentinel::logging::logString(key.symbol) << " error=" << sentinel::logging::logString(error, 256));
                        payload = chunkEnvelope(req, *recording::chunkErrorFrame(
                            key, heatmap::ChunkError::BuildFailed, "chunk build failed"));
                    }
                    self.onChunkReply(std::move(*payload));
                });
            if (!queued) {
                --chunkJobs_;
                sendChunkError(q.req, key, heatmap::ChunkError::Busy, "server chunk workers busy");
                continue;
            }
            ++admitted;
        }
        sLog_Probe("chunks.request", "peer=" << peer_ << " req=" << q.req << " symbol=" << sentinel::logging::logString(q.symbol)
                   << " source=" << sentinel::logging::logString(q.source) << " level=" << q.levelMs << " starts=" << q.starts.size()
                   << " admitted=" << admitted << " jobs=" << chunkJobs_ << " bytes=" << chunkBytes_);
    }

    // Executor: job accounting has settled; admit the completed payload.
void Session::onChunkReply(std::string payload) {
        enqueue({.payload = std::move(payload), .binary = true}, WriteCharge::ChunkChargeNow);
    }

    // Every admitted start completes with one response, including a generation
    // change between worker completion and queue admission.
bool Session::queueFlowChunkItem(const std::shared_ptr<recording::FlowChunkService>& service,
                            const std::shared_ptr<FlowChunkBatch>& batch, size_t n,
                            std::function<void(const protocol::chunks::Key&)> after) {
        ++chunkJobs_;
        const auto key = batch->items[n].key;
        using Result = std::pair<recording::FlowChunkService::Reply, std::string>;
        const bool queued = offload(HistoryPool::Disk,
            [service, batch, key, have = batch->items[n].have, after = std::move(after)](std::stop_token) {
                recording::FlowChunkService::Reply reply;
                try { reply = service->serve(key, have); }
                catch (...) {
                    if (after) after(key);
                    throw;
                }
                auto payload = reply.bytes ? chunkEnvelope(batch->req, *reply.bytes) : std::string{};
                if (after) after(key);
                return Result{std::move(reply), std::move(payload)};
            }, [] {}, [](Session& self) { if (self.chunkJobs_) --self.chunkJobs_; },
            [service, batch, n, key](Session& self, std::optional<Result> result, std::string error) {
                if (!result) {
                    sLog_Warning("Flow chunk request failed instrument=" << sentinel::logging::logString(key.instrument) << " start=" << key.startMs << " error=" << sentinel::logging::logString(error, 256));
                    recording::FlowChunkService::Reply reply;
                    reply.bytes = recording::FlowChunkService::error(key, heatmap::ChunkError::BuildFailed,
                                                                      "flow chunk build failed");
                    auto payload = chunkEnvelope(batch->req, *reply.bytes);
                    result = Result{std::move(reply), std::move(payload)};
                }
                auto& item = batch->items[n];
                item.reply = std::move(result->first); item.payload = std::move(result->second);
                item.ready = true; item.charged = true;
                self.chunkBytes_ += item.payload.size();
                self.drainFlowChunks(batch, service);
            });
        if (!queued) --chunkJobs_;
        return queued;
    }

    // Completed replies waiting for an earlier start count against the same
    // byte budget as socket-queued chunks. Refusals retain ordinary accounting.
void Session::drainFlowChunks(const std::shared_ptr<FlowChunkBatch>& batch,
                         const std::shared_ptr<recording::FlowChunkService>& service) {
        while (batch->next < batch->items.size() && batch->items[batch->next].ready) {
            auto& item = batch->items[batch->next];
            const auto bytes = item.payload.size();
            const bool idle = write_queue_.empty();
            if (item.charged) {
                const bool accepted = service->admit(item.key, item.reply, [&] {
                    enqueue({.payload = std::move(item.payload), .binary = true}, WriteCharge::ChunkAlreadyCharged);
                });
                if (accepted) {
                    if (idle) internal_async_write();
                    item.reply = {}; ++batch->next; continue;
                }
                chunkBytes_ -= std::min(chunkBytes_, bytes);
                item.reply = {}; item.payload.clear();
                if (!item.retried) {
                    item.retried = true; item.ready = false;
                    if (chunkJobs_ < kMaxChunkJobs && chunkBytes_ < kMaxChunkBytes &&
                        queueFlowChunkItem(service, batch, batch->next)) return;
                    item.ready = true;
                    item.payload = chunkEnvelope(batch->req, *recording::FlowChunkService::error(
                        item.key, heatmap::ChunkError::Busy, "server chunk workers busy"));
                } else {
                    const auto code = service->servable(item.key) ? heatmap::ChunkError::Busy
                                                                   : heatmap::ChunkError::Unavailable;
                    item.payload = chunkEnvelope(batch->req, *recording::FlowChunkService::error(
                        item.key, code, "flow chunk changed during request"));
                }
                item.charged = false;
            }
            if (!item.payload.empty()) do_write(std::move(item.payload), true);
            item.reply = {}; ++batch->next;
        }
    }

void Session::handleFlowChunkRequest(const nlohmann::json& j) {
        protocol::flowchunks::Request q;
        if (const auto error = protocol::flowchunks::parseRequest(j, q)) {
            do_write(chunkEnvelope(q.req, *recording::FlowChunkService::error(q.key,
                heatmap::ChunkError::InvalidRequest, *error)), true);
            return;
        }
        const auto service = owner_->m_flowChunks;
        auto batch = std::make_shared<FlowChunkBatch>(); batch->req = q.req; batch->items.resize(q.starts.size());
        for (size_t n = 0; n < q.starts.size(); ++n) {
            auto& item = batch->items[n]; item.key = q.at(n); item.have = q.have[n];
            auto refuse = [&](heatmap::ChunkError code, const char* message) {
                item.payload = chunkEnvelope(q.req, *recording::FlowChunkService::error(item.key, code, message));
                item.ready = true;
            };
            if (!service) { refuse(heatmap::ChunkError::Unavailable, "flow chunks unavailable"); continue; }
            if (chunkJobs_ >= kMaxChunkJobs || chunkBytes_ >= kMaxChunkBytes) {
                refuse(heatmap::ChunkError::Busy, "session chunk budget exhausted"); continue;
            }
            if (!queueFlowChunkItem(service, batch, n, owner_->m_afterFlowChunkServeForTest))
                refuse(heatmap::ChunkError::Busy, "server chunk workers busy");
        }
        drainFlowChunks(batch, service);
    }

void Session::pushFlowAvailability(const std::string& id) {
        const auto service = owner_->m_flowChunks;
        const auto state = flowAvailability_.at(id);
        const auto now = std::chrono::steady_clock::now();
        if (!service || closing_.load() || state->busy || now - state->lastSent < std::chrono::seconds(1)) return;
        const auto fingerprint = service->fingerprint(id);
        if (!state->refresh && !state->sent.empty() && state->fingerprint == fingerprint) return;
        state->busy = true;
        using Result = std::pair<std::optional<recording::FlowChunkStore::Snapshot>, std::string>;
        const bool queued = offload(HistoryPool::Disk,
            [service, id](std::stop_token) {
                auto snapshot = service->availability(id);
                auto payload = snapshot ? protocol::flowchunks::availability(id, *snapshot).dump() : std::string{};
                return Result{std::move(snapshot), std::move(payload)};
            }, [] {}, [state](Session&) { state->busy = false; },
            [service, id, state](Session& self, std::optional<Result> result, std::string error) {
                if (!result) {
                    sLog_Warning("Flow chunk availability failed instrument=" << sentinel::logging::logString(id) << " error=" << sentinel::logging::logString(error, 256));
                    return;
                }
                auto& [snapshot, payload] = *result;
                const auto it = self.flowAvailability_.find(id);
                if (it == self.flowAvailability_.end() || it->second != state) return;
                if (!snapshot || payload.empty()) return;
                const auto fingerprint = std::pair(snapshot->serial, snapshot->liveFromMs);
                if (service->fingerprint(id) != fingerprint) return;
                state->fingerprint = fingerprint;
                if (!state->refresh && payload == state->sent) return;
                state->refresh = false; state->sent = payload; state->lastSent = std::chrono::steady_clock::now();
                // Queue availability before adopting its sealed set. Later
                // live frames on this executor cannot overtake the notice.
                self.do_write(std::move(payload));
                auto sealed = std::make_shared<std::set<int64_t>>();
                for (const auto& range : snapshot->levels[0])
                    for (auto hour = range.fromMs; hour < range.toMs; hour += 3'600'000)
                        sealed->insert(hour);
                state->sealedHours = sealed;
                const auto symbol = id.substr(std::string("coinbase:").size());
                for (const auto& [subId, view] : self.flowViews_)
                    if (view->symbol == symbol)
                        std::atomic_store_explicit(&view->sealedHours,
                            std::shared_ptr<const std::set<int64_t>>(sealed), std::memory_order_release);
                QMetaObject::invokeMethod(&self.model_, [model = &self.model_, symbol] {
                    model->onFlowAvailabilityChanged(symbol);
                }, Qt::QueuedConnection);
            });
        if (!queued) state->busy = false;
    }

void Session::handleFlowAvailabilitySubscribe(const nlohmann::json& j) {
        std::vector<std::string> ids;
        if (const auto error = protocol::flowchunks::parseSubscribe(j, ids)) {
            send_error("chunk_availability_subscribe", "", *error); return;
        }
        if (!owner_->m_flowChunks) {
            send_error("chunk_availability_subscribe", "", "flow chunks unavailable");
            return;
        }
        std::erase_if(flowAvailability_, [&](const auto& item) {
            return std::find(ids.begin(), ids.end(), item.first) == ids.end();
        });
        for (const auto& id : ids) {
            auto& state = flowAvailability_[id];
            if (!state) state = std::make_shared<FlowAvailabilityState>();
            state->refresh = true; pushFlowAvailability(id);
        }
    }

void Session::pushAvailability(const std::string& symbol) {
        const auto service = chunkService();
        if (!service || closing_.load()) return;
        auto& state = availability_[symbol];
        if (state.busy) return;
        auto fingerprint = service->availabilityFingerprint(symbol);
        if (!state.sent.empty() && fingerprint == state.fingerprint) return;
        state.busy = true;
        const bool queued = offload(HistoryPool::Disk,
            [service, symbol](std::stop_token) {
                return protocol::chunkwire::buildAvailability(symbol, service->availability(symbol)).dump();
            }, [] {}, [symbol](Session& self) {
                const auto it = self.availability_.find(symbol);
                if (it != self.availability_.end()) it->second.busy = false;
            }, [symbol, fingerprint](Session& self, std::optional<std::string> payload, std::string error) mutable {
                if (!payload) {
                    sLog_Warning("Heatmap availability failed: symbol=" << sentinel::logging::logString(symbol) << " error=" << sentinel::logging::logString(error, 256));
                    return;
                }
                self.onAvailability(symbol, std::move(fingerprint), std::move(*payload));
            });
        if (!queued) state.busy = false; // the availability timer retries
    }

void Session::onAvailability(const std::string& symbol, std::vector<int64_t> fingerprint, std::string payload) {
        if (closing_.load()) return;
        const auto it = availability_.find(symbol);
        if (it == availability_.end()) return; // unsubscribed meanwhile
        if (payload.empty()) return;            // failed; the timer retries
        it->second.fingerprint = std::move(fingerprint);
        if (payload == it->second.sent) return;
        it->second.sent = payload;
        do_write(std::move(payload));
    }

void Session::armAvailabilityTimer() {
        if (closing_.load()) return;
        availabilityTimer_.expires_after(std::chrono::seconds(1));
        availabilityTimer_.async_wait([weak = weak_from_this()](beast::error_code ec) {
            if (auto self = weak.lock(); self && !ec && !self->closing_.load()) {
                std::vector<std::string> symbols;
                for (const auto& [symbol, state] : self->availability_) symbols.push_back(symbol);
                for (const auto& symbol : symbols) self->pushAvailability(symbol);
                for (const auto& [id, state] : self->flowAvailability_) self->pushFlowAvailability(id);
                self->armAvailabilityTimer();
            }
        });
    }

void Session::dropSymbol(const std::string& symbol) {
        const bool removed = !symbol.empty() && subscriptions_.erase(symbol) > 0;
        for (auto& [key, candle] : candleStates_)
            if (candle.symbol == symbol) candle.pending = false;
        if (candleSymbol_ == symbol) {
            candleSymbol_.clear();
            candleTimeframeMs_ = 0;
        }
        bookTicks_.erase(symbol);
        if (const auto it = rawViews_.find(symbol); it != rawViews_.end()) {
            it->second->active.store(false);
            rawViews_.erase(it);
        }
        if (const auto it = overlays_.find(symbol); it != overlays_.end())
            it->second.cancelled->store(true);
        overlays_.erase(symbol);
        availability_.erase(symbol);
        std::erase_if(overlayHistory_, [&](const auto& q) {
            if (q.symbol != symbol) return false;
            // Queued pages never reach pumpOverlays(); release their cancel flags here.
            if (const auto c = tpoRequestCancel_.find(q.requestId); c != tpoRequestCancel_.end()) {
                c->second->store(true);
                tpoRequestCancel_.erase(c);
            }
            return true;
        });
        sLog_Data("Client unsubscribe: peer=" << peer_ << " symbol=" << sentinel::logging::logString(symbol)
                  << " removed=" << removed << " subscriptions=" << subscriptions_.size());
    }

void Session::handleSubscribe(const nlohmann::json& j) {
        std::string symbol = j.value("symbol", "");
        if (!symbol.empty()) {
            uppercaseSymbol(symbol);
            const auto admission = !subscriptions_.contains(symbol) && owner_
                ? owner_->notifyClientSubscribed(symbol) : SentinelStreamServer::FeedAdmission::Accepted;
            if (admission != SentinelStreamServer::FeedAdmission::Accepted) {
                do_write(nlohmann::json{{"type", "error"}, {"context", "subscribe"},
                    {"code", "invalid_product"}, {"symbol", symbol},
                    {"message", "Cannot subscribe to " + symbol + ": invalid product."}}.dump());
                return;
            }
            const bool inserted = subscriptions_.insert(symbol).second;
            sLog_Data("Client subscribe: peer=" << peer_ << " symbol=" << sentinel::logging::logString(symbol)
                      << " new=" << inserted << " subscriptions=" << subscriptions_.size());

            nlohmann::json ack;
            ack["type"] = "ack";
            ack["symbol"] = symbol;
            do_write(ack.dump());

            auto& hotData = model_.ensureSymbol(symbol);
            const auto book = hotData.liveBook.snapshotLevels();
            on_book_snapshot(QString::fromStdString(symbol), book.bids, book.asks,
                             book.tickSize, book.tickSize > 0.0 ? QStringLiteral("ready")
                                                             : QStringLiteral("unavailable"), book.version);
            // Availability is (re)sent on every subscribe, then on change.
            availability_[symbol].sent.clear();
            pushAvailability(symbol);
            if (inserted && candleSymbol_ == symbol) seedCandleSelection(false);
        }
    }

void Session::handleHeatmapLiveUnsubscribe(const nlohmann::json& j) {
        if (!j.contains("symbol") || !j["symbol"].is_string()) {
            send_error("heatmap_live_unsubscribe", "", "symbol is required");
            return;
        }
        const auto symbol = j["symbol"].get<std::string>();
        if (const auto it = rawViews_.find(symbol); it != rawViews_.end()) {
            it->second->active.store(false);
            rawViews_.erase(it);
            sLog_Data("Raw heatmap unsubscribe: peer=" << peer_ << " symbol=" << sentinel::logging::logString(symbol));
        }
    }

void Session::handleCandleHistoryRequest(const nlohmann::json& j) {
        std::string symbol = j.value("symbol", "");
        const int64_t timeframeMs = j.value("timeframe_ms", static_cast<int64_t>(0));
        int64_t endTimeMs = j.value("end_time_ms", static_cast<int64_t>(0));
        int limit = j.value("limit", 350);

        if (symbol.empty() || timeframeMs <= 0) {
            send_error("candle_history_request", symbol, "missing symbol or timeframe_ms");
            return;
        }

        if (limit <= 0) {
            limit = 350;
        }
        if (limit > 350) {
            limit = 350;
        }

        if (endTimeMs <= 0) {
            endTimeMs = wallClockMs();
        }

        const auto &configured = owner_->serverConfig().chart.timeframesMs;
        if (std::find(configured.begin(), configured.end(), timeframeMs) == configured.end()) {
            send_error("candle_history_request", symbol, "unsupported timeframe_ms");
            return;
        }
        if (candleHistoryFromMemory(timeframeMs)) {
            if (!model_.candleHistoryReady(symbol)) {
                // The startup rebuild has not ended: the client keeps
                // the request and retries it; live bars still flow.
                const int64_t startTimeMs =
                    std::max<int64_t>(0, endTimeMs - timeframeMs * static_cast<int64_t>(limit));
                sLog_Probe("candles.warming", "symbol=" << sentinel::logging::logString(symbol) << " tfMs=" << timeframeMs
                                                        << " endMs=" << endTimeMs);
                do_write(candleHistoryChunk(symbol, timeframeMs, startTimeMs, endTimeMs,
                                            nlohmann::json::array(), true).dump());
                return;
            }
            const auto history = model_.getHistory(symbol, timeframeMs, endTimeMs, limit);
            const int64_t nowMs = wallClockMs();

            int64_t startTimeMs = endTimeMs - (timeframeMs * static_cast<int64_t>(limit));
            if (startTimeMs < 0) {
                startTimeMs = 0;
            }
            auto arr = nlohmann::json::array();
            for (const auto &bar : history) {
                const bool isClosed = (bar.timestamp_ms + timeframeMs) <= nowMs;
                auto item = candleItem(bar, timeframeMs, isClosed);
                arr.push_back(std::move(item));
            }
            sLog_Data("Candle history sent: symbol=" << sentinel::logging::logString(symbol) << " tfMs=" << timeframeMs << " source=memory"
                                                     << " endMs=" << endTimeMs << " limit=" << limit
                                                     << " candles=" << arr.size());
            do_write(candleHistoryChunk(symbol, timeframeMs, startTimeMs, endTimeMs,
                                        std::move(arr)).dump());
            return;
        }

        if (!candleHistoryFromRest(timeframeMs)) {
            send_error("candle_history_request", symbol, "unsupported timeframe_ms");
            return;
        }

        const int64_t startTimeMs = endTimeMs - (timeframeMs * static_cast<int64_t>(limit));
        if (startTimeMs <= 0) {
            send_error("candle_history_request", symbol, "invalid start time");
            return;
        }

        auto* rest = &owner_->restClient();
        const bool queued = offload(HistoryPool::Network,
            [rest, symbol, timeframeMs, endTimeMs, startTimeMs, limit](std::stop_token stop) {
                sentinel::logging::setCurrentThreadName("candle-fetch");
                const auto cancelled = [stop] { return stop.stop_requested(); };
                auto res = rest->fetchClosedCandleHistory(
                    symbol, timeframeMs / 1000, startTimeMs / 1000, endTimeMs / 1000, cancelled);
                if (cancelled()) return std::string{};
                if (!res.ok) throw std::runtime_error("fetch failed: " + res.error);

                auto arr = nlohmann::json::array();
                for (auto& bar : res.candles) {
                    auto item = candleItem(bar, timeframeMs, bar.is_closed);
                    arr.push_back(std::move(item));
                }
                sLog_Data("Candle history sent: symbol=" << sentinel::logging::logString(symbol) << " tfMs=" << timeframeMs
                                                         << " source=rest window=[" << startTimeMs << ".."
                                                         << endTimeMs << "]"
                                                         << " limit=" << limit << " candles=" << arr.size());
                return candleHistoryChunk(symbol, timeframeMs, startTimeMs, endTimeMs, std::move(arr)).dump();
            }, [] {}, [](Session&) {},
            [symbol](Session& self, std::optional<std::string> payload, std::string error) {
                if (!payload) self.send_error("candle_history_request", symbol, error);
                else if (!payload->empty()) self.do_write(std::move(*payload));
            });
        if (!queued) send_error("candle_history_request", symbol, "history worker queue is full");
    }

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

void Session::handleUnsubscribe(const nlohmann::json& j) {
        std::string symbol = j.value("symbol", "");
        uppercaseSymbol(symbol);
        dropSymbol(symbol);
    }

Session::Session(tcp::socket&& socket, ssl::context& ctx,
                     ServerDataModel& model, SentinelStreamServer* owner)
        : ws_(std::move(socket), ctx)
        , model_(model)
        , owner_(owner)
    {
        beast::error_code ec;
        const auto endpoint = beast::get_lowest_layer(ws_).socket().remote_endpoint(ec);
        peer_ = ec ? std::string("unknown")
                   : endpoint.address().to_string() + ":" + std::to_string(endpoint.port());
    }

Session::~Session() {
        for (const auto& [id, view] : flowViews_) view->active.store(false);
        for (const auto& [symbol, view] : rawViews_) view->active.store(false);
        disconnectModelSignals();
    }

void Session::run() {
        net::dispatch(ws_.get_executor(),
            beast::bind_front_handler(
                &Session::on_run,
                shared_from_this()));
    }

void Session::stop() {
        requestClose("server stopping");
    }

void Session::on_run() {
        beast::get_lowest_layer(ws_).expires_after(std::chrono::seconds(30));
        ws_.next_layer().async_handshake(
            ssl::stream_base::server,
            beast::bind_front_handler(
                &Session::on_ssl_handshake,
                shared_from_this()));
    }

void Session::on_ssl_handshake(beast::error_code ec) {
        if (ec) {
            return fail(ec, "ssl_handshake");
        }

        beast::get_lowest_layer(ws_).expires_never();
        ws_.set_option(
            websocket::stream_base::timeout::suggested(
                beast::role_type::server));

        ws_.set_option(websocket::stream_base::decorator(
            [](websocket::response_type& res) {
                res.set(http::field::server,
                    std::string(BOOST_BEAST_VERSION_STRING) +
                        " sentinel-server");
            }));

        ws_.async_accept(
            beast::bind_front_handler(
                &Session::on_accept,
                shared_from_this()));
    }

void Session::on_accept(beast::error_code ec) {
        if(ec)
            return fail(ec, "accept");

        sLog_App("Sentinel client connected: peer=" << peer_);
        auto self = shared_from_this();
        auto weak = std::weak_ptr<Session>(self);

        if (owner_) {
            auto configPayload = buildServerConfigPayload(owner_->serverConfig(),
                                                          owner_->m_model.recordingAvailable());
            do_write(configPayload.dump());
        }
        
        tradeConn_ = QObject::connect(&model_, &ServerDataModel::tradeBroadcast, 
            [weak](const Trade& trade) {
                if (auto self = weak.lock()) {
                    self->postModelEvent([trade](Session& session) {
                        session.on_trade(trade);
                    });
                }
            });
            
        bookConn_ = QObject::connect(&model_, &ServerDataModel::bookUpdateBroadcast,
            [weak](const QString& productId, const std::vector<BookDelta>& deltas,
                   double minPrice, double tickSize, uint64_t bookVersion) {
                if (auto self = weak.lock()) {
                    self->postModelEvent([productId, deltas, minPrice, tickSize, bookVersion](Session& session) {
                        session.on_book_update(productId, deltas, minPrice, tickSize, bookVersion);
                    });
                }
            });
        bookSnapshotConn_ = QObject::connect(&model_, &ServerDataModel::bookSnapshotBroadcast,
            [weak](const QString& productId, const std::vector<OrderBookLevel>& bids,
                   const std::vector<OrderBookLevel>& asks, double tickSize, const QString& status,
                   uint64_t bookVersion) {
                if (auto self = weak.lock()) {
                    self->postModelEvent([productId, bids, asks, tickSize, status, bookVersion](Session& session) {
                        session.on_book_snapshot(productId, bids, asks, tickSize, status, bookVersion);
                    });
                }
            });

        barUpdatedConn_ = QObject::connect(&model_, &ServerDataModel::barUpdated,
            [weak](const QString& symbol, int64_t timeframeMs, const OHLCVBar& bar) {
                if (auto self = weak.lock()) {
                    self->postModelEvent([symbol, timeframeMs, bar](Session& session) {
                        session.on_bar_updated(symbol, timeframeMs, bar);
                    });
                }
            });

        liveRollupsConn_ = QObject::connect(&model_, &ServerDataModel::liveRollupsUpdated,
            [weak](const QString& symbol, const std::vector<TimeframeBar>& bars) {
                if (auto self = weak.lock()) {
                    self->postModelEvent([symbol, bars](Session& session) {
                        for (const auto& live : bars) session.on_bar_updated(symbol, live.timeframeMs, live.bar);
                    });
                }
            });

        barClosedConn_ = QObject::connect(&model_, &ServerDataModel::barClosed,
            [weak](const QString& symbol, int64_t timeframeMs, const OHLCVBar& bar) {
                if (auto self = weak.lock()) {
                    self->postModelEvent([symbol, timeframeMs, bar](Session& session) {
                        session.on_bar_closed(symbol, timeframeMs, bar);
                    });
                }
            });
        if (owner_) {
            // Register for trading/algo broadcast messages
            m_tradingBroadcasterId = owner_->registerTradingBroadcaster(
                [weak](const std::string& json) {
                    if (auto self = weak.lock()) {
                        self->postModelEvent([json](Session& session) {
                            session.do_write(json);
                        });
                    }
                });
            m_tradingBroadcasterRegistered = true;
            // Trading calls, their broadcasts and this snapshot all run on the server's one
            // I/O thread: a result published before it is in it, one published after it is
            // queued behind it.
            if (auto* tradingSession = owner_->tradingSessionPtr()) {
                auto snapshot = tradingSession->snapshot();
                snapshot.reason = "connect";
                postModelEvent([json = trading::tradingSnapshotJson(snapshot).dump()](Session& session) {
                    session.do_write(json);
                });
            }
        }
        armOverlayTimer();
        armAvailabilityTimer();
        do_read();
    }

void Session::do_read() {
        ws_.async_read(
            buffer_,
            beast::bind_front_handler(
                &Session::on_read,
                shared_from_this()));
    }

void Session::on_read(beast::error_code ec, std::size_t bytes_transferred) {
        boost::ignore_unused(bytes_transferred);

        if(ec == websocket::error::closed) {
            // beginClose logs the peer, reason and subscription count.
            beginClose("peer closed");
            return;
        }

        if(ec)
            return fail(ec, "read");

        if (ws_.got_binary()) {
            // Clients send JSON requests only; binary frames are server -> client.
            sLog_Warning("Ignoring binary frame from client: peer=" << peer_ << " bytes=" << buffer_.size());
            buffer_.consume(buffer_.size());
            do_read();
            return;
        }
        std::string msg = beast::buffers_to_string(buffer_.data());
        handle_message(msg);
        buffer_.consume(buffer_.size());
        do_read();
    }

void Session::handle_message(const std::string& msg) {
        using Json = nlohmann::json;
        using Handler = void (*)(Session&, const Json&, const std::string&);
        static constexpr struct { const char* type; Handler handler; } messages[] = {
            {"subscribe", [](Session& s, const Json& j, const std::string&) { s.handleSubscribe(j); }},
            {"candle_live_select", [](Session& s, const Json& j, const std::string&) { s.selectCandle(j); }},
            {"flow_history_request", [](Session& s, const Json& j, const std::string&) { s.handleFlowHistory(j); }},
            {"trade_history_request", [](Session& s, const Json& j, const std::string&) { s.handleTradeHistory(j); }},
            {"flow_live_subscribe", [](Session& s, const Json& j, const std::string&) { s.handleFlowSubscribe(j); }},
            {"flow_live_unsubscribe", [](Session& s, const Json& j, const std::string&) { s.handleFlowUnsubscribe(j); }},
            {"heatmap_live_subscribe", [](Session& s, const Json& j, const std::string&) { s.handleLiveSubscribe(j); }},
            {"heatmap_live_unsubscribe", [](Session& s, const Json& j, const std::string&) { s.handleHeatmapLiveUnsubscribe(j); }},
            {"chunk_request", [](Session& s, const Json& j, const std::string&) { s.handleFlowChunkRequest(j); }},
            {"chunk_availability_subscribe", [](Session& s, const Json& j, const std::string&) { s.handleFlowAvailabilitySubscribe(j); }},
            {"heatmap_chunk_request", [](Session& s, const Json& j, const std::string&) { s.handleHeatmapChunkRequest(j); }},
            {"tpo_history_request", [](Session& s, const Json& j, const std::string&) { s.requestOverlayHistory(j); }},
            {"tpo_history_cancel", [](Session& s, const Json& j, const std::string&) { s.cancelOverlayHistory(j); }},
            {"candle_history_request", [](Session& s, const Json& j, const std::string&) { s.handleCandleHistoryRequest(j); }},
            {"trade_command", [](Session& s, const Json&, const std::string& msg) { s.handleTradeCommand(msg); }},
            {"algo_command", [](Session& s, const Json& j, const std::string&) { s.handleAlgoCommand(j); }},
            {"unsubscribe", [](Session& s, const Json& j, const std::string&) { s.handleUnsubscribe(j); }},
        };
        try {
            auto j = nlohmann::json::parse(msg);
            // value() preserves the existing exception/no-reply path for non-objects.
            const auto typeValue = j.value("type", Json{});
            std::string type = typeValue.is_string() ? typeValue.get<std::string>() : "";
            for (const auto& message : messages) {
                if (type == message.type) {
                    message.handler(*this, j, msg);
                    return;
                }
            }
            static sentinel::log_throttle::Site warnings;
            uint32_t suppressed = 0;
            const bool logWarning = warnings.admit(5000, sentinel::log_throttle::nowMs(), suppressed);
            const auto typeForLog = logWarning ? sentinel::logging::logString(type) : std::string{};
            if (type.size() > 64) {
                size_t end = 64;
                // Parsed JSON strings are valid UTF-8; back up over continuation bytes.
                while ((static_cast<unsigned char>(type[end]) & 0xc0) == 0x80) --end;
                type.resize(end);
            }
            Json error{{"type", "error"}, {"context", "unknown_type"}, {"code", "unknown_type"},
                       {"request_type", type}, {"message", "unsupported message type"}};
            if (const auto req = j.find("req"); req != j.end() && req->is_number_unsigned())
                error["req"] = *req;
            if (logWarning) {
                sLog_Warning("Unsupported stream message type: peer=" << peer_ << " type=" << typeForLog
                             << sentinel::log_throttle::Suppressed{suppressed});
            }
            do_write(error.dump());
        } catch (const std::exception& e) {
            sLog_Error("Server message parse error: peer=" << peer_ << " bytes=" << msg.size()
                       << " error=" << sentinel::logging::logString(e.what(), 256));
        }
    }

void Session::on_trade(const Trade& trade) {
        if (subscriptions_.find(trade.product_id) == subscriptions_.end()) return;
        
        nlohmann::json j;
        j["type"] = "trade";
        j["product_id"] = trade.product_id;
        j["price"] = trade.price;
        j["size"] = trade.size;
        j["side"] = trade.side == AggressorSide::Buy ? "buy"
                    : trade.side == AggressorSide::Sell ? "sell" : "unknown";
        j["side_basis"] = "aggressor";
        j["time"] = Cpp20Utils::formatExchangeTimestamp(trade.timestamp);
        j["trade_id"] = trade.trade_id;
        
        do_write(j.dump());
    }

void Session::on_book_snapshot(const QString& productId, const std::vector<OrderBookLevel>& bids,
                          const std::vector<OrderBookLevel>& asks, double tickSize,
                          const QString& status, uint64_t bookVersion) {
        const auto pid = productId.toStdString();
        if (subscriptions_.find(pid) == subscriptions_.end()) return;
        const bool ready = std::isfinite(tickSize) && tickSize > 0.0 && !bids.empty() && !asks.empty() &&
                           status == QStringLiteral("ready");
        refreshCandleTick(pid, ready ? tickSize : 0.0);
        const auto wireStatus = ready ? std::string("ready")
                                      : status == QStringLiteral("ready") ? std::string("aggregation_unavailable")
                                                                           : status.toStdString();
        nlohmann::json j{{"type", "snapshot"}, {"symbol", pid}, {"tick_size", ready ? tickSize : 0.0},
                         {"book_status", wireStatus}, {"book_version", bookVersion}};
        j["bids"] = nlohmann::json::array();
        j["asks"] = nlohmann::json::array();
        if (ready) {
            for (const auto& level : bids) j["bids"].push_back({{"p", level.price}, {"q", level.size}});
            for (const auto& level : asks) j["asks"].push_back({{"p", level.price}, {"q", level.size}});
        }
        do_write(j.dump());
    }

void Session::on_book_update(const QString& productId, const std::vector<BookDelta>& deltas,
                        double minPrice, double tickSize, uint64_t bookVersion) {
        std::string pid = productId.toStdString();
        if (subscriptions_.find(pid) == subscriptions_.end()) return;
        refreshCandleTick(pid, tickSize);

        nlohmann::json j;
        j["type"] = "l2update";
        j["product_id"] = pid;
        j["tick_size"] = tickSize;
        j["book_version"] = bookVersion;
        
        std::vector<nlohmann::json> deltaJson;
        deltaJson.reserve(deltas.size());
        for (const auto& d : deltas) {
            deltaJson.push_back({
                {"side", d.isBid ? "bid" : "ask"},
                {"price", minPrice + double(d.idx) * tickSize},
                {"size", d.qty}
            });
        }
        j["deltas"] = deltaJson;
        
        do_write(j.dump());
    }

bool Session::acceptsCandle(const std::string& symbol, int64_t timeframeMs) const {
        return subscriptions_.contains(symbol) &&
            (timeframeMs < 60000 || (symbol == candleSymbol_ && timeframeMs == candleTimeframeMs_));
    }

void Session::acknowledgeCandleSelection() {
        do_write(nlohmann::json{{"type", "candle_live_selected"}, {"symbol", candleSymbol_},
            {"timeframe_ms", candleTimeframeMs_}, {"selection", candleSelection_}}.dump());
    }

void Session::seedCandleSelection(bool acknowledge) {
        const auto symbol = candleSymbol_;
        const auto tf = candleTimeframeMs_;
        const auto selection = candleSelection_;
        if (!tf || !subscriptions_.contains(symbol)) {
            if (acknowledge) acknowledgeCandleSelection();
            return;
        }
        // A model-thread turn runs after earlier candle publication has drained.
        // Its post follows those live callbacks and precedes subsequent ones.
        QMetaObject::invokeMethod(&model_, [weak = weak_from_this(), symbol, tf, selection, acknowledge] {
            auto self = weak.lock();
            if (!self || self->closing_.load()) return;
            const auto bar = self->model_.formingCandle(symbol, tf);
            self->postModelEvent([symbol, tf, selection, bar, acknowledge](Session& session) {
                if (selection != session.candleSelection_ || !session.acceptsCandle(symbol, tf)) return;
                auto& entry = session.candleStates_[symbol + "|" + std::to_string(tf)];
                if (bar) {
                    const auto& last = entry.lastBar;
                    const bool identical = entry.hasLast &&
                        std::tie(last.timestamp_ms, last.open, last.high, last.low, last.close, last.volume,
                                 last.count, last.is_closed) ==
                        std::tie(bar->timestamp_ms, bar->open, bar->high, bar->low, bar->close, bar->volume,
                                 bar->count, bar->is_closed);
                    if (identical) entry.pending = false;
                    if (!identical && (!entry.hasLast || bar->timestamp_ms > last.timestamp_ms ||
                        (bar->timestamp_ms == last.timestamp_ms && !last.is_closed))) {
                        entry.symbol = symbol;
                        entry.timeframeMs = tf;
                        entry.tickSize = session.candleTickFor(symbol);
                        const auto now = wallClockMs();
                        session.publishBarUpdate(entry, *bar, now);
                    }
                }
                if (acknowledge) session.acknowledgeCandleSelection();
            });
        }, Qt::QueuedConnection);
    }

void Session::selectCandle(const nlohmann::json& message) {
        const bool hasSymbol = message.contains("symbol") && message["symbol"].is_string();
        std::string symbol = hasSymbol ? message["symbol"].get<std::string>() : "";
        uppercaseSymbol(symbol);
        if (!hasSymbol || !message.contains("timeframe_ms") || !message["timeframe_ms"].is_number_integer()) {
            send_error("candle_live_select", symbol, "invalid candle selection");
            return;
        }
        const auto tf = message.at("timeframe_ms").get<int64_t>();
        const auto& configured = owner_->serverConfig().chart.timeframesMs;
        if (!message.contains("selection") || !message["selection"].is_number_unsigned() ||
            (tf == 0 ? !symbol.empty() : symbol.empty() || !candleHistoryFromRest(tf) ||
                std::find(configured.begin(), configured.end(), tf) == configured.end())) {
            send_error("candle_live_select", symbol, "invalid candle selection");
            return;
        }
        const auto selection = message["selection"].get<uint64_t>();
        if (symbol == candleSymbol_ && tf == candleTimeframeMs_ && selection == candleSelection_) {
            acknowledgeCandleSelection();
            return;
        }
        candleSymbol_ = symbol;
        candleTimeframeMs_ = tf;
        candleSelection_ = selection;
        for (auto& [key, entry] : candleStates_) {
            if (entry.timeframeMs < 60000) continue;
            entry.pending = false;
            entry.hasLast = false; // force a fresh seed on re-entry; seq stays session-monotonic
        }
        seedCandleSelection(true);
    }

double Session::candleTickFor(const std::string& symbol) const {
        const double overrideTick = owner_->serverConfig().candles.tickSize;
        if (std::isfinite(overrideTick) && overrideTick > 0.0) return overrideTick;
        const auto it = bookTicks_.find(symbol);
        return it == bookTicks_.end() ? 0.0 : it->second;
    }

void Session::refreshCandleTick(const std::string& symbol, double wireTick) {
        const double tick = std::isfinite(wireTick) && wireTick > 0.0 ? wireTick : 0.0;
        auto [it, inserted] = bookTicks_.try_emplace(symbol, tick);
        if (!inserted && it->second == tick) return;
        it->second = tick;
        for (auto& [key, candle] : candleStates_)
            if (candle.symbol == symbol) candle.tickSize = candleTickFor(symbol);
    }

bool Session::should_emit_update(const OHLCVBar &bar, const CandleStreamState &state,
                                   const ServerCandleGateConfig &cfg, const ServerOrderBookConfig &obConfig,
                                   int64_t timeframeMs, int64_t nowMs) {
        if (!state.hasLast) {
            return true;
        }

        const OHLCVBar& last = state.lastBar;
        if (timeframeMs >= 60'000) {
            return bar.timestamp_ms != last.timestamp_ms ||
                (bar.count > 0 && last.count == 0) || bar.high > last.high || bar.low < last.low ||
                (state.tickSize > 0.0 &&
                 std::abs(bar.close - last.close) + state.tickSize * 1e-9 >= state.tickSize);
        }
        if (timeframeMs < 1000 && (bar.timestamp_ms != last.timestamp_ms || (last.volume <= 0 && bar.volume > 0))) {
            return true;
        }
        const bool highChanged = bar.high > last.high;
        const bool lowChanged = bar.low < last.low;

        const double closeDelta = std::abs(bar.close - last.close);
        const double tickSize = (cfg.tickSize > 0.0) ? cfg.tickSize : obConfig.tickSize;
        const double priceThreshold = std::max(tickSize * cfg.tickMultFast,
                                               bar.close * cfg.bpsFast);
        const bool closeMoved = closeDelta >= priceThreshold;

        const double volumeDelta = bar.volume - last.volume;
        const double volumeThreshold = cfg.volumeFast;
        const bool volumeMoved = volumeThreshold > 0.0 && volumeDelta >= volumeThreshold;

        const int64_t maxSilenceMs = cfg.silenceMsFast;
        const bool silence = (nowMs - state.lastSentMs) >= maxSilenceMs;

        return highChanged || lowChanged || closeMoved || volumeMoved || silence;
    }

void Session::publishBarUpdate(CandleStreamState& entry, const OHLCVBar& bar, int64_t nowMs) {
        const auto& sym = entry.symbol;
        const auto timeframeMs = entry.timeframeMs;
        entry.seq++;
        entry.lastBar = bar;
        entry.lastSentMs = nowMs;
        entry.hasLast = true;
        entry.pending = false;
        sLog_Probe("candles.update", "symbol=" << sentinel::logging::logString(sym) << " tfMs=" << timeframeMs << " start=" << bar.timestamp_ms
                                               << " end=" << (bar.timestamp_ms + timeframeMs) << " now=" << nowMs
                                               << " seq=" << entry.seq
                                               << " closed=" << (bar.is_closed ? "true" : "false"));

        do_write(candleFrame("candle_bar_update", sym, timeframeMs, bar,
                             entry.seq, candleSelection_, bar.is_closed).dump());
    }

void Session::armCandleTimer() {
        if (candleTimerArmed_ || closing_.load()) return;
        candleTimerArmed_ = true;
        candleTimer_.expires_after(std::chrono::milliseconds(
            std::clamp<int64_t>(owner_->serverConfig().candles.coalesceMs, 100, 250)));
        candleTimer_.async_wait([weak = weak_from_this()](beast::error_code ec) {
            if (auto self = weak.lock(); self && !ec && !self->closing_.load()) {
                self->candleTimerArmed_ = false;
                const auto nowMs = wallClockMs();
                for (auto& [key, entry] : self->candleStates_) {
                    if (!entry.pending) continue;
                    if (self->acceptsCandle(entry.symbol, entry.timeframeMs))
                        self->publishBarUpdate(entry, entry.pendingBar, nowMs);
                    else
                        entry.pending = false;
                }
            }
        });
    }

void Session::on_bar_updated(const QString& symbol, int64_t timeframeMs, const OHLCVBar& bar) {
        const std::string sym = symbol.toStdString();
        if (!acceptsCandle(sym, timeframeMs)) return;
        const std::string key = sym + "|" + std::to_string(timeframeMs);
        const int64_t nowMs = wallClockMs();
        auto& entry = candleStates_[key];
        if (!entry.hasLast) {
            entry.symbol = sym;
            entry.timeframeMs = timeframeMs;
            entry.tickSize = candleTickFor(sym);
        }
        if (!should_emit_update(bar, entry, owner_->serverConfig().candles, owner_->serverConfig().orderbook,
                                timeframeMs, nowMs)) {
            if (timeframeMs >= 60'000) {
                entry.pendingBar = bar;
                entry.pending = true;
                armCandleTimer();
            }
            return;
        }
        publishBarUpdate(entry, bar, nowMs);
    }

void Session::on_bar_closed(const QString& symbol, int64_t timeframeMs, const OHLCVBar& bar) {
        const std::string sym = symbol.toStdString();
        if (!acceptsCandle(sym, timeframeMs)) return;

        const std::string key = sym + "|" + std::to_string(timeframeMs);
        auto& entry = candleStates_[key];
        entry.seq++;
        entry.lastBar = bar;
        entry.lastSentMs = wallClockMs();
        entry.hasLast = true;
        entry.pending = false;
        entry.symbol = sym;
        entry.timeframeMs = timeframeMs;
        entry.tickSize = candleTickFor(sym);
        sLog_Probe("candles.closed", "symbol=" << sentinel::logging::logString(sym) << " tfMs=" << timeframeMs << " start=" << bar.timestamp_ms
                                               << " end=" << (bar.timestamp_ms + timeframeMs)
                                               << " now=" << entry.lastSentMs << " seq=" << entry.seq);

        do_write(candleFrame("candle_bar_closed", sym, timeframeMs, bar,
                             entry.seq, candleSelection_, true).dump());
    }

void Session::flowHistoryError(const flow_history::Request& q, const std::string& message) {
        do_write(nlohmann::json{{"type", "error"}, {"context", "flow_history_request"},
            {"req", q.req}, {"symbol", q.symbol}, {"message", message}}.dump());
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

void Session::queueFlowHistory(flow_history::Request q, ServerDataModel::FlowHistorySnapshot snapshot) {
        if (closing_.load()) return;
        const bool replay = q.tf == 1000 && snapshot.store &&
            q.from < std::clamp(snapshot.retainedFromMs, q.from, q.to);
        if (replay && owner_->m_flowReplayBusy.exchange(true, std::memory_order_acq_rel)) {
            flowHistoryBusy_ = false;
            flowHistoryError(q, "1s journal replay busy");
            return;
        }
        auto* owner = owner_;
        const bool queued = offload(HistoryPool::Disk,
            [q, snapshot = std::move(snapshot)](std::stop_token stop) {
                return flow_history::build(q, snapshot, stop);
            }, [owner, replay] {
                if (replay) owner->m_flowReplayBusy.store(false, std::memory_order_release);
            }, [](Session& self) { self.flowHistoryBusy_ = false; },
            [q](Session& self, std::optional<std::string> payload, std::string error) {
                if (!payload) self.flowHistoryError(q, error);
                else self.do_write(std::move(*payload), true);
            });
        if (!queued) {
            flowHistoryBusy_ = false;
            flowHistoryError(q, "history worker queue is full");
        }
    }

void Session::handleFlowHistory(const nlohmann::json& j) {
        flow_history::Request q;
        try {
            if (!j.contains("req") || !j["req"].is_number_unsigned())
                throw std::invalid_argument("unsigned req is required");
            q.req = j.at("req").get<uint64_t>();
            q.symbol = j.at("symbol").get<std::string>();
            sentinel::capture::validateSymbol(q.symbol);
            q.tf = int64Field(j, "timeframe_ms");
            const auto end = int64Field(j, "end_time_ms"), limit = int64Field(j, "limit");
            const auto& configured = owner_->serverConfig().chart.timeframesMs;
            if (q.tf != 1000 && q.tf != 60'000 &&
                !(q.tf >= 60'000 && q.tf <= 86'400'000 && q.tf % 60'000 == 0 &&
                  86'400'000 % q.tf == 0 && std::find(configured.begin(), configured.end(), q.tf) != configured.end()))
                throw std::invalid_argument("unsupported timeframe_ms; minimum is 1000 ms");
            if (limit < 1 || limit > protocol::SentinelProtocol::kFlowHistoryMaxBars)
                throw std::invalid_argument(q.tf == 1000 ?
                    "limit must be 1..512; 1s journal replay cap is 3600000 ms (1 h)" : "limit must be 1..512");
            if (end < 0 || end > INT64_MAX - 2 * 86'400'000)
                throw std::invalid_argument("end_time_ms is outside the supported range");
            q.to = end / q.tf * q.tf + q.tf;
            q.from = std::max<int64_t>(0, q.to - limit * q.tf);
        } catch (const std::exception& e) {
            do_write(flow_history::refused(q, e.what()), true);
            return;
        }
        if (flowHistoryBusy_) {
            flowHistoryError(q, "one flow history job is already in flight");
            return;
        }
        flowHistoryBusy_ = true;
        QMetaObject::invokeMethod(&model_, [weak = weak_from_this(), q] {
            const auto self = weak.lock();
            if (!self || self->closing_.load()) return;
            try {
                auto snapshot = self->model_.flowHistorySnapshot(q.symbol, q.tf, q.from, q.to);
                net::post(self->ws_.get_executor(), [weak, q, snapshot = std::move(snapshot)]() mutable {
                    if (const auto session = weak.lock()) session->queueFlowHistory(q, std::move(snapshot));
                });
            } catch (const std::exception& e) {
                net::post(self->ws_.get_executor(), [weak, q, error = std::string(e.what())] {
                    if (const auto session = weak.lock()) {
                        session->flowHistoryBusy_ = false;
                        session->flowHistoryError(q, error);
                    }
                });
            }
        }, Qt::QueuedConnection);
    }

void Session::handleFlowUnsubscribe(const nlohmann::json& j) {
      if (!j.contains("sub") || !j["sub"].is_number_unsigned()) {
          send_error("flow_live_unsubscribe", "", "sub must be an unsigned integer");
          return;
      }
      if (const auto it = flowViews_.find(j["sub"].get<uint64_t>()); it != flowViews_.end()) {
          it->second->active.store(false);
          flowReplays_.erase(it->first);
          flowViews_.erase(it);
      }
  }

void Session::requestNextFlowReplay(FlowReplayState& state) {
      if (state.awaitingFrame || state.sourceDone || !state.view->active.load()) return;
      state.awaitingFrame = true;
      auto view = state.view;
      QMetaObject::invokeMethod(&model_, [model = &model_, view] {
          model->nextFlowReplayFrame(view);
      }, Qt::QueuedConnection);
  }

void Session::pumpFlowReplay(uint64_t id) {
      const auto it = flowReplays_.find(id);
      if (it == flowReplays_.end()) return;
      auto& state = it->second;
      if (!state.view->active.load()) { flowReplays_.erase(it); return; }
      if (!state.pendingFrame.empty() && state.queuedBytes < kFlowReplayThreshold) {
          auto frame = std::move(state.pendingFrame);
          state.pendingFrame.clear();
          state.queuedBytes += frame.size();
          ++state.sent;
          do_write(std::move(frame), false, state.view, FlowWrite::Replay);
      }
      if (!state.pendingFrame.empty() || state.queuedBytes >= kFlowReplayThreshold) return;
      if (!state.sourceDone) { requestNextFlowReplay(state); return; }
      if (state.barrierQueued) return;
      state.barrierQueued = true;
      do_write(nlohmann::json{{"type", "flow_live_ready"}, {"sub", id},
          {"live_from_ms", state.liveFromMs}, {"buckets", state.sent}}.dump(),
          false, state.view);
      for (auto& [start, update] : state.updates)
          do_write(std::move(update.payload), false, state.view);
      state.updates.clear();
  }

void Session::flowReplayFrame(const std::shared_ptr<FlowSubscription>& view,
                       std::string payload, bool done) {
      const auto it = flowReplays_.find(view->sub);
      if (it == flowReplays_.end() || it->second.view != view || !view->active.load()) return;
      auto& state = it->second;
      state.awaitingFrame = false;
      if (done) state.sourceDone = true;
      else state.pendingFrame = std::move(payload);
      pumpFlowReplay(view->sub);
  }

void Session::flowUpdate(const std::shared_ptr<FlowSubscription>& view, FlowLiveUpdate update) {
      if (!view->active.load()) return;
      const auto it = flowReplays_.find(view->sub);
      if (it != flowReplays_.end() && it->second.view == view && !it->second.barrierQueued) {
          auto& updates = it->second.updates;
          const auto old = updates.find(update.bucketStartMs);
          if (old != updates.end()) {
              const auto& prior = old->second;
              if (prior.revision > update.revision ||
                  (prior.revision == update.revision && prior.complete && !update.complete)) return;
          }
          updates[update.bucketStartMs] = std::move(update);
          return;
      }
      do_write(std::move(update.payload), false, view);
  }

void Session::handleFlowSubscribe(const nlohmann::json &j) {
    if (!j.contains("sub") || !j["sub"].is_number_unsigned() ||
        !j.contains("symbol") || !j["symbol"].is_string() ||
        !j.contains("timeframe_ms") || !j["timeframe_ms"].is_number_integer()) {
      send_error("flow_live_subscribe", "",
                 "sub, symbol and integer timeframe_ms are required");
      return;
    }
    const auto id = j["sub"].get<uint64_t>();
    const auto symbol = j["symbol"].get<std::string>();
    const auto tf = j["timeframe_ms"].get<int64_t>();
    std::erase_if(flowViews_, [](const auto& entry) { return !entry.second->active.load(); });
    if (symbol.empty() || symbol.size() > 64 || tf < 1000 || tf > 86'400'000 ||
        (!flowViews_.contains(id) && flowViews_.size() >= 32)) {
      send_error("flow_live_subscribe", symbol,
                 "invalid series or subscription capacity reached");
      return;
    }
    if (const auto old = flowViews_.find(id); old != flowViews_.end()) {
      old->second->active.store(false);
      flowReplays_.erase(id);
    }
    auto view = std::make_shared<FlowSubscription>();
    view->sub = id;
    view->symbol = symbol;
    view->timeframeMs = tf;
    if (const auto avail = flowAvailability_.find("coinbase:" + symbol); avail != flowAvailability_.end())
        std::atomic_store_explicit(&view->sealedHours, avail->second->sealedHours, std::memory_order_release);
    view->publish = [weak = weak_from_this(),
                     token = std::weak_ptr(view)](FlowLiveUpdate update) {
      const auto subscription = token.lock();
      if (!subscription || !subscription->active.load())
        return;
      if (const auto self = weak.lock())
        net::post(self->ws_.get_executor(), [self, subscription, update = std::move(update)]() mutable {
            self->flowUpdate(subscription, std::move(update));
        });
    };
    view->startReplay = [weak = weak_from_this(), token = std::weak_ptr(view)](int64_t floor, uint64_t) {
        if (const auto self = weak.lock())
            net::post(self->ws_.get_executor(), [self, token, floor] {
                const auto view = token.lock();
                if (!view || !view->active.load() || self->flowViews_.find(view->sub) == self->flowViews_.end() ||
                    self->flowViews_.at(view->sub) != view) return;
                auto& replay = self->flowReplays_[view->sub];
                replay = {}; replay.view = view; replay.liveFromMs = floor;
                self->pumpFlowReplay(view->sub);
            });
    };
    view->replayFrame = [weak = weak_from_this(), token = std::weak_ptr(view)](std::string payload, bool done) {
        if (const auto self = weak.lock())
            net::post(self->ws_.get_executor(), [self, token, payload = std::move(payload), done]() mutable {
                if (const auto view = token.lock()) self->flowReplayFrame(view, std::move(payload), done);
            });
    };
    view->publishError = [weak = weak_from_this()](std::string payload) {
        if (const auto self = weak.lock()) self->do_write(std::move(payload));
    };
    flowViews_[id] = view;
    // The I/O executor only admits the request; model-thread timer owns all
    // aggregation and FLB1/JSON encoding. Cancellation also covers queued
    // registration.
    QMetaObject::invokeMethod(
        &model_, [model = &model_, view] { model->subscribeFlow(view); },
        Qt::QueuedConnection);
  }

void Session::handleLiveSubscribe(const nlohmann::json& j) {
        recording::RawTailView view;
        const auto error = protocol::chunkwire::parseLiveSubscribe(j, view);
        auto refuse = [&](heatmap::ChunkError code, const std::string& message) {
            heatmap::ChunkFrame frame;
            frame.kind = heatmap::ChunkKind::Error;
            frame.key.symbol = view.symbol.size() <= protocol::chunkwire::kMaxIdLength ? view.symbol : "";
            frame.error = code; frame.message = message;
            const auto wire = heatmap::encodeChunkEnvelope(view.sub, heatmap::encodeChunk(frame));
            do_write(std::string(wire.begin(), wire.end()), true);
        };
        if (error) { refuse(heatmap::ChunkError::InvalidRequest, *error); return; }
        if (!model_.recordingLive()) { refuse(heatmap::ChunkError::Unavailable, "recording live unavailable"); return; }
        const auto old = rawViews_.find(view.symbol);
        if (old == rawViews_.end() && rawViews_.size() >= protocol::chunkwire::kMaxLiveSymbols) {
            refuse(heatmap::ChunkError::Busy, "live symbol capacity reached"); return;
        }
        if (old != rawViews_.end()) { old->second->active.store(false); rawViews_.erase(old); }
        auto weak = weak_from_this();
        const auto executor = ws_.get_executor();
        // Filled on this executor before any posted delivery can execute. No
        // worker callback locks or owns a Session (same lifetime rule as legacy).
        auto token = std::make_shared<std::weak_ptr<recording::LiveService::RawSubscription>>();
        auto warning = std::make_shared<sentinel::log_throttle::Site>();
        auto subscription = model_.recordingLive()->subscribeRaw(view,
            [weak, executor, token, warning, slot = rawWriteSlot_](const recording::RawTailView& v,
                const std::string& source, const recording::RawTailFrame& frame) {
                if (!frame.bytes) return false;
                if (frame.bytes->size() > recording::kRawLiveByteBudget - 14) {
                    uint32_t suppressed = 0;
                    if (warning->admit(5000, sentinel::log_throttle::nowMs(), suppressed))
                        sLog_Warning("Raw heatmap live frame exceeds byte budget: symbol=" << sentinel::logging::logString(v.symbol)
                            << " source=" << sentinel::logging::logString(source) << " bytes=" << frame.bytes->size()+14
                            << sentinel::log_throttle::Suppressed{suppressed});
                    return false;
                }
                const auto bytes = frame.bytes->size()+14;
                if (!slot->tryAcquire(bytes)) return false;
                try {
                    // SHC1 is shared; SHE1 then the owning queue string still
                    // make two per-subscriber copies (bounded by the budget).
                    auto wire = heatmap::encodeChunkEnvelope(v.sub, *frame.bytes);
                    net::post(executor, [weak, slot, token, bytes, payload = std::string(wire.begin(), wire.end())]() mutable {
                        auto subscription = token->lock();
                        auto self = weak.lock();
                        if (!self || !subscription || !subscription->active.load() || self->closing_.load()) {
                            slot->release(bytes); return;
                        }
                        self->enqueue({.payload = std::move(payload), .binary = true, .rawSubscription = subscription},
                                      WriteCharge::RawSlotHeld);
                    });
                    return true;
                } catch (...) { slot->release(bytes); throw; }
            });
        if (!subscription) { refuse(heatmap::ChunkError::Busy, "raw live service capacity reached or stopped"); return; }
        *token = subscription;
        rawViews_[view.symbol] = std::move(subscription);
        sLog_Data("Raw heatmap subscribe: peer=" << peer_ << " symbol=" << sentinel::logging::logString(view.symbol)
            << " sub=" << view.sub << " sources=" << view.sources.size() << " since=" << view.sinceMs);
    }

bool Session::reserveOrdinary(const PendingWrite& write) {
        const size_t bytes = write.payload.size();
        size_t pending = pendingWriteBytes_.load(std::memory_order_relaxed);
        while (true) {
            if (bytes > kMaxPendingWriteBytes || pending > kMaxPendingWriteBytes - bytes) {
                if (!closePosted_.load(std::memory_order_relaxed)) {
                    sLog_Warning("Closing slow client: peer=" << peer_ << " write backlog exceeded"
                                 << " pendingBytes=" << pending << " payloadBytes=" << bytes
                                 << " limit=" << kMaxPendingWriteBytes);
                }
                requestClose("write backlog exceeded");
                return false;
            }
            if (pendingWriteBytes_.compare_exchange_weak(
                    pending, pending + bytes, std::memory_order_relaxed)) {
                recordPeak(peakWriteBytes_, pending + bytes);
                break;
            }
        }

        return true;
    }

    // Ordinary producers reserve before dispatch, bounding model-thread posts.
    // Other charges are strand-only. Flow store admission owns the start of a
    // precharged chunk: under its mutex this branch may only insert into the list.
void Session::enqueue(PendingWrite write, WriteCharge charge) {
        write.chunk = charge == WriteCharge::ChunkChargeNow || charge == WriteCharge::ChunkAlreadyCharged;
        write.rawLive = charge == WriteCharge::RawSlotHeld;
        if (charge == WriteCharge::ChunkAlreadyCharged) {
            write_queue_.push_back(std::move(write));
            return;
        }
        if (closing_.load(std::memory_order_acquire) || (charge == WriteCharge::Ordinary && write.payload.empty())) {
            if (write.rawLive) releaseWrite(write);
            return;
        }
        if (charge == WriteCharge::Ordinary && !reserveOrdinary(write)) return;
        if (write.chunk) chunkBytes_ += write.payload.size();
        auto insert = [self = shared_from_this(), write = std::move(write)]() mutable {
            if (self->closing_.load(std::memory_order_acquire)) {
                self->releaseWrite(write);
                return;
            }
            const bool idle = self->write_queue_.empty();
            auto position = self->write_queue_.end();
            if (write.rawLive && !idle) {
                // Raw may pass queued traffic, but never the in-flight buffer
                // or an earlier raw sibling.
                position = std::next(self->write_queue_.begin());
                for (auto it = position; it != self->write_queue_.end(); ++it)
                    if (it->rawLive) position = std::next(it);
            }
            self->write_queue_.insert(position, std::move(write));
            if (idle) self->internal_async_write();
        };
        if (charge == WriteCharge::Ordinary) net::dispatch(ws_.get_executor(), std::move(insert));
        else insert();
    }

void Session::do_write(std::string payload, bool binary,
                  std::shared_ptr<FlowSubscription> flow, FlowWrite kind) {
        enqueue({.payload = std::move(payload), .binary = binary, .flowSubscription = std::move(flow),
                 .flowReplay = kind == FlowWrite::Replay}, WriteCharge::Ordinary);
    }

void Session::send_error(const std::string& context, const std::string& symbol, const std::string& message) {
        sLog_Warning("Sending error to client: peer=" << peer_ << " context=" << sentinel::logging::logString(context)
                     << " symbol=" << sentinel::logging::logString(symbol) << " message=" << sentinel::logging::logString(message, 256));
        nlohmann::json err;
        err["type"] = "error";
        err["context"] = context;
        if (!symbol.empty()) {
            err["symbol"] = symbol;
        }
        err["message"] = message;
        do_write(err.dump());
    }

void Session::internal_async_write() {
        // Unsubscribe/replacement cancels queued raw frames; the in-flight
        // Beast buffer remains owned until its completion callback.
        while (!write_queue_.empty()) {
            const auto& front = write_queue_.front();
            const auto raw = front.rawSubscription.lock();
            const bool rawCancelled = front.rawLive && (!raw || !raw->active.load());
            const bool flowCancelled = front.flowSubscription && !front.flowSubscription->active.load();
            if (!rawCancelled && !flowCancelled) break;
            releaseWrite(write_queue_.front());
            write_queue_.pop_front();
        }
        if (write_queue_.empty()) return;
        if (transportForTest_) {
            const auto& front = write_queue_.front();
            transportForTest_(front.payload, front.binary,
                [self = shared_from_this(), bytes = front.payload.size()](beast::error_code ec) {
                    net::post(self->ws_.get_executor(), [self, ec, bytes] {
                        self->on_write_complete(ec, bytes);
                    });
                });
            return;
        }
        ws_.binary(write_queue_.front().binary);
        ws_.async_write(
            net::buffer(write_queue_.front().payload),
            beast::bind_front_handler(
                &Session::on_write_complete,
                shared_from_this()));
    }

void Session::on_write_complete(beast::error_code ec, std::size_t) {
        std::optional<uint64_t> replayId;
        if (!write_queue_.empty()) {
            const auto& front = write_queue_.front();
            if (front.flowReplay && front.flowSubscription) {
                replayId = front.flowSubscription->sub;
                if (auto it = flowReplays_.find(*replayId); it != flowReplays_.end() &&
                    it->second.view == front.flowSubscription)
                    it->second.queuedBytes -= std::min(it->second.queuedBytes, front.payload.size());
            }
            releaseWrite(write_queue_.front());
            write_queue_.pop_front();
        }
        if (ec) {
            // This completion released the in-flight buffer. Every remaining
            // write is a tail reservation, so none may survive a write error.
            for (const auto& write : write_queue_) releaseWrite(write);
            write_queue_.clear();
            return fail(ec, "write");
        }
        // beginClose retains only the in-flight front and clears replay state.
        // After releasing that front, a closed session has nothing to resume.
        if (!write_queue_.empty()) {
            internal_async_write();
        }
        if (replayId) pumpFlowReplay(*replayId);
    }

void Session::fail(beast::error_code ec, char const* what) {
        if (ec != websocket::error::closed && ec != net::error::operation_aborted) {
             sLog_Error("Session error: peer=" << peer_ << " op=" << what
                        << " error=" << ec.message().c_str());
        }
        beginClose(what);
    }
