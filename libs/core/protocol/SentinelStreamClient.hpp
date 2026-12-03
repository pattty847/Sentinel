// Live minute candles carry an explicit selection generation. Filter on the
// network thread before signal publication; consumers still check queued tags.
#pragma once
#include <QObject>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/steady_timer.hpp>
#include <memory>
#include <thread>
#include <atomic>
#include <chrono>
#include <optional>
#include <deque>
#include <nlohmann/json.hpp>
#include <QByteArray>
#include <QVector>
#include "SentinelStreamProtocol.hpp"
#include "ChunkWire.hpp"
#include "ChunkReply.hpp"
#include <boost/asio/thread_pool.hpp>
#include <map>
#include <mutex>
#include <tuple>
#include <functional>
#include <unordered_map>
#include "../flow/FlowBar.hpp"
#include "TpoSlice.hpp"
#include "VolumeProfileSlice.hpp"
#include "../marketdata/model/TradeData.h"
#include "TradeHistoryWire.hpp"
#include "../config/ConfigTypes.hpp"
#include "../trading/TradingTypes.hpp"
#include "../trading/TradingSnapshot.hpp"
#include "../trading/IAlgo.hpp"
#include "../trading/AlgoEngine.hpp"
#include "SentinelLogging.hpp"

namespace net = boost::asio;
namespace ssl = net::ssl;
using tcp = net::ip::tcp;

class SentinelStreamClient : public QObject {
    friend struct FlowWireClientTest;
    friend struct FlowChunkClientTest;
    friend struct FlowDataSourceTest;
    friend struct TradeOverlayWireTest;
    friend struct CandleDataSourceTest;
    friend struct SentinelStreamClientWriteTest;
    friend struct HeatmapChunkWireTest;
    friend struct TradeHistoryWireClientTest;
    friend struct ServerFeedAdmissionTest;
    Q_OBJECT
public:
    struct CandleBar {
        int64_t timeStartMs = 0;
        int64_t timeEndMs = 0;
        double open = 0.0;
        double high = 0.0;
        double low = 0.0;
        double close = 0.0;
        double volume = 0.0;
        bool isClosed = false;
    };

    enum class FlowSource { Live, Store };
    enum class FlowStatus { Complete, Partial, Building, Unrecorded, Refused, Live }; // Live is client coverage only.
    struct FlowRecord {
        sentinel::flow::FlowBar bar;
        uint32_t revision = 0;
        bool complete = false;
        FlowSource source = FlowSource::Live;
    };
    struct FlowRange {
        int64_t fromMs = 0, toMs = 0;
        FlowStatus status = FlowStatus::Building;
        int64_t priceScale = 0, rowTickUnits = 0;
    };
    struct FlowBatch {
        quint64 id = 0; // subscription id
        QString symbol;
        int64_t timeframeMs = 0;
        // Temporary FHE1 fallback is restricted to exactly one-second bars.
        bool secondHistory = false;
        FlowStatus status = FlowStatus::Complete;
        int64_t oldestMs = 0;
        QString error;
        bool replayReady = false;
        int64_t liveFromMs = 0;
        std::vector<FlowRange> ranges;
        std::vector<FlowRecord> bars;
        // Measurement only: wire frame size and decode time, set only while the flow.timing probe is on.
        size_t wireBytes = 0;
        double decodeMs = 0;
    };
    using FlowBatchPtr = std::shared_ptr<const FlowBatch>;
    using TradeHistoryPtr = std::shared_ptr<const protocol::tradewire::Page>;

    // Decoded chunk replies are immutable and shared, never copied per receiver.
    using HeatmapChunkPtr = std::shared_ptr<const heatmap::ChunkFrame>;
    struct HeatmapChunkError {
        quint64 requestId = 0;     // 0 when a malformed frame carried no readable id
        heatmap::ChunkKey key;     // as echoed by the server; empty for local errors
        // Server: invalid_request | unavailable | busy | build_failed.
        // Local:  malformed (hostile/corrupt frame) | superseded (an older open
        // revision arrived after a newer one) | client_overloaded (decode backlog).
        QString code, message;
    };
    // Bounded binary decode backlog; frames beyond it are refused, not queued.
    static constexpr size_t kMaxDecodeBacklogBytes = 64U * 1024U * 1024U;
    static constexpr size_t kMaxDecodeBacklogFrames = 256;

