#include "SentinelStreamServer.hpp"
#include "StreamSession.hpp"
#include "metrics/MetricsRegistry.hpp"
#include "SentinelLogging.hpp"
#include "LogString.hpp"
#include "TradeRejectionWire.hpp"
#include "../marketdata/auth/Authenticator.hpp"
#include "../marketdata/rest/CoinbaseRestClient.hpp"
#include "../trading/LiveTradingSession.hpp"
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <QHostAddress>
#include <QNetworkInterface>

using namespace stream_session_detail;

namespace {
double resolveMidPrice(const LiveOrderBook& book) {
    thread_local std::vector<std::pair<uint32_t, double>> bids, asks;
    const auto view = book.captureDenseNonZero(bids, asks, 1);
    const double bestBid = view.bidLevels.empty() ? 0.0
        : view.minPrice + double(view.bidLevels.front().first) * view.tickSize;
    const double bestAsk = view.askLevels.empty() ? 0.0
        : view.minPrice + double(view.askLevels.front().first) * view.tickSize;

    if (bestBid > 0.0 && bestAsk > 0.0) {
        return (bestBid + bestAsk) * 0.5;
    }
    return (bestBid > 0.0) ? bestBid : bestAsk;
}
} // namespace


// ============================================================================

SentinelStreamServer::SentinelStreamServer(ServerDataModel& model,
                                           Authenticator& auth,
                                           const ServerConfig& config,
                                           int port,
                                           QObject* parent)
    : QObject(parent)
    , m_model(model)
    , m_restClient(std::make_unique<CoinbaseRestClient>(auth,
                                                        "api.coinbase.com",
                                                        "443",
                                                        config.mdc.sslCaBundle))
    , m_serverConfig(config)
    , m_port(port)
{
    // The shared account advances once per model trade, even with no clients.
    // Keep trading commands and ticks on the same I/O executor; fence restarts.
    QObject::connect(&model, &ServerDataModel::tradeBroadcast, this, [this](const Trade& trade) {
        const auto generation = m_acceptGeneration.load(std::memory_order_acquire);
        if (!m_running.load(std::memory_order_acquire)) return;
        net::post(m_ioc, [this, generation, symbol = trade.product_id, price = trade.price,
                          tsMs = tradeTimestampMs(trade)] {
            if (!m_running.load(std::memory_order_acquire) ||
                generation != m_acceptGeneration.load(std::memory_order_acquire)) return;
            if (m_tradingSession)
                m_tradingSession->onTradeTick(symbol, price, tsMs);
        });
    }, Qt::DirectConnection);
    if (model.recordingDir()) {
        m_chunks = std::make_shared<recording::ChunkService>(
            *model.recordingDir(),
            [&model](const std::string& symbol, const std::string& layer) {
                return model.recordingWatermarks(symbol, layer);
            },
            [] {
                return wallClockMs();
            });
        const auto rollupRoot = recording::rollupRootFor(config.recording.rollupDir, *model.recordingDir());
        if (rollupRoot.empty()) {
            sLog_Error("Rollup levels not served: recording.rollup_dir must not be inside the HMC2 tree dir="
                       << config.recording.rollupDir);
        } else {
            recording::RollupStore::Options options;
            options.hmc2Root = *model.recordingDir();
            options.root = rollupRoot;
            options.symbols = rollerProducts(config);
            options.minuteThrough = [weak = std::weak_ptr<recording::ChunkService>(m_chunks)](
                                        const std::string& symbol, const std::string& layer) -> int64_t {
                const auto service = weak.lock();
                return service ? service->effectiveWatermarks(symbol, layer).minuteThroughMs : 0;
            };
            m_rollups = std::make_shared<recording::RollupStore>(std::move(options));
            m_chunks->attachRollups(m_rollups);
            sLog_App("Rollup levels served from dir=" << rollupRoot.string());
        }
    }
}

