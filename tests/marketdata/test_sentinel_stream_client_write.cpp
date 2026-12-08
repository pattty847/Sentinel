#include "protocol/SentinelStreamClient.hpp"
#include <gtest/gtest.h>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QStringList>
#include <openssl/pem.h>
#include <condition_variable>
#include <future>
#include <map>
#include <set>
#include <QtGlobal>
#if defined(__APPLE__)
#include <malloc/malloc.h>
#endif

using namespace std::chrono_literals;
namespace beast = boost::beast;

namespace {
// A self-signed certificate unrelated to the fixture server's key.
bool writeUnrelatedCa(const std::string& path) {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_RSA_gen(2048), EVP_PKEY_free);
    std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
    std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name(X509_NAME_new(), X509_NAME_free);
    if (!key || !cert || !name) return false;
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 2);
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600);
    X509_set_pubkey(cert.get(), key.get());
    X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_subject_name(cert.get(), name.get());
    X509_set_issuer_name(cert.get(), name.get());
    if (X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0) return false;
    std::unique_ptr<BIO, decltype(&BIO_free)> pem(BIO_new_file(path.c_str(), "w"), BIO_free);
    return pem && PEM_write_bio_X509(pem.get(), cert.get()) == 1;
}
} // namespace

// Real TLS/WebSocket peer, with executor scheduling that deterministically gives
// the old handshake drain a second write kick before the first completion.
struct SentinelStreamClientWriteTest : testing::Test {
    net::io_context ioc;
    ssl::context tls{ssl::context::tls_server};
    tcp::acceptor acceptor{ioc, {net::ip::make_address("127.0.0.1"), 0}};
    net::executor_work_guard<net::io_context::executor_type> work{net::make_work_guard(ioc)};
    QTemporaryDir dir;
    std::string ca;
    std::thread thread;
    std::mutex mutex;
    std::condition_variable received;
    std::vector<std::string> messages;
    std::atomic_bool stallRead{false};
    std::atomic<unsigned> dropHandshakes{0};
    std::atomic<unsigned> accepts{0}, serverHandshakes{0};
    std::vector<std::string> pushed; // sent before each ack; set before the client connects
    struct Peer : std::enable_shared_from_this<Peer> {
        beast::websocket::stream<beast::ssl_stream<beast::tcp_stream>> ws;
        beast::flat_buffer buffer;
        const std::string ack = R"({"type":"ack","symbol":"fixture"})";
        SentinelStreamClientWriteTest& owner;
        Peer(SentinelStreamClientWriteTest& o) : ws(o.ioc, o.tls), owner(o) {}
        void read() {
            ws.async_read(buffer, [self = shared_from_this()](beast::error_code ec, size_t) {
                if (ec) return;
                {
                    std::lock_guard lock(self->owner.mutex);
                    self->owner.messages.push_back(beast::buffers_to_string(self->buffer.data()));
                }
                self->owner.received.notify_all();
                self->buffer.consume(self->buffer.size());
                // Exercise simultaneous TLS reads/writes, as the live server
                // sends traffic while processing subscription commands.
                self->reply(0);
            });
        }
        // The fixture's pushed frames, then the ack, then the next read.
        void reply(size_t next) {
            const std::string& frame = next < owner.pushed.size() ? owner.pushed[next] : ack;
            ws.async_write(net::buffer(frame), [self = shared_from_this(), next](beast::error_code ec, size_t) {
                if (ec) return;
                if (next < self->owner.pushed.size()) self->reply(next + 1);
                else self->read();
            });
        }
    };
    std::vector<std::shared_ptr<Peer>> peers; // retain stalled peers until teardown
    void accept() {
        auto p = std::make_shared<Peer>(*this);
        acceptor.async_accept(beast::get_lowest_layer(p->ws).socket(), [this, p](beast::error_code ec) {
            if (ec) return;
            ++accepts;
            peers.push_back(p);
            accept();
            p->ws.next_layer().async_handshake(ssl::stream_base::server, [this, p](beast::error_code ec) {
                if (ec) return;
                ++serverHandshakes;
                p->ws.async_accept([this, p](beast::error_code ec) {
                    if (ec) return;
                    if (dropHandshakes > 0) {
                        --dropHandshakes;
                        beast::error_code ignored;
                        beast::get_lowest_layer(p->ws).socket().close(ignored);
                    } else if (!stallRead) p->read();
                });
            });
        });
    }
    void SetUp() override {
        ASSERT_TRUE(dir.isValid());
        ca = dir.path().toStdString() + "/ca.pem";
        std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> gen(
            EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), EVP_PKEY_CTX_free);
        ASSERT_TRUE(gen);
        ASSERT_GT(EVP_PKEY_keygen_init(gen.get()), 0);
        ASSERT_GT(EVP_PKEY_CTX_set_rsa_keygen_bits(gen.get(), 2048), 0);
        EVP_PKEY* raw = nullptr;
        ASSERT_GT(EVP_PKEY_keygen(gen.get(), &raw), 0);
        std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(raw, EVP_PKEY_free);
        std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
        ASSERT_TRUE(cert);
        X509_set_version(cert.get(), 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
        X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60);
        X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600);
        X509_set_pubkey(cert.get(), key.get());
        // OpenSSL 4 returns a const subject name, so build the name separately.
        std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name(X509_NAME_new(), X509_NAME_free);
        ASSERT_TRUE(name);
        ASSERT_EQ(X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0), 1);
        ASSERT_EQ(X509_set_subject_name(cert.get(), name.get()), 1);
        ASSERT_EQ(X509_set_issuer_name(cert.get(), name.get()), 1);
        ASSERT_GT(X509_sign(cert.get(), key.get(), EVP_sha256()), 0);
        ASSERT_EQ(SSL_CTX_use_certificate(tls.native_handle(), cert.get()), 1);
        ASSERT_EQ(SSL_CTX_use_PrivateKey(tls.native_handle(), key.get()), 1);
        std::unique_ptr<BIO, decltype(&BIO_free)> pem(BIO_new_file(ca.c_str(), "w"), BIO_free);
        ASSERT_TRUE(pem);
        ASSERT_EQ(PEM_write_bio_X509(pem.get(), cert.get()), 1);
        pem.reset();
        accept();
        thread = std::thread([this] { ioc.run(); });
    }
    void TearDown() override {
        ioc.stop();
        if (thread.joinable()) thread.join();
    }
    auto client() { return std::make_unique<SentinelStreamClient>("127.0.0.1",
        std::to_string(acceptor.local_endpoint().port()), ca); }
    bool connected(SentinelStreamClient& c) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!c.m_isConnected && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
        return c.m_isConnected;
    }
    bool count(size_t n) {
        std::unique_lock lock(mutex);
        return received.wait_for(lock, 5s, [&] { return messages.size() >= n; });
    }
    void duplicateDrain(SentinelStreamClient& c) {
        // Both kicks are already posted before the enqueue handler can start.
        net::post(c.m_strand, [&c] {
            c.subscribe("BTC-USD");
            net::post(c.m_strand, [&c] { c.doWrite(); });
            c.subscribe("ETH-USD");
        });
    }
    void largePendingWrite(SentinelStreamClient& c, std::promise<void>& started) {
        net::post(c.m_strand, [&c, &started] {
            beast::get_lowest_layer(*c.m_ws).socket().set_option(net::socket_base::send_buffer_size(1024));
            c.m_writeQueue.emplace_back(8 * 1024 * 1024, 'x');
            c.doWrite();
            c.m_writeQueue.emplace_back("must not survive reconnect");
            started.set_value();
        });
    }
    static int retryDelay(unsigned attempt, unsigned jitter) {
        return SentinelStreamClient::reconnectDelayMs(attempt, jitter);
    }
    static void deliver(SentinelStreamClient& c, const std::string& message) { c.handleMessage(message); }
    static bool started(SentinelStreamClient& c) { return c.m_running || c.m_thread.joinable(); }
    void expectDrained(SentinelStreamClient& c) {
        EXPECT_FALSE(c.m_writeInFlight);
        EXPECT_TRUE(c.m_writeQueue.empty());
        c.m_ioc.restart();
        EXPECT_EQ(c.m_ioc.poll(), 0); // No stale completion can consume a new queue.
    }
    void checkDefensiveCompletions(SentinelStreamClient& c) {
        c.m_writeInFlight = true;
        c.onWrite({}, 0); // Defensive empty-queue path.
        EXPECT_FALSE(c.m_writeInFlight);
        c.m_writeQueue.emplace_back("new payload");
        c.onWrite({}, 0); // Unowned/duplicate completion must not pop a new head.
        ASSERT_EQ(c.m_writeQueue.size(), 1);
        c.m_writeInFlight = true;
        c.m_running = true;
        c.m_isConnected = true;
        c.onWrite(net::error::connection_reset, 0);
        EXPECT_FALSE(c.m_writeInFlight);
        EXPECT_FALSE(c.m_isConnected);
        c.doWrite(); // Error cannot silently retry an ambiguous partial frame.
        EXPECT_FALSE(c.m_writeInFlight);
        c.m_running = false;
    }
};
TEST_F(SentinelStreamClientWriteTest, DuplicateDrainSendsEachMessageExactlyOnce) {
    auto c = client();
    c->connectToServer();
    ASSERT_TRUE(connected(*c));
    duplicateDrain(*c);
    ASSERT_TRUE(count(2));
    c->disconnectFromServer();
    expectDrained(*c);
    std::lock_guard lock(mutex);
    ASSERT_EQ(messages.size(), 2);
    EXPECT_EQ(nlohmann::json::parse(messages[0])["symbol"], "BTC-USD");
    EXPECT_EQ(nlohmann::json::parse(messages[1])["symbol"], "ETH-USD");
}
TEST_F(SentinelStreamClientWriteTest, StopDrainsBorrowedBufferBeforeReconnect) {
    stallRead = true;
    auto c = client();
    c->connectToServer();
    ASSERT_TRUE(connected(*c));
    std::promise<void> started;
    auto ready = started.get_future();
    largePendingWrite(*c, started);
    ASSERT_EQ(ready.wait_for(5s), std::future_status::ready);
    c->disconnectFromServer();
    expectDrained(*c);
    stallRead = false;
    c->connectToServer();
    ASSERT_TRUE(connected(*c));
    c->subscribe("BTC-USD");
    ASSERT_TRUE(count(1));
    c->disconnectFromServer();
    expectDrained(*c);
    std::lock_guard lock(mutex);
    ASSERT_EQ(messages.size(), 1);
    EXPECT_EQ(nlohmann::json::parse(messages[0])["symbol"], "BTC-USD");
}
TEST_F(SentinelStreamClientWriteTest, UnexpectedAndFailedCompletionsAreSafe) {
    auto c = client();
    checkDefensiveCompletions(*c);
}
// S6b (S6a review): the GPU heatmap's data thread calls requestHeatmapChunks and
// subscribeHeatmapLive (through SentinelStreamClientTransport) while the GUI
// thread writes its own messages. The calling thread only takes an atomic id and
// posts to the strand: every message is written exactly once, ids are unique,
// and the strand keeps each thread's order.
TEST_F(SentinelStreamClientWriteTest, HeatmapRequestsFromOtherThreadsAreWrittenOnceWithUniqueIds) {
    auto c = client();
    c->connectToServer();
    ASSERT_TRUE(connected(*c));
    constexpr int kThreads = 4, kEach = 50, kGui = 20;
    std::vector<std::vector<quint64>> ids(kThreads);
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t)
        workers.emplace_back([&, t] {
            for (int i = 0; i < kEach; ++i)
                ids[t].push_back(c->requestHeatmapChunks("BTC-USD", "hmc2.near", 60'000,
                                                         {int64_t(t) * 1'000'000'000 + int64_t(i) * 3'600'000}, {}));
            ids[t].push_back(c->subscribeHeatmapLive("BTC-USD", {"hmc2.near"}, 0));
        });
    for (int i = 0; i < kGui; ++i) c->subscribe("BTC-USD"); // the GUI thread meanwhile
    for (auto &w : workers) w.join();
    c->unsubscribeHeatmapLive("BTC-USD");
    const size_t total = kThreads * (kEach + 1) + kGui + 1;
    ASSERT_TRUE(count(total));
    c->disconnectFromServer();
    expectDrained(*c);
    std::set<quint64> unique;
    for (const auto &v : ids) unique.insert(v.begin(), v.end());
    EXPECT_EQ(unique.size(), size_t(kThreads * (kEach + 1))) << "request ids are unique across threads";
    std::lock_guard lock(mutex);
    ASSERT_EQ(messages.size(), total) << "nothing lost or duplicated";
    std::map<int, std::vector<int64_t>> startsByThread;
    std::set<quint64> written;
    int unsubscribes = 0, subscribes = 0;
    for (const auto &m : messages) {
        const auto j = nlohmann::json::parse(m);
        const auto type = j.value("type", std::string{});
        if (type == "heatmap_chunk_request") {
            written.insert(j["req"].get<quint64>());
            const int64_t start = j["starts"][0].get<int64_t>();
            startsByThread[int(start / 1'000'000'000)].push_back(start);
        } else if (type == "heatmap_live_subscribe") {
            written.insert(j["sub"].get<quint64>());
        } else if (type == "heatmap_live_unsubscribe") {
            ++unsubscribes;
            EXPECT_EQ(j.value("symbol", std::string{}), "BTC-USD");
        } else {
            ++subscribes;
        }
    }
    EXPECT_EQ(written, unique) << "each id was written once";
    EXPECT_EQ(unsubscribes, 1);
    EXPECT_EQ(subscribes, kGui);
    for (const auto &[thread, starts] : startsByThread) {
        EXPECT_EQ(starts.size(), size_t(kEach));
        EXPECT_TRUE(std::is_sorted(starts.begin(), starts.end())) << "thread " << thread << " kept its order";
    }
}

TEST_F(SentinelStreamClientWriteTest, ReconnectBackoffDoublesWithJitterAndCapsAtTenSeconds) {
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        const int base = std::min(10000U, 500U << std::min(attempt, 5U));
        EXPECT_EQ(retryDelay(attempt, 0), base);
        for (unsigned jitter : {1U, 100U, 0xffffffffU}) {
            EXPECT_GE(retryDelay(attempt, jitter), base);
            EXPECT_LE(retryDelay(attempt, jitter), std::min(10000, base + base / 5));
        }
    }
    EXPECT_GT(retryDelay(0, 1), retryDelay(0, 0));
}

TEST_F(SentinelStreamClientWriteTest, FailedInitialConnectRetriesAndShutdownCancelsPendingRetry) {
    // Pick an ephemeral loopback port, then close its listener to get a refused connect.
    tcp::acceptor unavailable(ioc, {net::ip::make_address("127.0.0.1"), 0});
    const auto port = unavailable.local_endpoint().port();
    unavailable.close();
    SentinelStreamClient c("127.0.0.1", std::to_string(port), ca);
    QSignalSpy terminalFailures(&c, &SentinelStreamClient::terminalFailure);
    ASSERT_TRUE(terminalFailures.isValid());
    std::atomic<unsigned> downs{0}, ups{0};
    std::mutex timesMutex;
    std::condition_variable downChanged;
    std::vector<std::chrono::steady_clock::time_point> downTimes;
    QObject::connect(&c, &SentinelStreamClient::disconnected, &c, [&] {
        std::lock_guard lock(timesMutex);
        downTimes.push_back(std::chrono::steady_clock::now());
        ++downs;
        downChanged.notify_all();
    }, Qt::DirectConnection);
    QObject::connect(&c, &SentinelStreamClient::connected, &c,
                     [&] { ++ups; }, Qt::DirectConnection);
    const auto stopClient = qScopeGuard([&] { c.disconnectFromServer(); });
    const auto startedAt = std::chrono::steady_clock::now();
    c.connectToServer();
    c.connectToServer(); // duplicate requests cannot start another worker/session
    {
        std::unique_lock lock(timesMutex);
        downChanged.wait_for(lock, 3s, [&] { return downs >= 2; });
    }
    ASSERT_GE(downs.load(), 2u);
    {
        std::lock_guard lock(timesMutex);
        EXPECT_GE(downTimes[1] - downTimes[0], 450ms);
    }
    {
        std::unique_lock lock(timesMutex);
        downChanged.wait_until(lock, startedAt + 700ms, [&] { return downs > 3; });
    }
    EXPECT_LE(downs.load(), 3u);
    EXPECT_EQ(ups.load(), 0u);
    const auto shutdownAt = std::chrono::steady_clock::now();
    c.disconnectFromServer();
    EXPECT_LT(std::chrono::steady_clock::now() - shutdownAt, 300ms);
    EXPECT_EQ(terminalFailures.count(), 0); // Read after joining the emitting worker.
    const auto stoppedAt = downs.load();
    // Observe beyond the pending second backoff, waking early on a retry.
    {
        std::unique_lock lock(timesMutex);
        downChanged.wait_for(lock, 1200ms, [&] { return downs != stoppedAt; });
    }
    EXPECT_EQ(downs.load(), stoppedAt);
    EXPECT_EQ(ups.load(), 0u);
    expectDrained(c);
}

TEST_F(SentinelStreamClientWriteTest, HandshakeThenCloseKeepsGrowingBackoffAcrossFlaps) {
    dropHandshakes = 3;
    auto c = client();
    std::atomic<unsigned> ups{0}, downs{0}, errors{0};
    std::mutex timesMutex;
    std::condition_variable downChanged;
    std::vector<std::chrono::steady_clock::time_point> downTimes;
    QObject::connect(c.get(), &SentinelStreamClient::connected, c.get(),
                     [&] { ++ups; }, Qt::DirectConnection);
    QObject::connect(c.get(), &SentinelStreamClient::errorOccurred, c.get(),
                     [&](const QString&) { ++errors; }, Qt::DirectConnection);
    QObject::connect(c.get(), &SentinelStreamClient::disconnected, c.get(), [&] {
        std::lock_guard lock(timesMutex);
        downTimes.push_back(std::chrono::steady_clock::now());
        ++downs;
        downChanged.notify_all();
    }, Qt::DirectConnection);
    const auto stopClient = qScopeGuard([&] { c->disconnectFromServer(); });
    c->connectToServer();
    {
        std::unique_lock lock(timesMutex);
        downChanged.wait_for(lock, 5s, [&] { return downs >= 3; });
    }
    ASSERT_EQ(downs.load(), 3u);
    EXPECT_EQ(ups.load(), 3u); // every drop followed a successful handshake
    {
        std::lock_guard lock(timesMutex);
        EXPECT_GE(downTimes[1] - downTimes[0], 450ms);
        EXPECT_GE(downTimes[2] - downTimes[1], 900ms);
    }
    // A single ongoing outage also emits only one diagnostic for downstream warning handlers.
    const auto reportDeadline = std::chrono::steady_clock::now() + 100ms;
    while (errors == 0 && std::chrono::steady_clock::now() < reportDeadline)
        std::this_thread::sleep_for(1ms);
    EXPECT_EQ(errors.load(), 1u);
}

// W-0084: no CA, a missing CA file or an unreadable one must never fall back to an
// unverified session. connectToServer reports the reason at once and never
// starts the worker or opens a socket.
TEST_F(SentinelStreamClientWriteTest, MissingOrUnloadableCaRefusesToConnect) {
    const std::string garbage = dir.path().toStdString() + "/garbage.pem";
    {
        std::unique_ptr<BIO, decltype(&BIO_free)> file(BIO_new_file(garbage.c_str(), "w"), BIO_free);
        ASSERT_TRUE(file);
        ASSERT_GT(BIO_puts(file.get(), "not a certificate\n"), 0);
    }
    const std::string missing = dir.path().toStdString() + "/missing.pem";
    for (const std::string& caFile : {std::string{}, missing, garbage}) {
        SCOPED_TRACE("caFile=" + caFile);
        SentinelStreamClient c("127.0.0.1", std::to_string(acceptor.local_endpoint().port()), caFile);
        QSignalSpy terminalFailures(&c, &SentinelStreamClient::terminalFailure);
        ASSERT_TRUE(terminalFailures.isValid());
        unsigned ups = 0, downs = 0;
        QStringList errors;
        QObject::connect(&c, &SentinelStreamClient::connected, &c, [&] { ++ups; }, Qt::DirectConnection);
        QObject::connect(&c, &SentinelStreamClient::disconnected, &c, [&] { ++downs; }, Qt::DirectConnection);
        QObject::connect(&c, &SentinelStreamClient::errorOccurred, &c,
                         [&](const QString& e) { errors << e; }, Qt::DirectConnection);
        c.connectToServer();
        EXPECT_FALSE(started(c)) << "the client started a connection without a verified CA";
        ASSERT_EQ(errors.size(), 1);
        ASSERT_EQ(terminalFailures.count(), 1);
        EXPECT_EQ(terminalFailures.at(0).at(0).toString(), errors[0]);
        EXPECT_TRUE(errors[0].contains("client.server.ca_file")) << errors[0].toStdString();
        EXPECT_TRUE(errors[0].contains("refusing to connect")) << errors[0].toStdString();
        if (!caFile.empty()) EXPECT_TRUE(errors[0].contains(QString::fromStdString(caFile)));
        EXPECT_EQ(downs, 1u);
        EXPECT_EQ(ups, 0u);
        c.connectToServer(); // a retry reports again; it still never connects
        EXPECT_FALSE(started(c));
        EXPECT_EQ(errors.size(), 2);
        ASSERT_EQ(terminalFailures.count(), 2);
        EXPECT_EQ(terminalFailures.at(1).at(0).toString(), errors[0]);
        c.disconnectFromServer();
    }
    std::this_thread::sleep_for(100ms); // let a stray connect reach the acceptor if one were made
    EXPECT_EQ(accepts.load(), 0u);
}

// A loadable CA that did not sign the server certificate fails the TLS handshake:
// the session is never reported as connected.
TEST_F(SentinelStreamClientWriteTest, UnrelatedCaFailsTheHandshake) {
    const std::string other = dir.path().toStdString() + "/other-ca.pem";
    ASSERT_TRUE(writeUnrelatedCa(other));
    SentinelStreamClient c("127.0.0.1", std::to_string(acceptor.local_endpoint().port()), other);
    std::atomic<unsigned> ups{0}, errors{0};
    std::mutex errorMutex;
    QString error;
    QObject::connect(&c, &SentinelStreamClient::connected, &c, [&] { ++ups; }, Qt::DirectConnection);
    QObject::connect(&c, &SentinelStreamClient::errorOccurred, &c, [&](const QString& e) {
        std::lock_guard lock(errorMutex);
        error = e;
        ++errors;
    }, Qt::DirectConnection);
    const auto stopClient = qScopeGuard([&] { c.disconnectFromServer(); });
    c.connectToServer();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (errors == 0 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    ASSERT_EQ(errors.load(), 1u);
    {
        std::lock_guard lock(errorMutex);
        EXPECT_TRUE(error.startsWith("SSL:")) << error.toStdString();
    }
    c.disconnectFromServer();
    EXPECT_EQ(ups.load(), 0u);
    EXPECT_EQ(serverHandshakes.load(), 0u);
}

namespace {
std::mutex g_logMutex;
QStringList g_overlayLogs;
// Warnings about the retired overlay families, from any thread.
void overlayLogHandler(QtMsgType type, const QMessageLogContext&, const QString& message) {
    if (type == QtDebugMsg || type == QtInfoMsg) return;
    if (!message.contains("tpo", Qt::CaseInsensitive) && !message.contains("volume_profile") &&
        !message.contains("unhandled type")) return;
    std::lock_guard lock(g_logMutex);
    g_overlayLogs << message;
}
size_t heapInUse() {
#if defined(__APPLE__)
    malloc_statistics_t stats{};
    malloc_zone_statistics(nullptr, &stats);
    return stats.size_in_use;
#else
    return 0;
#endif
}
std::vector<std::string> oldServerOverlayFrames() {
    const auto letters = QByteArray(16, 'A').toBase64().toStdString();
    const auto bins = QByteArray(16 * 4, '\0').toBase64().toStdString();
    const nlohmann::json column{{"time_start", 1800000}, {"time_end", 3600000}, {"min_price", 100.0},
                                {"max_price", 132.0}, {"tick_size", 2.0}, {"letters", letters}};
    nlohmann::json slice{{"type", "tpo_slice"}, {"schema_version", 1}, {"symbol", "BTC-USD"},
                         {"timeframe_ms", 1800000}, {"session_type", 4}, {"grid_width", 48}, {"grid_height", 16},
                         {"format", "tpo_ascii"}, {"encoding", "base64"}};
    slice.update(column);
    const nlohmann::json chunk{{"type", "tpo_history_chunk"}, {"schema_version", 1}, {"symbol", "BTC-USD"},
                               {"timeframe_ms", 1800000}, {"session_type", 4}, {"grid_width", 48},
                               {"grid_height", 16}, {"format", "tpo_ascii"}, {"encoding", "base64"},
                               {"request_id", "tpo-1-0"}, {"columns", nlohmann::json::array({column, column})}};
    const nlohmann::json profile{{"type", "volume_profile_slice"}, {"schema_version", 1}, {"symbol", "BTC-USD"},
                                 {"session_start_ms", 0}, {"session_end_ms", 86400000}, {"grid_height", 16},
                                 {"min_price", 100.0}, {"max_price", 132.0}, {"tick_size", 2.0},
                                 {"total_volume", 9.0}, {"volume_bins", bins}};
    return {slice.dump(), chunk.dump(), profile.dump()};
}
} // namespace

// Until the server cutover an old server pushes TPO and volume-profile overlays to every
// subscriber. The client builds profiles from flow data: it drops those frames unread,
// with no warning per frame and nothing kept, and never sends an overlay request.
TEST_F(SentinelStreamClientWriteTest, OldServerTpoAndVolumeProfileFramesAreDroppedUnread) {
    pushed = oldServerOverlayFrames();
    {
        std::lock_guard lock(g_logMutex);
        g_overlayLogs.clear();
    }
    const auto previous = qInstallMessageHandler(overlayLogHandler);
    const auto restore = qScopeGuard([previous] { qInstallMessageHandler(previous); });
    auto c = client();
    std::atomic<unsigned> acks{0}, errors{0};
    QObject::connect(c.get(), &SentinelStreamClient::subscriptionAcknowledged, c.get(), [&](const QString&) { ++acks; },
                     Qt::DirectConnection);
    QObject::connect(c.get(), &SentinelStreamClient::errorOccurred, c.get(), [&](const QString&) { ++errors; },
                     Qt::DirectConnection);
    c->connectToServer();
    ASSERT_TRUE(connected(*c));
    c->subscribe("BTC-USD");
    // The ack follows the pushed frames on the same stream, so they were handled first.
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (acks == 0 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    ASSERT_GE(acks.load(), 1u);
    EXPECT_GE(c->retiredOverlayDropCount(), pushed.size());
    c->disconnectFromServer();
    EXPECT_EQ(errors.load(), 0u);

    // Many more frames keep nothing: the count grows, the heap does not.
    const auto dropped = c->retiredOverlayDropCount();
    for (const auto& frame : pushed) deliver(*c, frame); // warm any lazy state
    const size_t before = heapInUse();
    constexpr int kRounds = 10000;
    for (int i = 0; i < kRounds; ++i)
        for (const auto& frame : pushed) deliver(*c, frame);
    const size_t after = heapInUse();
    EXPECT_EQ(c->retiredOverlayDropCount(), dropped + (kRounds + 1) * pushed.size());
    EXPECT_LT(after > before ? after - before : 0, size_t(256) << 10) << "heap grew while dropping overlay frames";
    {
        std::lock_guard lock(g_logMutex);
        EXPECT_TRUE(g_overlayLogs.isEmpty()) << g_overlayLogs.join("\n").toStdString();
    }
    std::lock_guard lock(mutex);
    ASSERT_FALSE(messages.empty());
    for (const auto& message : messages) {
        const auto type = nlohmann::json::parse(message).value("type", std::string{});
        EXPECT_FALSE(type.starts_with("tpo_") || type.starts_with("volume_profile")) << message;
    }
}

TEST_F(SentinelStreamClientWriteTest, LiveTradeWirePreservesExchangeTimeAndNormalizesMakerSide) {
    auto c = client();
    Trade received{};
    int count = 0;
    QObject::connect(c.get(), &SentinelStreamClient::tradeReceived, c.get(),
                     [&](const Trade& t) { received = t; ++count; }, Qt::DirectConnection);
    nlohmann::json message{{"type","trade"},{"product_id","BTC-USD"},{"price",100.0},
        {"size",2.0},{"side","sell"},{"time","2026-10-03T12:34:56.789123Z"},{"trade_id","123"}};
    deliver(*c, message.dump());
    ASSERT_EQ(count,1);
    EXPECT_EQ(received.product_id,"BTC-USD");
    EXPECT_EQ(received.trade_id,"123");
    EXPECT_EQ(received.price,100); EXPECT_EQ(received.size,2);
    EXPECT_EQ(std::chrono::duration_cast<std::chrono::milliseconds>(received.timestamp.time_since_epoch()).count(),1791030896789LL);
    EXPECT_EQ(received.side,AggressorSide::Buy);
    message["side"]="buy";
    deliver(*c, message.dump());
    EXPECT_EQ(received.side,AggressorSide::Sell);
    message["side_basis"]="aggressor";
    deliver(*c, message.dump());
    EXPECT_EQ(received.side,AggressorSide::Buy);
    message["side"]="unknown"; message["time"]="bad";
    deliver(*c, message.dump());
    EXPECT_EQ(received.side,AggressorSide::Unknown);
    EXPECT_EQ(received.timestamp.time_since_epoch().count(),0);
}