    // caFile is the PEM CA that verifies the server certificate chain. Empty or
    // unloadable: connectToServer() emits errorOccurred, disconnected, then
    // terminalFailure, and never opens a socket (no unverified fallback).
    explicit SentinelStreamClient(const std::string& host, const std::string& port,
                                  const std::string& caFile = "", QObject* parent = nullptr);
    ~SentinelStreamClient();

    void connectToServer();
    void disconnectFromServer();
    
    void subscribe(const std::string& symbol);
    void unsubscribe(const std::string& symbol);
    quint64 bookDeliveryGeneration(const std::string& symbol) const;
    // One heatmap_chunk_request. Each start yields exactly one heatmapChunkReceived
    // (Chunk or NotModified) or heatmapChunkFailed carrying the returned id.
    // haveHash is empty or parallel to starts (0 = not held). No client-side
    // budget here: the S5 controller paces requests; the server refuses with busy.
    quint64 requestHeatmapChunks(const std::string& symbol, const std::string& source, int64_t levelMs,
                                 const std::vector<int64_t>& starts, const std::vector<uint64_t>& haveHash = {});
    quint64 subscribeHeatmapLive(const std::string& symbol, const std::vector<std::string>& sources, int64_t sinceMs);
    void unsubscribeHeatmapLive(const std::string& symbol);
    // Thread-safe: ids + bookkeeping are synchronized, writes are strand-owned.
    quint64 requestChunks(const protocol::chunks::Key& key, const std::vector<int64_t>& starts,
                          const std::vector<std::optional<uint64_t>>& haveHash = {});
    void forgetChunks(quint64 request);
    void subscribeChunkAvailability(const std::vector<std::string>& instruments);
    bool isConnected() const { return m_isConnected.load(); }
    uint64_t chunkRejectedCount() const { return m_chunkRejected.load(); }
    void requestTradeHistory(quint64 req, const std::string& symbol, int64_t startMs, int64_t endMs);
    void requestFlowSeconds(quint64 req, const std::string& symbol, int64_t endMs, int limit);
    quint64 subscribeFlowLive(const std::string& symbol, int64_t timeframeMs);
    void unsubscribeFlowLive(quint64 sub);
    // requestId (required, 1..64 chars) is echoed on the reply chunk and on errors.
    // Only the most recently requested id is accepted: a chunk with any other id
    // (or none) is dropped before a single slice is emitted.
    void requestTpoHistory(const std::string& symbol,
                           int64_t timeframeMs,
                           int sessionType,
                           int64_t endTimeMs,
                           int count,
                           const std::string& requestId);
    // Stops an abandoned or superseded page on the server; its reply, if any, is dropped.
    void cancelTpoHistory(const std::string& symbol, const std::string& requestId);
    void requestCandleHistory(const std::string &symbol, int64_t timeframeMs, int64_t endTimeMs, int limit);
    // Replaces the one live 1m+ selection; tf < 1m disables it. Reissue after
    // reconnect, independently of history paging and symbol subscriptions.
    void selectLiveCandle(const std::string& symbol, int64_t timeframeMs);
    // Local delivery tag, captured on the network thread before queuing a bar.
    void setCandleDeliveryGeneration(quint64 generation) {
        std::lock_guard lock(m_candleSelectionMutex);
        m_candleDeliveryGeneration.store(generation, std::memory_order_release);
    }
    void sendTradeCommand(const trading::TradeCommand& command);
    // commandId is echoed by the trading_snapshot the server broadcasts after it processed the command.
    void sendAlgoCommand(const std::string& algoId, const std::string& action, const std::string& symbol,
                         const trading::AlgoParams& params, const std::string& commandId);

signals:
    // Repeated lifecycle notifications: connected fires on each successful handshake;
    // disconnected also fires for failed attempts that never connected. Consumers
    // must be idempotent and restore their session through the connected path.
    void connected();
    void disconnected();
    // Emitted after disconnected when no automatic retry will occur.
    void terminalFailure(const QString& reason);
    // Transport failures report once per outage; protocol errors remain independently reported.
    void errorOccurred(const QString& error);
    void subscriptionRefused(const QString& symbol, int maxConnections, const QString& message);
    void subscriptionAcknowledged(const QString& symbol);
    void serverConfigReceived(const ServerConfig& config);
    
