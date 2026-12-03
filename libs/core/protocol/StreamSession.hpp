#pragma once
// Keep chunk, candle and overlay history work on production workers.
// RecordingPage and LiveBuilder are test-only oracles, never serving paths.

#include "SentinelStreamServer.hpp"
#include "SentinelLogging.hpp"
#include "../servermodel/TradeOverlayPublisher.hpp"
#include "SentinelStreamProtocol.hpp"
#include "FlowHistoryPage.hpp"
#include "RecordingCapability.hpp"
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

namespace beast = boost::beast;         // from <boost/beast.hpp>
namespace http = beast::http;           // from <boost/beast/http.hpp>
namespace websocket = beast::websocket; // from <boost/beast/websocket.hpp>
namespace net = boost::asio;            // from <boost/asio.hpp>
using tcp = boost::asio::ip::tcp;       // from <boost/asio/ip/tcp.hpp>

namespace stream_session_detail {
inline int64_t wallClockMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

inline void uppercaseSymbol(std::string& symbol) {
    std::transform(symbol.begin(), symbol.end(), symbol.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
}

inline int64_t int64Field(const nlohmann::json& message, const char* name) {
    const auto& value = message.at(name);
    if (!value.is_number_integer() ||
        (value.is_number_unsigned() && value.get<uint64_t>() > INT64_MAX))
        throw std::invalid_argument(std::string(name) + " must be an int64");
    return value.get<int64_t>();
}

inline int64_t tradeTimestampMs(const Trade& trade) {
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(trade.timestamp.time_since_epoch()).count());
}

// The candle history handler answers these from the aggregator's RAM history...
inline constexpr bool candleHistoryFromMemory(int64_t tfMs) { return tfMs == 100 || tfMs == 1000; }

// ...and these from REST; every other configured value is refused.
inline constexpr bool candleHistoryFromRest(int64_t tfMs) { return tfMs >= 60'000 && tfMs % 60'000 == 0; }

inline nlohmann::json buildServerConfigPayload(const ServerConfig& cfg, bool recordingAvailable) {
    nlohmann::json payload;
    payload["type"] = "server_config";
    payload["schema_version"] = protocol::SentinelProtocol::kServerConfigSchemaVersion;
    std::vector<int64_t> servedTimeframes;
    for (const auto tf : cfg.chart.timeframesMs) {
        if (candleHistoryFromMemory(tf) || candleHistoryFromRest(tf)) servedTimeframes.push_back(tf);
    }
    payload["trade_overlays"] = {
        {"retention_columns", cfg.tradeOverlays.retentionColumns},
        {"grid_height", cfg.tradeOverlays.gridHeight},
        {"tick_size", cfg.tradeOverlays.tickSize}};
    payload["chart"] = {
        {"timeframes_ms", cfg.chart.timeframesMs},
        {"served_timeframes_ms", servedTimeframes}
    };
    if (cfg.chart.defaultTimeframeMs > 0) {
        payload["chart"]["default_timeframe_ms"] = cfg.chart.defaultTimeframeMs;
    }
    payload["orderbook"] = {
        {"tick_size", cfg.orderbook.tickSize},
        {"band_pct", cfg.orderbook.bandPct}
    };
    payload["candles"] = {
        {"update_bps_fast", cfg.candles.bpsFast},
        {"update_tick_mult_fast", cfg.candles.tickMultFast},
        {"update_silence_ms_fast", cfg.candles.silenceMsFast},
        {"update_volume_fast", cfg.candles.volumeFast},
        {"update_tick_size", cfg.candles.tickSize},
        {"update_coalesce_ms", cfg.candles.coalesceMs}
    };
    payload["default_symbols"] = cfg.defaultSymbols;
    payload["recording"] = protocol::recordingwire::capability(cfg, recordingAvailable);
    return payload;
}

} // namespace stream_session_detail