void SentinelStreamServer::registerMetrics(sentinel::metrics::MetricsRegistry& registry) {
    registry.gaugeFn("sentinel_stream_listening", "1 while the client stream listener is serving, otherwise 0.", {},
        [listening = m_listening]() -> std::optional<double> {
            return listening->load(std::memory_order_relaxed) ? 1.0 : 0.0;
        });
    if (!m_rollups) return;
    // Samplers read relaxed atomics on the scraping (main) thread.
    const auto rollups = m_rollups;
    auto counter = [&](const char* name, const char* help, auto read) {
        registry.counterFn(name, help, {}, [rollups, read]() -> std::optional<double> { return read(*rollups); });
    };
    counter("sentinel_rollup_days_built_total", "Rollup days (one series, one UTC day, 1h and 1d) built.",
            [](const recording::RollupStore& r) { return double(r.counters().daysBuilt.load(std::memory_order_relaxed)); });
    counter("sentinel_rollup_build_failures_total", "Rollup day or series builds that failed and will be retried.",
            [](const recording::RollupStore& r) { return double(r.counters().buildFailures.load(std::memory_order_relaxed)); });
    counter("sentinel_rollup_build_seconds_total", "Wall seconds spent building rollup days.",
            [](const recording::RollupStore& r) { return double(r.counters().buildMicros.load(std::memory_order_relaxed)) / 1e6; });
    counter("sentinel_rollup_fallback_serves_total", "Rollup days served by composing minutes (file missing or corrupt).",
            [](const recording::RollupStore& r) { return double(r.counters().fallbackServes.load(std::memory_order_relaxed)); });
    registry.gaugeFn("sentinel_rollup_pending_days", "Closed series-days without a current rollup, including failed builds.", {},
                     [rollups]() -> std::optional<double> {
                         return double(rollups->counters().pendingDays.load(std::memory_order_relaxed));
                     });
}

SentinelStreamServer::~SentinelStreamServer() {
    stop();
}

