#include "StreamSession.hpp"
#include "SentinelLogging.hpp"
#include "LogString.hpp"
#include "ChunkWire.hpp"
#include <algorithm>
#include <chrono>

using namespace stream_session_detail;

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