using stream_session_detail::int64Field;
using stream_session_detail::tradeTimestampMs;
using stream_session_detail::buildServerConfigPayload;

class Session : public std::enable_shared_from_this<Session> {
    friend struct RecordingServerStopTest;
    friend struct HeatmapChunkWireTest;
    friend struct StreamMessageTableTest;
    friend struct FlowChunkWireTest;
    friend struct ServerFeedAdmissionTest;
    friend struct FlowLiveWireTestAccess;
    websocket::stream<beast::ssl_stream<beast::tcp_stream>> ws_;
    beast::flat_buffer buffer_;
    ServerDataModel& model_;
    SentinelStreamServer* owner_ = nullptr;
    std::string peer_;  // "ip:port" of the client, for log lines only
    std::unordered_set<std::string> subscriptions_;
    // binary: sent as a WebSocket binary frame. chunk: counted against the
    // per-session chunk byte budget instead of the slow-client write limit.
    struct PendingWrite {
        std::string payload;
        bool binary = false, chunk = false, rawLive = false;
        std::weak_ptr<recording::LiveService::RawSubscription> rawSubscription;
        std::shared_ptr<FlowSubscription> flowSubscription;
        bool flowReplay = false;
    };
    std::list<PendingWrite> write_queue_; // insertion preserves the in-flight Beast buffer
    std::shared_ptr<recording::LiveWriteBudget> rawWriteSlot_ = std::make_shared<recording::LiveWriteBudget>();
    std::map<std::string, std::shared_ptr<recording::LiveService::RawSubscription>> rawViews_;
    std::map<uint64_t, std::shared_ptr<FlowSubscription>> flowViews_;
    struct FlowReplayState {
        std::shared_ptr<FlowSubscription> view;
        int64_t liveFromMs = 0;
        size_t queuedBytes = 0, sent = 0;
        bool awaitingFrame = false, sourceDone = false, barrierQueued = false;
        std::string pendingFrame;
        std::map<int64_t, FlowLiveUpdate> updates;
    };
    std::map<uint64_t, FlowReplayState> flowReplays_;
    static constexpr size_t kFlowReplayThreshold = 1024U * 1024U;
    bool flowHistoryBusy_ = false;
    std::stop_source flowReplayStop_;
    // Empty in production. A test transport owns completion timing, just like
    // the socket; payload storage remains in the queue until it completes.
    std::function<void(const std::string&, bool, std::function<void(beast::error_code)>)> transportForTest_;
    std::atomic_size_t pendingWriteBytes_{0};
    std::atomic_size_t pendingModelEvents_{0};
    std::atomic_bool closing_{false};
    std::atomic_bool closePosted_{false};

    QMetaObject::Connection tradeConn_;
    QMetaObject::Connection bookConn_;
    QMetaObject::Connection bookSnapshotConn_;
    QMetaObject::Connection barUpdatedConn_;
    QMetaObject::Connection barClosedConn_;
    QMetaObject::Connection liveRollupsConn_;

    struct CandleStreamState {
        int64_t seq = 0;
        OHLCVBar lastBar;
        int64_t lastSentMs = 0;
        bool hasLast = false;
        OHLCVBar pendingBar;
        bool pending = false;
        std::string symbol;
        int64_t timeframeMs = 0;
        double tickSize = 0.0;
    };
    std::unordered_map<std::string, CandleStreamState> candleStates_;
    std::string candleSymbol_;
    int64_t candleTimeframeMs_ = 0;
    uint64_t candleSelection_ = 0;
    std::unordered_map<std::string, double> bookTicks_;
    net::steady_timer candleTimer_{ws_.get_executor()};
    bool candleTimerArmed_ = false;
    uint64_t m_tradingBroadcasterId = 0;
    bool m_tradingBroadcasterRegistered = false;

