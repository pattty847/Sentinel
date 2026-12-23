#pragma once

#include "FlowBar.hpp"
#include "marketdata/rest/CoinbaseRestClient.hpp"
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <memory>
#include <span>
#include <stop_token>

namespace sentinel::flow::fill {

struct Execution {
    uint64_t id = 0;
    int64_t ms = 0;
    double price = 0, size = 0;
    Side aggressor = Side::Unknown;
    bool operator==(const Execution&) const = default;
};

struct Gap {
    std::string product;
    Execution a, b; // Exclusive bounds, always evidence only.
    bool operator==(const Gap&) const = default;
};

struct Request {
    std::string product;
    uint64_t after;
    unsigned limit;
    bool operator==(const Request&) const = default;
};

struct Page {
    Request request;
    int64_t fetchedMs;
    CoinbaseTradePage reply;
};

struct Pin {
    std::string product;
    uint64_t a, b, revision;
    std::string manifestSha256;
    bool operator==(const Pin&) const = default;
};

struct Interval { uint64_t first, last; }; // Inclusive, never includes UINT64_MAX.

struct Observation {
    Interval missing;
    int64_t observedMs;
    Pin first;
};

struct Entry {
    // Keep every distinct payload for conflict reporting, including both minutes.
    // An endpoint can corroborate or conflict with a fill but cannot supply one.
    std::vector<Execution> values;
    bool backfilled = false;
    // Recovered from raw response pages, never written to the derived rows.
    std::optional<uint32_t> subMsNs;
    bool timeConflict = false;
    bool conflict() const { return values.size() > 1 || timeConflict; }
};

struct Index {
    std::string product;
    std::vector<Pin> pins;
    std::map<uint64_t, Entry> ids;
    // Raw evidence can overlap later fills. Use gone(id) for the resolution.
    std::vector<Interval> goneRanges;
    std::vector<Observation> firstObservations;
    bool gone(uint64_t id) const;
    std::vector<Pin> dependencies(uint64_t a, uint64_t b) const;
};

enum class Source { Exchange, Fixture };

// A read builds a fresh per-product snapshot. Failing any required pin throws,
// even when a different valid revision is available.
Index read(const std::filesystem::path& root, const std::string& product,
           std::span<const Pin> required = {}, Source source = Source::Exchange);
// Immutable inputs: cheap directory/file witnesses for an already validated
// snapshot. A change always goes back through read and pin validation.
using Inventory = std::map<std::string, std::tuple<uintmax_t, std::filesystem::file_time_type, int64_t, int64_t>>;
Inventory inventory(const std::filesystem::path& root, const std::string& product);
void verifyPin(const std::filesystem::path&, const Pin&, Source);

struct Result {
    Gap gap;
    uint64_t filled = 0, gone = 0, open = 0;
    size_t pages = 0, requests = 0;
    std::string error;
};

// For offline validation only. An injected transport can never publish Exchange
// inputs. The clock and wait hook allow deterministic, interruptible replay.
struct Fixture {
    std::function<CoinbaseTradePage(const Request&)> fetch;
    std::function<int64_t()> nowMs;
    std::function<void(std::chrono::milliseconds, std::stop_token)> wait;
    // An archive timestamp, independent of a simulated retry queue clock.
    std::function<int64_t()> observedMs;
};

// Blocking worker entry points. Call from a background thread. One writer per
// root, with an interruptible retry queue and a shared public request budget.
// A subsequent pass can submit the same gaps, including after a restart.
std::vector<Result> backfill(const std::filesystem::path& root, std::span<const Gap> gaps,
                             std::stop_token stop = {});
std::vector<Result> replay(const std::filesystem::path& root, std::span<const Gap> gaps,
                           const Fixture& fixture, std::stop_token stop = {});

// Server-owned writer. Construction is explicit and starts no requests until a
// genuine bounded gap is submitted. Exit cancels retry waits, then joins.
class Service {
public:
    using Published = std::function<void(const std::string&)>;
    using Failure = std::function<void(const std::string&, std::string_view)>;
    struct PublicExchange {};
    Service(std::filesystem::path root, PublicExchange, Published, Failure);
    Service(std::filesystem::path root, Fixture test, Published, Failure);
    ~Service();
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;
    void submit(std::span<const Gap> gaps);
    void stop();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sentinel::flow::fill