    void tradeReceived(const Trade& trade);
    // This signal is strictly for internal use by DataSource which converts prices -> indices
    void l2UpdateReceived(const QString& productId, const std::vector<BookLevelUpdate>& updates,
                          double tickSize, quint64 deliveryGeneration, uint64_t bookVersion = 0);
    
    void liveOrderBookUpdated(const QString& productId, const std::vector<BookDelta>& deltas);
    void snapshotReceived(const QString& productId, const std::vector<OrderBookLevel>& bids,
                          const std::vector<OrderBookLevel>& asks, double tickSize,
                          quint64 deliveryGeneration, const QString& status = {},
                          uint64_t bookVersion = 0);
    // Other signals as needed for aggregated slices
    void flowBarsReceived(SentinelStreamClient::FlowBatchPtr batch);
    void flowSecondsFailed(quint64 req, const QString& message);
    void flowLiveFailed(quint64 sub, const QString& message);
    void tradeHistoryReceived(SentinelStreamClient::TradeHistoryPtr page);
    void tradeHistoryFailed(quint64 req, const QString& message);
    void flowLiveDropped(quint64 sub, const QString& symbol, int64_t timeframeMs, int64_t bucketStartMs);
    void tpoSliceReceived(const TpoSlice& slice);
    // After the in-flight tpo_history_chunk's slices were emitted (requestId always set).
    void tpoHistoryChunkReceived(const QString& symbol, const QString& requestId, qint64 timeframeMs,
                                 int sessionType, qint64 lastEndMs, int columns);
    // A trade_overlay error that carries a TPO history request_id.
    void tpoHistoryFailed(const QString& symbol, const QString& requestId, const QString& message);
    void volumeProfileSliceReceived(const VolumeProfileSlice& slice);
    // Emitted from decode/admission threads; connect with a queued connection.
    // chunk->kind is Chunk or NotModified.
    void heatmapChunkReceived(quint64 requestId, SentinelStreamClient::HeatmapChunkPtr chunk);
    void heatmapLiveReceived(quint64 subscriptionId, SentinelStreamClient::HeatmapChunkPtr frame);
    void heatmapChunkFailed(const SentinelStreamClient::HeatmapChunkError& error);
    // Sent on subscribe and whenever it changes. Refused on a wire-version mismatch.
    void heatmapAvailabilityReceived(const protocol::chunkwire::Availability& availability);
    void chunkAvailabilityReceived(protocol::chunks::Availability availability);
    void chunkReceived(quint64 requestId, protocol::chunks::ReplyPtr reply);
    void chunkFailed(protocol::chunks::Failure failure);
    void candleHistoryReceived(const QString &symbol, int64_t timeframeMs, int64_t startTimeMs, int64_t endTimeMs,
                               const QVector<CandleBar> &candles);
    void candleHistoryFailed(const QString& symbol);
    // The server answered a 100 ms / 1 s request before its startup candle
    // rebuild ended; the window echoes the request.
    void candleHistoryWarming(const QString& symbol, int64_t timeframeMs, int64_t startTimeMs, int64_t endTimeMs);
    void candleBarUpdateReceived(const QString &symbol, int64_t timeframeMs, int64_t bucketStartMs, int64_t seq,
                                 const CandleBar &candle, quint64 deliveryGeneration);
    void candleBarClosedReceived(const QString &symbol, int64_t timeframeMs, int64_t bucketStartMs, int64_t seq,
                                 const CandleBar &candle, quint64 deliveryGeneration);
    void orderUpdated(const trading::OrderUpdate& update);
    void positionUpdated(const trading::PositionUpdate& update);
    void riskOrderUpdated(const trading::RiskOrderUpdate& update);
    void algoOrderEventReceived(const trading::AlgoOrderEvent& event);
    void pnlSnapshotReceived(const trading::PnlSnapshot& snapshot);
    void tradingSnapshotReceived(const trading::TradingSnapshot& snapshot);
    void coinbaseLatencyReceived(int milliseconds);

private:
    struct FlowDropInfo {
        quint64 sub = 0;
        QString symbol;
        int64_t timeframeMs = 0, bucketStartMs = 0;
    };
    void run();
    void failConnection(const QString& reason);
    static int reconnectDelayMs(unsigned attempt, unsigned jitter);
    void onResolve(boost::beast::error_code ec, tcp::resolver::results_type results);
    void onConnect(boost::beast::error_code ec, tcp::endpoint ep);
    void onSslHandshake(boost::beast::error_code ec);
    void onHandshake(boost::beast::error_code ec);
    void doRead();
    void onRead(boost::beast::error_code ec, std::size_t bytes_transferred);
    void doWrite();
    void onWrite(boost::beast::error_code ec, std::size_t bytes_transferred);
    