    std::atomic<size_t> peakModelEvents_{0}, peakWriteBytes_{0};
    static void recordPeak(std::atomic<size_t> &peak, size_t value);
    static constexpr size_t kMaxPendingWriteBytes = 16U * 1024U * 1024U;
    static constexpr size_t kMaxPendingModelEvents = 2048U;
    // Heatmap chunk budget (executor-only counters). A job is admitted only while
    // fewer than kMaxChunkJobs are building and queued chunk replies hold less than
    // kMaxChunkBytes; anything else gets an explicit Busy error frame. One reply
    // (at most 16 MiB) can overshoot the byte budget per admitted job. Half of the
    // server-wide history pool (8), so one session cannot starve candle/TPO history.
    static constexpr size_t kMaxChunkJobs = 4U;
    static constexpr size_t kMaxChunkBytes = 32U * 1024U * 1024U;
    size_t chunkJobs_ = 0;
    size_t chunkBytes_ = 0;
    // Availability push: last message sent and the watermark fingerprint it
    // was built from, per subscribed symbol. Executor-only.
    struct AvailabilityState { std::vector<int64_t> fingerprint; std::string sent; bool busy = false; };
    std::unordered_map<std::string, AvailabilityState> availability_;
    struct FlowAvailabilityState {
        std::pair<uint64_t, int64_t> fingerprint{};
        std::string sent;
        std::shared_ptr<const std::set<int64_t>> sealedHours;
        bool busy = false, refresh = true;
        std::chrono::steady_clock::time_point lastSent{};
    };
    std::map<std::string, std::shared_ptr<FlowAvailabilityState>> flowAvailability_;
    struct FlowChunkBatch {
        struct Item {
            protocol::chunks::Key key;
            recording::FlowChunkService::Reply reply;
            std::string payload;
            std::optional<uint64_t> have;
            bool ready = false, charged = false, retried = false;
        };
        uint64_t req = 0;
        std::vector<Item> items;
        size_t next = 0;
    };

    void releaseWrite(const PendingWrite& write);

    void releasePendingWriteBytes(size_t bytes);

    void disconnectModelSignals();

    void requestClose(const char* reason);

    template <typename Callback>
    void postModelEvent(Callback&& callback) {
        if (closing_.load(std::memory_order_acquire)) {
            return;
        }

        const size_t queued = pendingModelEvents_.fetch_add(1, std::memory_order_relaxed);
        if (queued >= kMaxPendingModelEvents) {
            pendingModelEvents_.fetch_sub(1, std::memory_order_relaxed);
            if (!closePosted_.load(std::memory_order_relaxed)) {
                sLog_Warning("Closing slow client: peer=" << peer_ << " model event backlog exceeded"
                             << " queued=" << queued << " limit=" << kMaxPendingModelEvents);
            }
            requestClose("model event backlog exceeded");
            return;
        }

        recordPeak(peakModelEvents_, queued + 1);
        auto weak = weak_from_this();
        net::post(ws_.get_executor(),
                  [weak, callback = std::forward<Callback>(callback)]() mutable {
                      if (auto self = weak.lock()) {
                          self->pendingModelEvents_.fetch_sub(1, std::memory_order_relaxed);
                          if (!self->closing_.load(std::memory_order_acquire)) {
                              callback(*self);
                          }
                      }
                  });
    }

