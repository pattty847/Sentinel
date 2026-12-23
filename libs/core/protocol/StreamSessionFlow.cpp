#include "StreamSession.hpp"
#include "../util/ErrorText.hpp"
#include "SentinelLogging.hpp"
#include "LogString.hpp"
#include "FlowHistoryPage.hpp"
#include "FlowChunkWire.hpp"
#include "capture/RawCapture.hpp"
#include <algorithm>
#include <chrono>
#include <stdexcept>

using namespace stream_session_detail;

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
        [service, batch, n, key](Session& self, std::optional<Result> result, HistoryError error) {
            if (!result) {
                sLog_Warning("Flow chunk request failed instrument=" << sentinel::logging::logString(key.instrument) << " start=" << key.startMs << " error=" << sentinel::logging::logString(error.raw, 256));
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
        [service, id, state](Session& self, std::optional<Result> result, HistoryError error) {
            if (!result) {
                sLog_Warning("Flow chunk availability failed instrument=" << sentinel::logging::logString(id) << " error=" << sentinel::logging::logString(error.raw, 256));
                return;
            }
            auto& [snapshot, payload] = *result;
            const auto it = self.flowAvailability_.find(id);
            if (it == self.flowAvailability_.end() || it->second != state) return;
            if (!snapshot || payload.empty()) return;
            const auto fingerprint = snapshot->fingerprint();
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

void Session::flowHistoryError(const flow_history::Request& q, const std::string& message) {
    do_write(nlohmann::json{{"type", "error"}, {"context", "flow_history_request"},
        {"req", q.req}, {"symbol", q.symbol}, {"message", message}}.dump());
}

void Session::queueFlowHistory(flow_history::Request q, ServerDataModel::FlowHistorySnapshot snapshot) {
    if (closing_.load()) return;
    // A refused chunk root leaves no producer for the admission index.
    // Retrying or serving retained seconds here cannot establish coverage.
    if (q.tf == 1000 && snapshot.store && snapshot.store->options().submitTradeGaps && !owner_->m_flowChunks) {
        flowHistoryBusy_ = false;
        do_write(flow_history::refused(q, "invalid flow chunk configuration for 1s history"), true);
        return;
    }
    const bool replay = q.tf == 1000 && snapshot.store &&
        q.from < std::clamp(snapshot.retainedFromMs, q.from, q.to);
    if (replay && owner_->m_flowReplayBusy.exchange(true, std::memory_order_acq_rel)) {
        flowHistoryBusy_ = false;
        flowHistoryError(q, "1s journal replay busy");
        return;
    }
    auto* owner = owner_;
    auto* secondStore = q.tf == 1000 ? snapshot.store : nullptr;
    const auto revision = snapshot.data.secondRevision;
    const bool queued = offload(HistoryPool::Disk,
        [q, snapshot = std::move(snapshot)](std::stop_token stop) {
            return flow_history::build(q, snapshot, stop);
        }, [owner, replay] {
            if (replay) owner->m_flowReplayBusy.store(false, std::memory_order_release);
        }, [](Session& self) { self.flowHistoryBusy_ = false; },
        [q, secondStore, revision](Session& self, std::optional<std::string> payload, HistoryError error) {
            if (!payload) return self.flowHistoryError(q, error.wire);
            if (!secondStore) return self.do_write(std::move(*payload), true);
            if (self.beforeSecondWriteForTest_) self.beforeSecondWriteForTest_();
            PendingWrite write{.payload = std::move(*payload), .binary = true};
            if (!self.reserveOrdinary(write)) return;
            const bool idle = self.write_queue_.empty();
            if (!secondStore->ifSecondCurrent(q.symbol, revision, [&] {
                    self.write_queue_.push_back(std::move(write));
                })) {
                self.releaseWrite(write);
                return self.flowHistoryError(q, "1s history changed before send; retry");
            }
            if (idle) self.internal_async_write();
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
        if (beforeFlowHistoryParseForTest_) beforeFlowHistoryParseForTest_();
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
        do_write(flow_history::refused(q, sentinel::util::wireErrorText(e)), true);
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
            if (self->beforeFlowHistorySnapshotForTest_) self->beforeFlowHistorySnapshotForTest_();
            auto snapshot = self->model_.flowHistorySnapshot(q.symbol, q.tf, q.from, q.to);
            net::post(self->ws_.get_executor(), [weak, q, snapshot = std::move(snapshot)]() mutable {
                if (const auto session = weak.lock()) session->queueFlowHistory(q, std::move(snapshot));
            });
        } catch (const std::exception& e) {
            net::post(self->ws_.get_executor(), [weak, q, error = sentinel::util::wireErrorText(e)] {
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
  const auto avail = flowAvailability_.find("coinbase:" + symbol);
  if (tf != 1000 && (avail == flowAvailability_.end() || !avail->second->sealedHours)) {
    do_write(nlohmann::json{{"type", "error"}, {"context", "flow_live_subscribe"},
        {"sub", id}, {"symbol", symbol}, {"message", "flow availability not ready"}}.dump());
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
  if (avail != flowAvailability_.end())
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
  view->secondRevisionChanged = [weak = weak_from_this(), token = std::weak_ptr(view)](uint64_t revision) {
      auto sub = token.lock();
      if (!sub || !sub->active.load()) return;
      if (const auto self = weak.lock())
          self->do_write(nlohmann::json{{"type", "flow_second_revision"}, {"sub", sub->sub},
              {"symbol", sub->symbol}, {"timeframe_ms", 1000}, {"second_revision", revision}}.dump(), false, sub);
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
