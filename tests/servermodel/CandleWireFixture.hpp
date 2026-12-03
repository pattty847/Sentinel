#pragma once
// Test-only in-process server; no config loading, recorder, capture socket or provider I/O.
// Selection commands can be fenced on the session executor without pumping the
// model thread, so snapshot/live overlap is deterministic.
#include "protocol/StreamSession.hpp"
#include "protocol/SentinelStreamServer.hpp"
#include <QByteArray>
#include "marketdata/rest/CoinbaseRestClient.hpp"
#include "servermodel/SessionManager.hpp"
#include "LogString.hpp"
#include "SentinelLogging.hpp"
#include "flow/FlowCodec.hpp"
#include "protocol/FlowChunkWire.hpp"
#include "protocol/TradeHistoryWire.hpp"
#include <boost/asio/strand.hpp>
#include "marketdata/auth/Authenticator.hpp"
#include "protocol/SentinelStreamClient.hpp"
#include <QCoreApplication>
#include <QTemporaryDir>
#include <QFile>
#include <QDateTime>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <future>

using namespace std::chrono_literals;
using Json = nlohmann::json;

struct RecordingServerStopTest {
    static net::io_context &io(SentinelStreamServer &s) { return s.m_ioc; }
    static unsigned short port(SentinelStreamServer &s) { return s.m_acceptor->local_endpoint().port(); }
    static void rest(SentinelStreamServer &s, Authenticator &a, unsigned short port,
                     const std::string &ca = {}) {
        s.m_restClient = std::make_unique<CoinbaseRestClient>(a, ca.empty() ? "127.0.0.1" : "localhost",
                                                               std::to_string(port), ca, 200ms);
    }
    static std::vector<std::shared_ptr<Session>> sessions(SentinelStreamServer &s) {
        std::lock_guard lock(s.m_sessionsMutex);
        return {s.m_sessions.begin(), s.m_sessions.end()};
    }
    static size_t pendingModelEvents(const Session &s) { return s.pendingModelEvents_.load(); }
    static size_t pendingWriteBytes(const Session &s) { return s.pendingWriteBytes_.load(); }
    static size_t peakModelEvents(const Session &s) { return s.peakModelEvents_.load(); }
    static size_t peakWriteBytes(const Session &s) { return s.peakWriteBytes_.load(); }
    static std::shared_ptr<Session> byPeerPort(SentinelStreamServer &s, int port) {
        const auto suffix = ":" + std::to_string(port);
        for (auto &session : sessions(s))
            if (session->peer_.ends_with(suffix)) return session;
        return {};
    }
    static std::string peer(const Session &s) { return s.peer_; }
    // Read on the session strand: the write queue in send order (front = in
    // flight) and every per-session budget. Payloads are reported by hash only.
    static Json queue(Session &s) {
        auto done = std::make_shared<std::promise<Json>>();
        auto ready = done->get_future();
        net::post(s.ws_.get_executor(), [self = s.shared_from_this(), done] {
            auto items = Json::array();
            for (const auto &write : self->write_queue_) {
                unsigned char digest[EVP_MAX_MD_SIZE];
                unsigned int length = 0;
                EVP_Digest(write.payload.data(), write.payload.size(), digest, &length, EVP_sha256(), nullptr);
                std::string hex;
                for (unsigned int i = 0; i < length; ++i) {
                    static constexpr char digits[] = "0123456789abcdef";
                    hex += digits[digest[i] >> 4]; hex += digits[digest[i] & 15];
                }
                items.push_back({{"binary", write.binary}, {"chunk", write.chunk}, {"raw", write.rawLive},
                    {"flow_sub", write.flowSubscription ? Json(write.flowSubscription->sub) : Json(nullptr)},
                    {"flow_tf", write.flowSubscription ? Json(write.flowSubscription->timeframeMs) : Json(nullptr)},
                    {"replay", write.flowReplay}, {"bytes", write.payload.size()}, {"sha256", hex}});
            }
            Json replay = Json::object();
            for (const auto &[id, state] : self->flowReplays_) replay[std::to_string(id)] = state.queuedBytes;
            done->set_value({{"items", items}, {"pending_bytes", self->pendingWriteBytes_.load()},
                {"chunk_jobs", self->chunkJobs_}, {"chunk_bytes", self->chunkBytes_},
                {"raw_bytes", self->rawWriteSlot_->bytes()}, {"replay_bytes", replay},
                {"flow_views", self->flowViews_.size()}, {"raw_views", self->rawViews_.size()}});
        });
        if (ready.wait_for(3s) != std::future_status::ready) throw std::runtime_error("queue snapshot timed out");
        return ready.get();
    }
    static bool tradeHistoryBusy(const SentinelStreamServer &s) { return s.m_tradeHistoryBusy.load(); }
    static bool flowReplayBusy(const SentinelStreamServer &s) { return s.m_flowReplayBusy.load(); }
    static bool closing(const Session &s) { return s.closing_.load(); }
    static bool closePosted(const Session &s) { return s.closePosted_.load(); }
    static void park(Session &s, std::promise<void> &entered, std::shared_future<void> release) {
        net::post(s.ws_.get_executor(), [&entered, release] {
            entered.set_value();
            release.wait();
        });
    }
    static void post(Session &s) {
        s.postModelEvent([](Session &) {});
    }
    static void send(Session &s, const Json &j) { s.do_write(j.dump()); }
    // Offline callers have no I/O thread. Pump admitted writes before inspecting
    // their sink. Assumes no armed coalescing timer; never call inside an active
    // poll(). Other ready handlers, including worker replies, may also run.
    static void flushOfflineWrites(Session& s) {
        if (!s.pendingWriteBytes_.load()) return;
        auto& context = s.owner_->m_ioc;
        context.restart();
        context.poll();
        context.restart();
    }
    static void offlineMessage(Session& s, const Json& message) {
        s.handle_message(message.dump());
        flushOfflineWrites(s);
    }
    static bool message(Session& s, const Json& message) {
        auto done = std::make_shared<std::promise<void>>();
        auto ready = done->get_future();
        net::post(s.ws_.get_executor(), [self = s.shared_from_this(), message, done] {
            self->handle_message(message.dump());
            done->set_value();
        });
        return ready.wait_for(3s) == std::future_status::ready;
    }
    static void candle(Session &s, int64_t start) {
        s.postModelEvent([start](Session &session) {
            OHLCVBar bar{};
            bar.timestamp_ms = start;
            bar.open = bar.close = bar.low = bar.high = 100;
            bar.volume = 1;
            session.on_bar_updated("BTC-USD", 100, bar);
        });
    }
    static void bar(Session &s, int64_t tf, const OHLCVBar &bar) {
        s.postModelEvent([tf, bar](Session &session) { session.on_bar_updated("BTC-USD", tf, bar); });
    }
    static bool selected(Session& s, int64_t tf) { return s.candleTimeframeMs_ == tf; }
    static void offlineSelect(Session& s, const char* symbol, int64_t tf, uint64_t generation) {
        s.handle_message(Json{{"type", "candle_live_select"}, {"symbol", symbol},
            {"timeframe_ms", tf}, {"selection", generation}}.dump());
        flushOfflineWrites(s);
    }
    static bool subscribed(Session &s) { return s.subscriptions_.contains("BTC-USD"); }
    static std::shared_ptr<Session> offline(SentinelStreamServer &server, ServerDataModel &model,
                                            std::function<void(std::string)> sink) {
        auto session = std::make_shared<Session>(tcp::socket(net::make_strand(server.m_ioc)),
                                                 server.m_sslCtx, model, &server);
        session->subscriptions_.insert("BTC-USD");
        session->transportForTest_ = [sink = std::move(sink)](const std::string& payload, bool, auto complete) {
            complete({});
            sink(payload);
        };
        return session;
    }
    static void offlineBar(Session &s, int64_t tf, const OHLCVBar &bar) {
        s.on_bar_updated("BTC-USD", tf, bar);
        flushOfflineWrites(s);
    }
    static void offlineBar(Session &s, const char* symbol, int64_t tf, const OHLCVBar &bar) {
        s.on_bar_updated(QString::fromLatin1(symbol), tf, bar);
        flushOfflineWrites(s);
    }
    static void offlineBookTick(Session &s, const char* symbol, double tick) {
        s.on_book_snapshot(QString::fromLatin1(symbol), {{100 - tick, 1}}, {{100 + tick, 1}},
                           tick, QStringLiteral("ready"), 1);
        flushOfflineWrites(s);
    }
    static void offlineSubscribe(Session &s, const char* symbol) { s.subscriptions_.insert(symbol); }
    static void offlineUnsubscribe(Session &s, const char* symbol) {
        s.handle_message(Json{{"type", "unsubscribe"}, {"symbol", symbol}}.dump());
    }
    static void offlineClosed(Session &s, int64_t tf, const OHLCVBar &bar) {
        s.on_bar_closed("BTC-USD", tf, bar);
        flushOfflineWrites(s);
    }
    static void offlineClose(Session &s) { s.beginClose("candle timer test"); }
};