    void handleMessage(const std::string& msg);
    void handleBinaryMessage(std::shared_ptr<std::vector<uint8_t>> frame, bool flowLive = false,
                             std::optional<FlowDropInfo> flowDrop = {});
    void decodeBinaryMessage(const std::vector<uint8_t>& frame, quint64 epoch, bool flowLive = false);
    bool acceptChunkOrder(const heatmap::ChunkFrame& frame);
    void decodeChunkMessage(const std::vector<uint8_t>& frame, quint64 epoch);
    void resendChunkSubscription(); // strand only
    void handleServerConfigMessage(const nlohmann::json& msg);
    void handleSnapshotMessage(const nlohmann::json& msg);
    void handleL2UpdateMessage(const nlohmann::json& msg);
    void handleTradeMessage(const nlohmann::json& msg);
    void handleCandleHistoryChunkMessage(const nlohmann::json& msg);
    void handleCandleBarMessage(protocol::MessageType type, const nlohmann::json& msg);
    void handleTpoSliceMessage(const nlohmann::json& msg);
    void handleTpoHistoryChunkMessage(const nlohmann::json& msg);
    void handleOrderUpdateMessage(const nlohmann::json& msg);
    void handlePositionUpdateMessage(const nlohmann::json& msg);
    void handleRiskOrderUpdateMessage(const nlohmann::json& msg);
    void handleVolumeProfileSliceMessage(const nlohmann::json& msg);
    void handleCoinbaseLatencyMessage(const nlohmann::json& msg);
    void handleAlgoOrderEventMessage(const nlohmann::json& msg);
    void handlePnlSnapshotMessage(const nlohmann::json& msg);

    std::string m_host;
    std::string m_port;
    
    net::io_context m_ioc;
    net::strand<net::io_context::executor_type> m_strand{m_ioc.get_executor()};
    std::unique_ptr<net::executor_work_guard<net::io_context::executor_type>> m_work;
    std::thread m_thread;
    tcp::resolver m_resolver{m_strand};
    net::steady_timer m_reconnectTimer{m_strand};
    bool m_attemptFailed = false; // network worker only; reset after draining cancellations
    unsigned m_retryAttempt = 0;
    using ConnectionClock = std::chrono::steady_clock;
    std::optional<ConnectionClock::time_point> m_connectedAt;
    ConnectionClock::time_point m_disconnectedAt;
    ConnectionClock::time_point m_nextOutageLogAt;
    QString m_connectionError;
    std::string m_tlsConfigError; // set once by the constructor; non-empty refuses every connect
    bool m_outageReported = false; // survives handshakes until a connection stays up 10 s
    
