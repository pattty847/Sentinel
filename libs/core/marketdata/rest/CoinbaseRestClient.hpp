#pragma once
#include <string>
#include <vector>
#include <optional>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <condition_variable>
#include <memory>
#include <tuple>
#include <nlohmann/json.hpp>
#include "../../servermodel/TimeframeAggregator.hpp"
#include "../auth/Authenticator.hpp"

struct CandleFetchResult {
    bool ok = false;
    std::string error;
    std::vector<OHLCVBar> candles;
};

// Server-owned, bounded cache. A null bucket records a successfully fetched
// settled empty interval, not an error. Identical in-flight ranges share their
// result; cache hits never wait for provider I/O. Not used on GUI/render threads.
class CandleHistoryCache {
public:
    using Fetch = std::function<CandleFetchResult(int64_t, int64_t, const std::string&)>;
    using Cancel = std::function<bool()>;
    static constexpr size_t kMaxSeries = 16;
    static constexpr size_t kMaxBucketsPerSeries = 8192;
    CandleFetchResult fetch(const std::string& product, int64_t timeframeSec,
                            int64_t startSec, int64_t endSec, int64_t nowSec,
                            const Fetch& fetcher, const Cancel& cancelled = {});
    static int64_t sourceSeconds(int64_t timeframeSec);

private:
    struct Series {
        uint64_t used = 0;
        std::map<int64_t, std::optional<OHLCVBar>> buckets;
    };
    struct Flight {
        bool done = false;
        CandleFetchResult result;
        std::condition_variable ready;
    };
    using FlightKey = std::tuple<std::string, int64_t, int64_t, int64_t>;
    std::map<FlightKey, std::shared_ptr<Flight>> m_flights;
    std::mutex m_mutex;
    uint64_t m_use = 0;
    std::map<std::pair<std::string, int64_t>, Series> m_series;
};

struct ProductMetadataResult {
    bool ok = false;
    std::string error;
    std::string quoteIncrement;
    std::string baseIncrement;
    nlohmann::json metadata;
    std::string sourcePath;
    // Failed with no HTTP answer (DNS, connect, TLS, deadline) or with HTTP 5xx:
    // a later retry can succeed. HTTP 4xx and invalid bodies are permanent.
    bool transient = false;
};

struct CoinbaseTradePage {
    static constexpr size_t maxBytes = 512 * 1024;
    unsigned status = 0;
    std::string body;
    std::string cbAfter;
    std::string error;
};

class CoinbaseRestClient {
public:
    static constexpr auto exchangeHost = "api.exchange.coinbase.com";
    // Public-only client. Does not construct an Authenticator or look for a key.
    explicit CoinbaseRestClient(std::string host,
                                std::string port = "443",
                                std::string sslCaBundle = {},
                                std::chrono::milliseconds requestTimeout = std::chrono::seconds(10));
    explicit CoinbaseRestClient(Authenticator& auth,
                                std::string host = "api.coinbase.com",
                                std::string port = "443",
                                std::string sslCaBundle = {},
                                std::chrono::milliseconds requestTimeout = std::chrono::seconds(10));

    // Public Exchange endpoint. Never signs a request, even on a keyed client.
    CoinbaseTradePage fetchExchangeTrades(const std::string& productId, uint64_t after, unsigned limit) const;

    CandleFetchResult fetchProductCandles(const std::string& productId,
                                          int64_t startSec,
                                          int64_t endSec,
                                          const std::string& granularity,
                                          int limit) const;

    // logFailures=false: the caller owns failure diagnostics (capture's startup
    // retry logs its own throttled lines); the error text is still returned.
    ProductMetadataResult fetchProductMetadata(const std::string& productId, bool logFailures = true) const;

    // Half-open range; only buckets already closed when the request starts.
    CandleFetchResult fetchClosedCandleHistory(const std::string& productId,
                                               int64_t timeframeSec,
                                               int64_t startSec, int64_t endSec,
                                               const CandleHistoryCache::Cancel& cancelled = {}) const;

    static std::optional<std::string> granularityFromSeconds(int64_t timeframeSec);

private:
    struct JsonResult {
        bool ok = false;
        std::string error;
        nlohmann::json body;
        std::string sourcePath;
        bool transient = false;
    };
    JsonResult requestJson(const std::string& publicPath, const std::string& privatePath,
                           const std::string& query, const char* label, bool logFailures = true,
                           CoinbaseTradePage* page = nullptr) const;
    const Authenticator* m_auth = nullptr;
    std::string m_host;
    std::string m_port;
    std::string m_sslCaBundle;
    // One total budget, including DNS and authenticated/public fallback.
    std::chrono::milliseconds m_requestTimeout;
    mutable CandleHistoryCache m_history;
    // Serialize only miss start times, never cache hits or HTTP completion.
    mutable std::mutex m_historyRequestMutex;
    mutable std::chrono::steady_clock::time_point m_nextHistoryRequest{};
};