bool writeSelfSignedCert(const std::string &certFile, const std::string &keyFile) {
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr),
                                                                    EVP_PKEY_CTX_free);
    if (!ctx) return false;
    if (EVP_PKEY_keygen_init(ctx.get()) <= 0) return false;
    if (EVP_PKEY_CTX_set_rsa_keygen_bits(ctx.get(), 2048) <= 0) return false;
    EVP_PKEY *rawKey = nullptr;
    if (EVP_PKEY_keygen(ctx.get(), &rawKey) <= 0) return false;
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(rawKey, EVP_PKEY_free);
    std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
    if (!cert) return false;
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600);
    X509_set_pubkey(cert.get(), key.get());
    // OpenSSL 4 returns a const subject name, so build the name separately.
    std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> subject(X509_NAME_new(), X509_NAME_free);
    if (!subject) return false;
    X509_NAME_add_entry_by_txt(subject.get(), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("localhost"), -1,
                               -1, 0);
    X509_set_subject_name(cert.get(), subject.get());
    X509_set_issuer_name(cert.get(), subject.get());
    if (X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0) return false;
    {
        std::unique_ptr<BIO, decltype(&BIO_free)> pemKey(BIO_new_file(keyFile.c_str(), "w"), BIO_free);
        std::unique_ptr<BIO, decltype(&BIO_free)> pemCert(BIO_new_file(certFile.c_str(), "w"), BIO_free);
        if (!pemKey || !pemCert) return false;
        if (PEM_write_bio_PrivateKey(pemKey.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1) return false;
        if (PEM_write_bio_X509(pemCert.get(), cert.get()) != 1) return false;
    }
    return true;
}