    // Release owns worker-side resources even after disconnect. Settle owns
    // strand bookkeeping even after close or failure; only deliver may publish.
    // On refusal the caller settles its own admission before sending Busy.
    // Jobs cancelled before worker entry skip work and delivery, but still release
    // on the worker and settle on the strand. Shutdown skips cancelled queued builds.
    using HistoryPool = SentinelStreamServer::HistoryPool;
    template <typename Work, typename Release, typename Settle, typename Deliver>
    bool offload(HistoryPool pool, Work work, Release release, Settle settle, Deliver deliver) {
        using Result = std::invoke_result_t<Work, std::stop_token>;
        const auto closeToken = flowReplayStop_.get_token();
        const auto serverToken = owner_->m_flowReplayStop.get_token();
        const bool queued = owner_->submitHistoryTask(pool,
            [weak = weak_from_this(), executor = ws_.get_executor(), closeToken, serverToken,
             work = std::move(work), release, settle = std::move(settle),
             deliver = std::move(deliver)]() mutable {
                std::stop_source combined;
                std::stop_callback onClose(closeToken, [&] { combined.request_stop(); });
                std::stop_callback onServer(serverToken, [&] { combined.request_stop(); });
                std::optional<Result> result;
                std::string error;
                const bool cancelled = combined.stop_requested();
                if (!cancelled) {
                    try { result.emplace(work(combined.get_token())); }
                    catch (const std::exception& e) { error = e.what(); }
                    catch (...) { error = "unknown history worker exception"; }
                }
                release();
                net::post(executor, [weak, cancelled, result = std::move(result), error = std::move(error),
                                     settle = std::move(settle), deliver = std::move(deliver)]() mutable {
                    if (const auto self = weak.lock()) {
                        settle(*self);
                        if (!cancelled && !self->closing_.load(std::memory_order_acquire))
                            deliver(*self, std::move(result), std::move(error));
                    }
                });
            });
        if (!queued) release();
        return queued;
    }

    void beginClose(const char* reason);

    struct OverlayState {
        trade_overlay::Request request;
        uint64_t generation = 0;
        std::string lastLiveError;
        std::shared_ptr<std::atomic_bool> cancelled = std::make_shared<std::atomic_bool>(false);
    };
    std::map<std::string, OverlayState> overlays_;
    std::deque<trade_overlay::Request> overlayHistory_;
    // Cancel flags of queued/running TPO history requests, by request_id. Bounded
    // by the history queue (8) plus the running job; erased on completion/cancel.
    std::map<std::string, std::shared_ptr<std::atomic_bool>> tpoRequestCancel_;
    net::steady_timer overlayTimer_{ws_.get_executor()};
    net::steady_timer availabilityTimer_{ws_.get_executor()};
    bool overlayBusy_ = false;
    size_t overlayCursor_ = 0;
    uint64_t nextOverlayGeneration_ = 1;
    bool overlayHistoryTurn_ = true;

    OverlayState& overlayState(const std::string& symbol);
    trade_overlay::StopRequested overlayStopRequested(const std::string& symbol,
                                                      std::shared_ptr<std::atomic_bool> request = {});
    std::shared_ptr<std::atomic_bool> tpoRequestFlag(const std::string& requestId) const;
    void cancelOverlayHistory(const nlohmann::json& j);
    void armOverlayTimer();
    void send_overlay_error(const std::string& symbol, const std::string& requestId, const std::string& message);
    void send_overlay_publish_error(const trade_overlay::Request& q, const std::string& message);
    void requestOverlayHistory(const nlohmann::json& j);
    void pumpOverlays();

    std::shared_ptr<recording::ChunkService> chunkService() const;
    static std::string chunkEnvelope(uint64_t req, const std::vector<uint8_t>& body);
    void sendChunkError(uint64_t req, const heatmap::ChunkKey& key, heatmap::ChunkError code,
                        const std::string& message);
    void handleHeatmapChunkRequest(const nlohmann::json& j);
    void onChunkReply(std::string payload);
    bool queueFlowChunkItem(const std::shared_ptr<recording::FlowChunkService>& service,
                            const std::shared_ptr<FlowChunkBatch>& batch, size_t n,
                            std::function<void(const protocol::chunks::Key&)> after = {});
    void drainFlowChunks(const std::shared_ptr<FlowChunkBatch>& batch,
                         const std::shared_ptr<recording::FlowChunkService>& service);
    void handleFlowChunkRequest(const nlohmann::json& j);
    void pushFlowAvailability(const std::string& id);
    void handleFlowAvailabilitySubscribe(const nlohmann::json& j);
    void pushAvailability(const std::string& symbol);
    void onAvailability(const std::string& symbol, std::vector<int64_t> fingerprint, std::string payload);
    void armAvailabilityTimer();