    ssl::context m_sslCtx{ssl::context::tlsv13_client};
    using WebSocket = boost::beast::websocket::stream<
        boost::beast::ssl_stream<boost::beast::tcp_stream>>;
    // A canceled TLS/WebSocket session is not reusable. Recreate only after
    // disconnect has drained every callback borrowing its buffers.
    std::unique_ptr<WebSocket> m_ws;
    boost::beast::flat_buffer m_buffer;
    
    std::deque<std::string> m_writeQueue;
    // Strand-owned; a nonempty queue does not prove that a write is idle.
    bool m_writeInFlight = false;
    std::string m_expectedTpoRequestId;  // strand-only: the one TPO history page accepted
    sentinel::log_throttle::Site m_unknownTypeErrorLogs;
    
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_isConnected{false};
    std::atomic<quint64> m_candleDeliveryGeneration{0};
    // Held through minute-candle publication; consumers must use queued connections.
    std::mutex m_candleSelectionMutex;
    std::string m_candleSymbol;
    int64_t m_candleTimeframeMs = 0;
    mutable std::mutex m_bookDeliveryMutex;
    std::unordered_map<std::string, quint64> m_bookDeliveryGenerations;

    std::atomic<quint64> m_nextChunkRequestId{0};
    std::atomic<quint64> m_tradeHistoryRequest{0};
    std::atomic<quint64> m_flowSecondsRequest{0};
    std::map<std::pair<quint64, int64_t>, std::chrono::steady_clock::time_point> m_flowDropNotified;
    // Replies from an older connection are dropped after reconnect.
    std::atomic<quint64> m_connectionEpoch{0};
    std::atomic<size_t> m_decodeBacklogBytes{0};
    size_t m_decodeBacklogFrames = 0; // queued + running, guarded by m_chunkOrderMutex
    unsigned m_decodeRefusals = 0; // one notification per reason until decode progress
    // Serializes epoch invalidation with ordering and success/error publication.
    // Signal consumers must use queued connections (never reenter under this lock).
    struct ChunkOrder { bool sealed = false; uint64_t revision = 0; int64_t committedThroughMs = 0; };
    std::mutex m_chunkOrderMutex;
    std::map<quint64, std::vector<protocol::chunks::Key>> m_chunkRequests; // same mutex
    std::atomic<uint64_t> m_chunkRejected{0};
    std::string m_chunkSubscription; // strand only, retained across reconnect
    bool m_acceptChunkFrames = true; // guarded by m_chunkOrderMutex
    // Decoder dependency also lets tests pause an in-progress decode deterministically.
    std::function<heatmap::ChunkEnvelope(std::span<const uint8_t>)> m_chunkDecoder = heatmap::decodeChunkEnvelope;
    std::map<std::tuple<std::string, std::string, int64_t, int64_t>, ChunkOrder> m_chunkOrder;
    static constexpr size_t kMaxChunkOrderKeys = 65536;
    // One thread: decodes stay FIFO in arrival order. Declared last so it is
    // joined (in the destructor) before anything it touches is destroyed.
    std::unique_ptr<net::thread_pool> m_decodePool;
};

Q_DECLARE_METATYPE(SentinelStreamClient::CandleBar)
Q_DECLARE_METATYPE(QVector<SentinelStreamClient::CandleBar>)
Q_DECLARE_METATYPE(SentinelStreamClient::HeatmapChunkPtr)
Q_DECLARE_METATYPE(SentinelStreamClient::HeatmapChunkError)
Q_DECLARE_METATYPE(protocol::chunkwire::Availability)

Q_DECLARE_METATYPE(SentinelStreamClient::FlowBatchPtr)
Q_DECLARE_METATYPE(SentinelStreamClient::TradeHistoryPtr)