inline bool spinUntil(const std::function<bool()> &predicate, std::chrono::milliseconds timeout = 3s) {
    const auto until = std::chrono::steady_clock::now() + timeout;
    do {
        QCoreApplication::processEvents();
        if (predicate()) return true;
        std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < until);
    return predicate();
}

inline void tradeAt(ServerDataModel &model, int64_t ms, const std::string &symbol = "BTC-USD", double price = 100,
                    double size = 1) {
    Trade trade{};
    trade.product_id = symbol;
    trade.price = price;
    trade.size = size;
    trade.side = AggressorSide::Buy;
    trade.timestamp = std::chrono::system_clock::time_point(std::chrono::milliseconds(ms));
    model.onTrade(trade);
}

struct CandleFixture {
    QTemporaryDir dir{QDir::tempPath() + "/sentinel-candle-XXXXXX"};
    ServerConfig config;
    net::io_context stubIo;
    tcp::socket restStub{stubIo}; // bound but never listening: immediate connection refusal
    std::unique_ptr<ServerDataModel> model;
    std::unique_ptr<Authenticator> auth;
    std::unique_ptr<SentinelStreamServer> server;
    // rollups: timeframes above 1 m to configure as well. keepTlsFrom: a directory
    // holding fixture.crt/.key to reuse, so a restarted server on the same port
    // still verifies against the CA its clients already loaded.
    explicit CandleFixture(bool hundred = true, unsigned short port = 0, const std::vector<int64_t> &rollups = {},
                           const QString &keepTlsFrom = {}, const QString &scratchRoot = {},
                           unsigned short restPort = 0,
                           const std::function<void(const std::filesystem::path &)> &seedRecording = {})
        : dir(scratchRoot.isEmpty() ? QDir::tempPath() + "/sentinel-candle-XXXXXX"
                                    : scratchRoot + "/fixture-XXXXXX") {
        if (!dir.isValid()) throw std::runtime_error("scratch directory failed");
        config.recording.enabled = false;
        config.rollerShadow.enabled = false;
        config.bindAddress = "127.0.0.1";
        config.recording.dir = (dir.path() + "/stores").toStdString();
        config.recording.fallbackDir = (dir.path() + "/fallback").toStdString();
        config.recording.rollupDir = (dir.path() + "/rollups").toStdString();
        config.recording.flowDir = (dir.path() + "/flow").toStdString();
        config.recording.flowChunkDir = (dir.path() + "/flow-chunks").toStdString();
        config.rollerShadow.journalRoot = (dir.path() + "/journal").toStdString();
        config.rollerShadow.outputRoot = (dir.path() + "/roller").toStdString();
        config.rollerShadow.socketPath = (dir.path() + "/capture.sock").toStdString();
        config.rollerShadow.products = {"BTC-USD", "ETH-USD", "SOL-USD", "XRP-USD", "DOGE-USD", "ADA-USD", "AVAX-USD"};
        config.chart.timeframesMs =
            hundred ? std::vector<int64_t>{100, 1000, 60000} : std::vector<int64_t>{1000, 60000};
        config.chart.timeframesMs.insert(config.chart.timeframesMs.end(), rollups.begin(), rollups.end());
        config.chart.historyBars = {{100, 18000}};
        config.tls.certFile = (dir.path() + "/fixture.crt").toStdString();
        config.tls.keyFile = (dir.path() + "/fixture.key").toStdString();
        if (!keepTlsFrom.isEmpty()) {
            if (!QFile::copy(keepTlsFrom + "/fixture.crt", QString::fromStdString(config.tls.certFile)) ||
                !QFile::copy(keepTlsFrom + "/fixture.key", QString::fromStdString(config.tls.keyFile)))
                throw std::runtime_error("reused certificate copy failed");
        } else if (!writeSelfSignedCert(config.tls.certFile, config.tls.keyFile)) {
            throw std::runtime_error("scratch certificate failed");
        }
        if (!restPort) {
            restStub.open(tcp::v4());
            restStub.bind({net::ip::make_address("127.0.0.1"), 0});
            restPort = restStub.local_endpoint().port();
        }
        if (seedRecording) {
            // Roller-served recording over a seeded HMC2 tree inside this
            // directory: heatmap chunks and raw live through production paths.
            const auto recordingRoot = std::filesystem::path((dir.path() + "/recording").toStdString());
            seedRecording(recordingRoot);
            config.recording.enabled = true;
            config.recording.source = "roller";
            config.rollerShadow.enabled = true;
            config.rollerShadow.outputRoot = recordingRoot.string();
        }
        model = std::make_unique<ServerDataModel>(config);
        if (seedRecording) {
            if (!model->recordingDir()) throw std::runtime_error("scratch recording not served");
            model->attachRoller([](const auto &, const auto &) { return recording::BookRecorder::Watermarks{}; },
                                [](const auto &) { return true; });
        }
        if (!scratchRoot.isEmpty()) {
            QFile placeholder(dir.path() + "/no-credentials");
            if (!placeholder.open(QIODevice::WriteOnly))
                throw std::runtime_error("scratch credentials placeholder failed");
            placeholder.write("{}\n");
        }
        auth = std::make_unique<Authenticator>((dir.path() + "/no-credentials").toStdString());
        server = std::make_unique<SentinelStreamServer>(*model, *auth, config, port);
        RecordingServerStopTest::rest(*server, *auth, restPort,
                                      scratchRoot.isEmpty() ? std::string{} : config.tls.certFile);
        server->setFeedAdmissionHandler(
            [](const std::string &) { return SentinelStreamServer::FeedAdmission::Accepted; });
    }
    void start() { server->start(); }
    unsigned short port() { return RecordingServerStopTest::port(*server); }
    bool fence() {
        auto done = std::make_shared<std::promise<void>>();
        auto ready = done->get_future();
        net::post(RecordingServerStopTest::io(*server), [done] { done->set_value(); });
        return spinUntil([&] { return ready.wait_for(0ms) == std::future_status::ready; });
    }
    bool subscribed(const std::shared_ptr<Session> &s) {
        auto done = std::make_shared<std::promise<bool>>();
        auto ready = done->get_future();
        net::post(RecordingServerStopTest::io(*server),
                  [s, done] { done->set_value(RecordingServerStopTest::subscribed(*s)); });
        return spinUntil([&] { return ready.wait_for(0ms) == std::future_status::ready; }) && ready.get();
    }
    bool selected(const std::shared_ptr<Session>& s, int64_t tf) {
        auto done = std::make_shared<std::promise<bool>>();
        auto ready = done->get_future();
        net::post(RecordingServerStopTest::io(*server),
            [s, done, tf] { done->set_value(RecordingServerStopTest::selected(*s, tf)); });
        return spinUntil([&] { return ready.wait_for(0ms) == std::future_status::ready; }) && ready.get();
    }
    ~CandleFixture() { server->stop(); }
};

// A real TLS/WebSocket peer with no background reads; tests control reader stalls.
struct StalledCandleClient {
    net::io_context io;
    ssl::context tls{ssl::context::tls_client};
    websocket::stream<beast::ssl_stream<beast::tcp_stream>> ws{io, tls};
    explicit StalledCandleClient(unsigned short port) {
        beast::get_lowest_layer(ws).expires_after(3s);
        beast::get_lowest_layer(ws).connect({net::ip::make_address("127.0.0.1"), port});
        beast::get_lowest_layer(ws).socket().set_option(net::socket_base::receive_buffer_size(1024));
        ws.next_layer().handshake(ssl::stream_base::client);
        ws.handshake("localhost", "/");
        beast::get_lowest_layer(ws).expires_never();
        beast::flat_buffer b;
        ws.read(b); // hello
        ws.write(net::buffer(std::string(R"({"type":"subscribe","symbol":"BTC-USD"})")));
    }
    ~StalledCandleClient() {
        beast::error_code ec;
        beast::get_lowest_layer(ws).socket().close(ec);
    }
};