    void dropSymbol(const std::string& symbol);

    void handleSubscribe(const nlohmann::json& j);

    void handleHeatmapLiveUnsubscribe(const nlohmann::json& j);

    void handleCandleHistoryRequest(const nlohmann::json& j);

    void handleTradeCommand(const std::string& msg);

    void handleAlgoCommand(const nlohmann::json& j);

    void handleUnsubscribe(const nlohmann::json& j);

public:
    explicit Session(tcp::socket&& socket, ssl::context& ctx,
                     ServerDataModel& model, SentinelStreamServer* owner);

    ~Session();

    void run();

    void stop();

    void on_run();

    void on_ssl_handshake(beast::error_code ec);

    void on_accept(beast::error_code ec);

    void do_read();

    void on_read(beast::error_code ec, std::size_t bytes_transferred);

    void handle_message(const std::string& msg);

    void on_trade(const Trade& trade);

    void on_book_snapshot(const QString& productId, const std::vector<OrderBookLevel>& bids,
                          const std::vector<OrderBookLevel>& asks, double tickSize,
                          const QString& status, uint64_t bookVersion);

    void on_book_update(const QString& productId, const std::vector<BookDelta>& deltas,
                        double minPrice, double tickSize, uint64_t bookVersion);

    bool acceptsCandle(const std::string& symbol, int64_t timeframeMs) const;

    void acknowledgeCandleSelection();

    void seedCandleSelection(bool acknowledge);

    void selectCandle(const nlohmann::json& message);

    double candleTickFor(const std::string& symbol) const;

    void refreshCandleTick(const std::string& symbol, double wireTick);

    static bool should_emit_update(const OHLCVBar &bar, const CandleStreamState &state,
                                   const ServerCandleGateConfig &cfg, const ServerOrderBookConfig &obConfig,
                                   int64_t timeframeMs, int64_t nowMs);

    void publishBarUpdate(CandleStreamState& entry, const OHLCVBar& bar, int64_t nowMs);

    void armCandleTimer();

    void on_bar_updated(const QString& symbol, int64_t timeframeMs, const OHLCVBar& bar);

    void on_bar_closed(const QString& symbol, int64_t timeframeMs, const OHLCVBar& bar);

    void flowHistoryError(const flow_history::Request& q, const std::string& message);
    void onTradeHistoryReply(std::string payload);
    void handleTradeHistory(const nlohmann::json& j);
    void queueFlowHistory(flow_history::Request q, ServerDataModel::FlowHistorySnapshot snapshot);
    void handleFlowHistory(const nlohmann::json& j);

  void handleFlowUnsubscribe(const nlohmann::json& j);

  void requestNextFlowReplay(FlowReplayState& state);

  void pumpFlowReplay(uint64_t id);

  void flowReplayFrame(const std::shared_ptr<FlowSubscription>& view,
                       std::string payload, bool done);

  void flowUpdate(const std::shared_ptr<FlowSubscription>& view, FlowLiveUpdate update);

  void handleFlowSubscribe(const nlohmann::json &j);

    void handleLiveSubscribe(const nlohmann::json& j);

    enum class WriteCharge { Ordinary, ChunkChargeNow, ChunkAlreadyCharged, RawSlotHeld };

    bool reserveOrdinary(const PendingWrite& write);

    void enqueue(PendingWrite write, WriteCharge charge);

    enum class FlowWrite { Live, Replay };

    void do_write(std::string payload, bool binary = false,
                  std::shared_ptr<FlowSubscription> flow = {}, FlowWrite kind = FlowWrite::Live);

    void send_error(const std::string& context, const std::string& symbol, const std::string& message);

    void internal_async_write();

    void on_write_complete(beast::error_code ec, std::size_t);

    void fail(beast::error_code ec, char const* what);
};
