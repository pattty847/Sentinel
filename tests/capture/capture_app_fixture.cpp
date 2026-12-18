#include "capture/CaptureApp.hpp"
#include "marketdata/MarketDataFeeds.hpp"
#include "marketdata/rest/CoinbaseRestClient.hpp"
#include "marketdata/fixtures/coinbase_messages.hpp"
#include "marketdata/fixtures/fake_ws_transport.hpp"
#include "SentinelLogging.hpp"
#include "SentinelLogSink.hpp"
#include <QCoreApplication>
#include <QDirIterator>
#include <boost/asio/ip/tcp.hpp>
#include <algorithm>
#include <csignal>
#include <iostream>
#include <string_view>
#include <vector>

using namespace std::chrono_literals;
int main(int argc, char** argv) {
    // Tests never bind the production 127.0.0.1:8091 unless they ask for a port.
    std::vector<char*> args(argv, argv + argc);
    static char metricsFlag[] = "--metrics-port", metricsOff[] = "0";
    if (std::none_of(args.begin(), args.end(), [](const char* a) { return std::string_view(a) == "--metrics-port"; })) {
        args.push_back(metricsFlag); args.push_back(metricsOff);
    }
    args.push_back(nullptr);
    argc = int(args.size()) - 1; argv = args.data();
    sentinel::logging::installLogSink("sentinel-capture", argc, argv);
    QCoreApplication app(argc, argv);
    sentinel::capture::ApplicationDependencies dependencies;
    auto count = std::make_shared<size_t>(0);
    // SENTINEL_FIXTURE_OFFLINE (virtual clock: the retry pause never sleeps for real):
    //   N              N transient failures, then success (virtual clock)
    //   refused:N      N real REST failures (refused local port, capture's quiet fetch), then success (virtual clock)
    //   stop-permanent SIGTERM arrives during the fetch, which then returns HTTP 404 (virtual clock)
    //   permanent      HTTP 404
    //   forever        transient failures on the real 2 s pause
    const auto offline = qEnvironmentVariable("SENTINEL_FIXTURE_OFFLINE");
    const bool refused = offline.startsWith("refused:");
    const auto root = [&] {
        const auto at = std::find(args.begin(), args.end() - 1, std::string_view("--root"));
        return at + 1 < args.end() - 1 ? QString::fromLocal8Bit(at[1]) : QString();
    }();
    auto failures = std::make_shared<int>(offline == "forever" ? -1 : offline.mid(refused ? 8 : 0).toInt());
    std::shared_ptr<CoinbaseRestClient> closedRest;
    if (refused) {
        boost::asio::io_context io;
        boost::asio::ip::tcp::acceptor closed(io, {boost::asio::ip::make_address("127.0.0.1"), 0});
        const auto port = std::to_string(closed.local_endpoint().port());
        static Authenticator publicAuth("/nonexistent-sentinel-fixture-credentials");
        closedRest = std::make_shared<CoinbaseRestClient>(publicAuth, "127.0.0.1", port, std::string{}, 2s);
    }
    dependencies.fetchMetadata = [count, failures, offline, root, closedRest](auto&, const std::string& symbol) {
        if (offline == "permanent" || offline == "stop-permanent" || *failures != 0) {
            size_t segments = 0;
            for (QDirIterator files(root, {"*.rawl2"}, QDir::Files, QDirIterator::Subdirectories); files.hasNext(); files.next())
                ++segments;
            std::cout << "FIXTURE_OFFLINE_SEGMENTS " << segments << '\n' << std::flush;
            if (offline == "stop-permanent") std::raise(SIGTERM);
            if (offline == "permanent" || offline == "stop-permanent")
                return ProductMetadataResult{false, "HTTP 404 Not Found | {\"error\":\"NOT_FOUND\"}"};
            if (*failures > 0) --*failures;
            if (closedRest) return sentinel::capture::fetchCaptureMetadata(*closedRest, symbol);
            ProductMetadataResult result{false, "DNS resolve: Host not found (authoritative) [asio.netdb:1]"};
            result.transient = true;
            return result;
        }
        ++*count;
        return ProductMetadataResult{true, {}, "0.01", "0.00000001",
            {{"product_id", symbol}, {"quote_increment", "0.01"}, {"base_increment", "0.00000001"}},
            "/api/v3/brokerage/market/products/" + symbol};
    };
    if (offline.toInt() > 0 || refused || offline == "stop-permanent") {
        auto virtualNow = std::make_shared<std::chrono::steady_clock::time_point>();
        dependencies.now = [virtualNow] { return *virtualNow; };
        dependencies.pause = [virtualNow](std::chrono::milliseconds interval) { *virtualNow += interval; };
    }
    const bool uneven = qEnvironmentVariableIsSet("SENTINEL_FIXTURE_UNEVEN");
    dependencies.makeFeeds = [count, uneven](auto& auth, const auto& config) {
        MarketDataFeeds::Options options;
        options.jitter = [] { return 0ms; };
        options.reconnect.initialDelay = 100ms;
        auto ready = std::make_shared<size_t>(0);
        options.transportFactory = [count, ready, uneven](const std::string& product, auto& io, auto&) {
            std::cout << "FIXTURE_ENGINE\n" << std::flush;
            auto state = std::make_shared<fixtures::WsScenario>();
            state->onAttempt = [](auto& transport, int attempt) {
                if (attempt == 2) transport.fail(); else transport.up();
            };
            state->onFrame = [](size_t sends, int attempt) {
                if (sends < size_t(attempt > 2 ? attempt - 1 : attempt) * 3) std::cout << "FIXTURE_EARLY_FRAME\n" << std::flush;
            };
            state->onSend = [product, count, ready, uneven, weak = std::weak_ptr(state)](auto& transport, size_t sends) {
                if (sends % 3) return;
                if (uneven && product == "ETH-USD" && sends == 3) {
                    transport.down(); // established but empty connection must be audited
                    return;
                }
                // Coinbase's order on every recorded connection: the snapshot at
                // 0, then the subscription acks (an ack first would be an
                // unanchored start, which the live engine reconnects for).
                auto snapshot = fixtures::coinbaseL2Snapshot(product, {{100, 1}}, {{101, 2}});
                snapshot["sequence_num"] = 0;
                transport.frame(" \n" + snapshot.dump(2) + "\t");
                auto ack = fixtures::coinbaseSubscriptionAck({product});
                ack["sequence_num"] = 1;
                transport.frame(ack.dump());
                auto trade = nlohmann::json::parse(R"({"channel":"market_trades","sequence_num":2,
                    "timestamp":"2026-09-29T00:00:00Z","events":[{"type":"update","trades":[{
                    "product_id":"BTC-USD","price":"100.01","size":"0.00000001","side":"BUY",
                    "trade_id":"1","time":"2026-09-29T00:00:00Z"}]}]})");
                trade["events"][0]["trades"][0]["product_id"] = product;
                trade["events"][0]["trades"][0]["trade_id"] = std::to_string(uneven && product == "BTC-USD" && sends == 6 ? 4 : sends / 3);
                transport.frame(trade.dump());
                const size_t connections = uneven ? (product == "ETH-USD" ? 3 : 2) : 2;
                if (sends / 3 < connections) transport.down();
                else {
                    transport.heartbeats(500ms, 3);
                    if (auto s = weak.lock()) {
                        std::lock_guard lock(s->mutex);
                        std::cout << "FIXTURE_SENDS " << nlohmann::json(s->sends).dump() << '\n';
                    }
                    if (++*ready == *count) std::cout << "FIXTURE_READY\n" << std::flush;
                }
            };
            return std::make_unique<fixtures::FakeWsTransport>(io, state);
        };
        return std::make_unique<MarketDataFeeds>(auth, config, std::move(options));
    };
    try {
        const int result = sentinel::capture::runApplication(app, dependencies);
        sentinel::logging::flushLogSink(); return result;
    } catch (const std::exception& e) { sLog_Error("Capture fixture failed: " << e.what()); return 1; }
}
