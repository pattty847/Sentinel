// Session candle state and its single coalescing timer stay on the WebSocket executor;
// model callbacks enter through postModelEvent, so timer turns need no cross-thread lock.
// A candle's close tick is cached from its symbol's live-book wire tick and
// refreshed on book messages; trade callbacks never query the book.
// Only the explicitly selected (symbol, timeframe) emits 1m+ candles. Selection
// seeds on the model thread, FIFO with live callbacks; identical seeds are omitted.
// History never changes selection. Sub-minute streams retain their original gates.
// Selection symbols use subscription casing; malformed fields receive an error.
#include "StreamSession.hpp"
#include "SentinelLogging.hpp"
#include "LogString.hpp"
#include "../marketdata/rest/CoinbaseRestClient.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <stdexcept>

using namespace stream_session_detail;

namespace {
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

