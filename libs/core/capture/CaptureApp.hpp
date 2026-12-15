#pragma once
#include <chrono>
#include <functional>
#include <memory>
#include <string>

class QCoreApplication;
class Authenticator;
class CoinbaseRestClient;
class MarketDataFeeds;
struct ProductMetadataResult;
struct ServerMdcConfig;

namespace sentinel::capture {
// Offline integration tests replace external services while running the same
// command parsing, ingest observer, signal handling, queue and shutdown path.
// Empty hooks use the production REST client and engine; no test CLI switches.
struct ApplicationDependencies {
    std::function<ProductMetadataResult(CoinbaseRestClient&, const std::string&)> fetchMetadata;
    std::function<std::unique_ptr<MarketDataFeeds>(Authenticator&, const ServerMdcConfig&)> makeFeeds;
    // Startup network wait: a test clock and pause, so no test sleeps for real.
    // The empty pause sleeps and returns early on SIGTERM/SIGINT.
    std::function<std::chrono::steady_clock::time_point()> now;
    std::function<void(std::chrono::milliseconds)> pause;
};

// The production metadata fetch. Its REST failure warning is off: fetchWhenOnline
// owns retry diagnostics (first failure, once a minute, success).
ProductMetadataResult fetchCaptureMetadata(CoinbaseRestClient& rest, const std::string& symbol);

int runApplication(QCoreApplication& application);
int runApplication(QCoreApplication& application, const ApplicationDependencies& dependencies);
} // namespace sentinel::capture