// Local reads must not queue behind remote calls. Each pool's limit includes
// queued and running jobs; refusal leaves each caller's existing Busy reply intact.
bool SentinelStreamServer::submitHistoryTask(HistoryPool pool, std::function<void()> task) {
    if (!task || !m_running.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(m_historyWorkersMutex);
    auto& workers = pool == HistoryPool::Disk ? m_diskWorkers : m_networkWorkers;
    auto& pending = pool == HistoryPool::Disk ? m_pendingDiskTasks : m_pendingNetworkTasks;
    const auto limit = pool == HistoryPool::Disk ? kMaxPendingDiskTasks : kMaxPendingNetworkTasks;
    if (!m_running.load(std::memory_order_acquire) || !workers || pending.load() >= limit)
        return false;

    pending.fetch_add(1, std::memory_order_acq_rel);
    try {
        net::post(*workers, [pending = &pending, task = std::move(task)]() mutable {
            try {
                task();
            } catch (const std::exception& ex) {
                sLog_Error("History worker task failed: " << sentinel::logging::logString(ex.what(), 256));
            } catch (...) {
                sLog_Error("History worker task failed with an unknown exception");
            }
            pending->fetch_sub(1, std::memory_order_acq_rel);
        });
    } catch (...) {
        pending.fetch_sub(1, std::memory_order_acq_rel);
        return false;
    }
    return true;
}

void SentinelStreamServer::joinHistoryWorkers() {
    std::unique_ptr<net::thread_pool> diskWorkers, networkWorkers;
    {
        std::lock_guard<std::mutex> lock(m_historyWorkersMutex);
        diskWorkers = std::move(m_diskWorkers);
        networkWorkers = std::move(m_networkWorkers);
    }
    // Drain admitted jobs, including cancelled ones, so offload's release phase
    // runs on a worker. Both joins precede session drain and store destruction.
    if (diskWorkers) diskWorkers->join();
    if (networkWorkers) networkWorkers->join();
    m_pendingDiskTasks.store(0, std::memory_order_release);
    m_pendingNetworkTasks.store(0, std::memory_order_release);
}

// Keep wildcard-listener warnings and IPv6 zone-label validation in the stream path.
net::ip::address SentinelStreamServer::validateBindAddress(const ServerConfig& config) {
    const auto address = net::ip::make_address(config.bindAddress);
    if (!address.is_unspecified()) {
        QHostAddress requested(QString::fromStdString(address.to_string()));
        // Qt may report an interface name while Asio uses its numeric index.
        // Compare address bytes here; bind() remains authoritative for the scope.
        requested.setScopeId({});
        for (auto local : QNetworkInterface::allAddresses()) {
            local.setScopeId({});
            if (local == requested) return address;
        }
        throw std::runtime_error("server.bind_address is not assigned to a local interface");
    }
    return address;
}

bool SentinelStreamServer::start() {
    if (m_running) return true;
    if (m_rollups) m_rollups->start(); // its own low-priority thread, never a network or recorder thread
    // Invalid configuration is fatal; transport availability must not stop recording.
    const auto address = validateBindAddress(m_serverConfig);

    try {
        m_ioc.restart();
        if (auto* live = m_model.recordingLive()) live->start();
        m_running = true;

        const auto& tls = m_serverConfig.tls;
        m_sslCtx.use_certificate_chain_file(tls.certFile);
        m_sslCtx.use_private_key_file(tls.keyFile, ssl::context::pem);

        tcp::endpoint endpoint(address, m_port);
        // Work still queued from the previous stop() carries the old generation.
        const uint64_t acceptGeneration = m_acceptGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        m_acceptRetryTimer = std::make_unique<net::steady_timer>(m_ioc);
        m_acceptFailures = 0;
        m_acceptor = std::make_unique<tcp::acceptor>(m_ioc);
        m_acceptor->open(endpoint.protocol());
        m_acceptor->set_option(net::socket_base::reuse_address(true));
        m_acceptor->bind(endpoint);
        m_acceptor->listen();
        m_listening->store(true, std::memory_order_relaxed);
        if (address.is_unspecified()) {
            sLog_Warning("listening on all interfaces without client auth: address="
                         << address.to_string() << " port=" << m_acceptor->local_endpoint().port());
        }

        if (!m_tradingSession) {
            const double slippageBps = m_serverConfig.trading.slippageBps;
            m_tradingSession = std::make_unique<trading::LiveTradingSession>(
                [this](const std::string& symbol) -> double {
                    auto& hotData = m_model.ensureSymbol(symbol);
                    return resolveMidPrice(hotData.liveBook);
                },
                slippageBps);
            m_tradingSession->registerAlgo(std::make_unique<trading::AvendellaMM>());
            m_tradingSession->setResultCallback(
                [this](trading::TradingResult result, std::vector<trading::AlgoOrderEvent> events) {
                    for (const auto& rejection : result.rejections) broadcastTradeRejection(rejection);
                    for (auto& ou : result.orderUpdates) broadcastOrderUpdate(ou);
                    for (auto& pu : result.positionUpdates) broadcastPositionUpdate(pu);
                    for (auto& ru : result.riskOrderUpdates) broadcastRiskOrderUpdate(ru);
                    for (auto& ps : result.pnlSnapshots) broadcastPnlSnapshot(ps);
                    for (auto& ev : events) broadcastAlgoOrderEvent(ev);
                });
        }

        {
            std::lock_guard<std::mutex> lock(m_historyWorkersMutex);
            m_diskWorkers = std::make_unique<net::thread_pool>(kDiskWorkerCount);
            m_networkWorkers = std::make_unique<net::thread_pool>(kNetworkWorkerCount);
        }
        m_flowReplayStop = std::stop_source{};
        m_flowReplayBusy.store(false, std::memory_order_release);
        m_tradeHistoryBusy.store(false, std::memory_order_release);
        m_pendingDiskTasks.store(0, std::memory_order_release);
        m_pendingNetworkTasks.store(0, std::memory_order_release);

        doAccept(acceptGeneration);
        const auto boundEndpoint = m_acceptor->local_endpoint();
        sLog_App("SentinelStreamServer listening: address=" << boundEndpoint.address().to_string()
                 << " port=" << boundEndpoint.port()
                 << " cert=" << tls.certFile
                 << " diskWorkers=" << kDiskWorkerCount
                 << " networkWorkers=" << kNetworkWorkerCount);

        m_thread = std::thread([this] {
            sentinel::logging::setCurrentThreadName("stream-server");
            while (m_running) {
                try {
                    m_ioc.run();
                } catch (const std::exception& e) {
                    sLog_Error("SentinelStreamServer I/O error: " << e.what());
                    m_ioc.restart();
                }
            }
        });
        return true;
        
    } catch (const std::exception& e) {
        std::error_code fsError;
        const bool tlsFilesMissing =
            !std::filesystem::exists(m_serverConfig.tls.certFile, fsError) ||
            !std::filesystem::exists(m_serverConfig.tls.keyFile, fsError);
        sLog_Error("SentinelStreamServer start failed: address=" << m_serverConfig.bindAddress
                   << " port=" << m_port
                   << " cert=" << m_serverConfig.tls.certFile
                   << " key=" << m_serverConfig.tls.keyFile
                   << " error=" << e.what()
                   << (tlsFilesMissing
                           ? " (TLS files missing: run `bash certs/gen-certs.sh` from the repo root)"
                           : ""));
        m_running = false;
        m_flowReplayStop.request_stop();
        m_listening->store(false, std::memory_order_relaxed);
        beast::error_code ignored;
        if (m_acceptor) m_acceptor->close(ignored);
        if (m_acceptRetryTimer) m_acceptRetryTimer->cancel();
        if (auto* live = m_model.recordingLive()) live->shutdown();
        m_ioc.stop();
        joinHistoryWorkers();
        return false;
    }
}

void SentinelStreamServer::stop() {
    m_listening->store(false, std::memory_order_relaxed);
    m_flowReplayStop.request_stop();
    if (m_rollups) m_rollups->stop();
    // Live delivery can hold a Session and post to its executor. Join it while
    // that executor is alive, even when session drain will time out or start failed.
    if (auto* live = m_model.recordingLive()) live->shutdown();
    const bool wasRunning = m_running.exchange(false);
    if (!wasRunning && !m_thread.joinable()) {
        joinHistoryWorkers();
        return;
    }

    // Stop accepting while sessions drain. If the I/O thread does not run this before
    // m_ioc.stop() below, it stays queued until the next start(); the generation check
    // keeps it from closing that start's listener (FM-154).
    net::post(m_ioc, [this, generation = m_acceptGeneration.load(std::memory_order_acquire)] {
        if (generation != m_acceptGeneration.load(std::memory_order_acquire)) return;
        beast::error_code ignored;
        if (m_acceptor) m_acceptor->close(ignored);
        if (m_acceptRetryTimer) m_acceptRetryTimer->cancel();
    });

    std::vector<std::shared_ptr<Session>> sessions;
    {
        std::lock_guard<std::mutex> lock(m_sessionsMutex);
        sessions.assign(m_sessions.begin(), m_sessions.end());
    }
    for (const auto& session : sessions) {
        session->stop();
    }

    joinHistoryWorkers();

    {
        std::unique_lock<std::mutex> lock(m_sessionsMutex);
        if (!m_sessionsDrained.wait_for(lock, std::chrono::seconds(2), [this] {
                return m_sessions.empty();
            })) {
            sLog_Warning("Timed out waiting for " << m_sessions.size()
                                                   << " Sentinel client session(s) to close");
        }
    }

    m_ioc.stop();
    if (m_thread.joinable()) {
        m_thread.join();
    }
    // Pending accept/wait completions are queued as aborted; they carry this generation.
    m_acceptor.reset();
    m_acceptRetryTimer.reset();
}

void SentinelStreamServer::doAccept(uint64_t generation) {
    ++m_acceptAttempts;
    m_acceptor->async_accept(
        net::make_strand(m_ioc),
        [this, generation](beast::error_code ec, tcp::socket socket) {
            // A stale completion (an earlier start()) or one after stop() must not
            // register a session or restart the chain; the socket closes here.
            if (generation != m_acceptGeneration.load(std::memory_order_acquire) || !m_running) return;
            if (ec) {
                retryAcceptAfterError(generation, ec);
                return;
            }
            m_acceptFailures = 0;
            auto session = std::make_shared<Session>(std::move(socket), m_sslCtx, m_model, this);
            if (m_beforeSessionAdmitForTest) m_beforeSessionAdmitForTest();
            // stop() can start between the check above and here; a refused session is
            // destroyed unrun, which closes its socket.
            if (!admitSession(session, generation)) return;
            session->run();
            doAccept(generation);
        });
}

void SentinelStreamServer::retryAcceptAfterError(uint64_t generation, const beast::error_code& ec) {
    if (!m_acceptor->is_open()) m_listening->store(false, std::memory_order_relaxed);
    // One failed connection (on macOS a peer reset before accept returns EINVAL) retries
    // at once. A failure that repeats (descriptor exhaustion, a closed listener)
    // completes at once every time, so further retries wait 10 ms doubling to 1 s
    // instead of spinning the I/O thread (FM-154).
    ++m_acceptFailures;
    const auto delay = m_acceptFailures <= 1
        ? std::chrono::milliseconds{0}
        : std::min(kAcceptBackoffMax, kAcceptBackoffMin * (1u << std::min<uint32_t>(m_acceptFailures - 2, 7)));
    static sentinel::log_throttle::Site warnings;
    std::uint32_t suppressed = 0;
    if (warnings.admit(5000, sentinel::log_throttle::nowMs(), suppressed)) {
        sLog_Warning("SentinelStreamServer accept error: port=" << m_port
                     << " error=" << ec.message()
                     << " listenerOpen=" << m_acceptor->is_open()
                     << " consecutive=" << m_acceptFailures
                     << " retryMs=" << delay.count()
                     << sentinel::log_throttle::Suppressed{suppressed});
    }
    if (delay.count() == 0) {
        doAccept(generation);
        return;
    }
    m_acceptRetryTimer->expires_after(delay);
    m_acceptRetryTimer->async_wait([this, generation](beast::error_code waitEc) {
        if (waitEc || generation != m_acceptGeneration.load(std::memory_order_acquire) || !m_running) return;
        doAccept(generation);
    });
}

size_t SentinelStreamServer::sessionCount() {
    std::lock_guard<std::mutex> lock(m_sessionsMutex);
    return m_sessions.size();
}

void SentinelStreamServer::registerSession(const std::shared_ptr<Session>& session) {
    std::lock_guard<std::mutex> lock(m_sessionsMutex);
    m_sessions.insert(session);
}

bool SentinelStreamServer::admitSession(const std::shared_ptr<Session>& session, uint64_t generation) {
    // stop() clears m_running before it takes this mutex for its session snapshot, so
    // a session is either in that snapshot (and gets stop()) or refused here.
    std::lock_guard<std::mutex> lock(m_sessionsMutex);
    if (!m_running.load(std::memory_order_acquire) ||
        generation != m_acceptGeneration.load(std::memory_order_acquire)) {
        return false;
    }
    m_sessions.insert(session);
    return true;
}

void SentinelStreamServer::unregisterSession(const Session* session) {
    {
        std::lock_guard<std::mutex> lock(m_sessionsMutex);
        std::erase_if(m_sessions, [session](const std::shared_ptr<Session>& candidate) {
            return candidate.get() == session;
        });
    }
    m_sessionsDrained.notify_all();
}

SentinelStreamServer::FeedAdmission SentinelStreamServer::notifyClientSubscribed(const std::string& symbol) {
    const auto result = m_feedAdmissionHandler ? m_feedAdmissionHandler(symbol) : FeedAdmission::InvalidProduct;
    if (result != FeedAdmission::Accepted) sLog_Error("Feed refused: symbol=" << sentinel::logging::logString(symbol) << " code=invalid_product");
    return result;
}

CoinbaseRestClient& SentinelStreamServer::restClient() {
    return *m_restClient;
}

// ─── Trading engine & AlgoEngine initialization ──────────────────────────────

uint64_t SentinelStreamServer::registerTradingBroadcaster(std::function<void(const std::string&)> fn) {
    const uint64_t id = m_nextBroadcasterId++;
        std::lock_guard<std::mutex> lock(m_tradingBroadcastMutex);
        m_tradingBroadcasters.emplace_back(id, std::move(fn));
    return id;
}

void SentinelStreamServer::unregisterTradingBroadcaster(uint64_t id) {
    std::lock_guard<std::mutex> lock(m_tradingBroadcastMutex);
    m_tradingBroadcasters.erase(
        std::remove_if(m_tradingBroadcasters.begin(), m_tradingBroadcasters.end(),
            [id](const std::pair<uint64_t, std::function<void(const std::string&)>>& p) { return p.first == id; }),
        m_tradingBroadcasters.end());
}

namespace {
void broadcastJson(std::mutex& mtx,
                   std::vector<std::pair<uint64_t, std::function<void(const std::string&)>>>& senders,
                   const std::string& json) {
    std::vector<std::function<void(const std::string&)>> copy;
    {
        std::lock_guard<std::mutex> lock(mtx);
        copy.reserve(senders.size());
        for (auto& p : senders) copy.push_back(p.second);
    }
    for (auto& fn : copy) fn(json);
}
} // namespace

void SentinelStreamServer::broadcastTradeRejection(const trading::TradeRejection& rejection) {
    broadcastJson(m_tradingBroadcastMutex, m_tradingBroadcasters, protocol::tradeRejectionJson(rejection).dump());
}

void SentinelStreamServer::broadcastOrderUpdate(const trading::OrderUpdate& ou) {
    broadcastJson(m_tradingBroadcastMutex, m_tradingBroadcasters, trading::orderUpdateJson(ou).dump());
}

void SentinelStreamServer::broadcastPositionUpdate(const trading::PositionUpdate& pu) {
    broadcastJson(m_tradingBroadcastMutex, m_tradingBroadcasters, trading::positionUpdateJson(pu).dump());
}

void SentinelStreamServer::broadcastRiskOrderUpdate(const trading::RiskOrderUpdate& ru) {
    broadcastJson(m_tradingBroadcastMutex, m_tradingBroadcasters, trading::riskOrderUpdateJson(ru).dump());
}

void SentinelStreamServer::broadcastAlgoOrderEvent(const trading::AlgoOrderEvent& ev) {
    broadcastJson(m_tradingBroadcastMutex, m_tradingBroadcasters, trading::algoOrderEventJson(ev).dump());
}

void SentinelStreamServer::broadcastPnlSnapshot(const trading::PnlSnapshot& ps) {
    broadcastJson(m_tradingBroadcastMutex, m_tradingBroadcasters, trading::pnlSnapshotJson(ps).dump());
}

void SentinelStreamServer::broadcastTradingSnapshot(const std::string& reason, const std::string& commandId) {
    if (!m_tradingSession) {
        return;
    }
    auto snapshot = m_tradingSession->snapshot();
    snapshot.reason = reason;
    snapshot.commandId = commandId;
    sLog_App("trading_snapshot broadcast: reason=" << sentinel::logging::logString(reason) << " command=" << sentinel::logging::logString(commandId)
             << " epoch=" << snapshot.epoch << " positions=" << snapshot.positions.size()
             << " openOrders=" << snapshot.openOrders.size()
             << " runningAlgos=" << snapshot.runningAlgos.size());
    broadcastJson(m_tradingBroadcastMutex, m_tradingBroadcasters, trading::tradingSnapshotJson(snapshot).dump());
}

void SentinelStreamServer::attachFlowChunks(recording::FlowChunkStore& store, sentinel::metrics::MetricsRegistry* metrics) {
    if (m_running.load()) throw std::logic_error("attach flow chunks before start");
    m_flowChunks = std::make_shared<recording::FlowChunkService>(store,
        size_t(m_serverConfig.flow.chunkCacheBytes), metrics);
}
