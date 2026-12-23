#pragma once
// Canonical Coinbase flow admission. A tape lives for one bounded replay, and
// no accepted trade list goes into an index or a day file.
#include "FlowBarBuilder.hpp"
#include "FlowChunk.hpp"
#include "FlowScales.hpp"
#include "TradeFill.hpp"
#include <nlohmann/json_fwd.hpp>
#include <set>
#include <unordered_map>

namespace sentinel::flow::admission {
using fill::Execution;
using fill::Gap;
using fill::Pin;
using chunks::Status;
constexpr int64_t Minute = 60'000, Hour = 60 * Minute, Day = 24 * Hour;
constexpr uint64_t AllMinutes = (uint64_t{1} << 60) - 1;

std::optional<uint64_t> numericId(std::string_view);
bool reset(uint64_t highest, uint64_t candidate);
bool inverted(const Execution& a, const Execution& b);
bool endpointTimingOnly(const Execution& ws, uint32_t ns, const fill::Entry&);
bool timingOnly(const Execution& ws, uint32_t ns, const Execution& rest, uint32_t restNs);
Execution execution(uint64_t id, const flow::Trade& t);
flow::Trade trade(const Execution&);
flow::Trade trade(const ::Trade&);

// Exceptional observations against sparse REST evidence. A match in an
// independent hour scan still has to agree with earlier WS copies.
enum class Difference { Accepted, Late, Timing, Duplicate, IdAnomaly, EndpointTiming, LateEndpointTiming, LateExact };
struct Conflict {
    uint64_t id;
    int64_t minute, other;
    Difference kind;
    auto operator<=>(const Conflict&) const = default;
};
struct Observation {
    Execution fields;
    uint32_t ns;
    bool operator==(const Observation&) const = default;
};

// A receiving hour records the accepting hours that were checked, even
// when every late copy agreed. Only actual conflicts need an individual ID.
struct DuplicateCheck {
    std::vector<std::pair<int64_t, uint64_t>> sources;
    std::vector<Conflict> differences;
    bool operator==(const DuplicateCheck&) const = default;
};
using DuplicateChecks = std::map<int64_t, DuplicateCheck>;

// The index holds two accepted bounds and the jumps between runs, plus
// exceptional observations. Sealed source identities bind it to RAWL2.
struct Evidence {
    uint64_t prefix = 0;
    std::optional<Execution> first, last;
    std::vector<Gap> gaps;
    std::vector<Conflict> conflicts;
    std::optional<std::pair<uint64_t, uint64_t>> lateRange;
    std::optional<std::pair<uint64_t, uint64_t>> uncheckedRange;
    std::vector<uint32_t> fractions; // first, last, then both ends of each jump
    uint64_t losses = 0, unrecorded = 0;
    uint32_t late = 0, rejected = 0, regressions = 0;
    uint32_t endpointTimingDifferences = 0;
    bool contains(uint64_t id) const;
    std::optional<Observation> bound(uint64_t id) const;
    bool operator==(const Evidence&) const = default;
};

struct Plan {
    std::optional<Execution> before, after;
    std::vector<Pin> pins, damaged;
    std::vector<std::pair<uint64_t, uint64_t>> suppressed; // repeated accepted runs in a later hour
    std::vector<uint64_t> fills; // transient references to the sparse catalog
    DuplicateCheck duplicates;
    std::vector<std::pair<int64_t, uint64_t>> observers;
    uint64_t losses = 0, unrecorded = 0;
    uint32_t timingDifferences = 0;
    uint32_t fillRejected = 0;
    uint64_t rejectedMinutes = 0;
    uint64_t identity = 0, payload = 0;
    Status status(int slot) const;
    void seal(const Evidence&);
    bool operator==(const Plan&) const = default;
};
struct State {
    std::shared_ptr<const fill::Index> catalog;
    std::map<int64_t, Evidence> hours;
    std::map<int64_t, Plan> plans;
    std::vector<Pin> damaged;
    std::vector<Gap> open;
    // For retained seconds, the last minute touched by durable REST evidence
    // in each hour. Include withdrawals until a restart clears provisional RAM.
    std::map<int64_t, int64_t> replayThrough;
    int64_t replayEnd(int64_t from, int64_t to) const;
    uint32_t sealWindowMs = 300'000;
    uint64_t revision = 1;
    bool unavailable = false; // a checked input changed before publication
    // Resolve global identity once, before composing or publishing any day.
    DuplicateChecks duplicateTargets() const;
    void resolve(const std::string& symbol, DuplicateChecks checks = {});
};

struct Tape {
    std::vector<flow::Trade> executions; // ascending numeric execution id
    std::array<Status, 60> coverage;
    uint64_t revision = 0;
    uint32_t rejected = 0;
};

class Collector {
public:
    Collector(int64_t hour, const FlowScales&, const fill::Index&);
    void observe(const ::Trade&, int64_t watermark, uint32_t sealWindowMs, bool duplicate,
                 std::vector<flow::Trade>* excluded = nullptr);
    Evidence bounds(const std::string& symbol);
    Tape admit(const Plan&, uint64_t revision);
    const auto& accepted() const { return accepted_; }
    std::optional<Observation> original(uint64_t id) const;
    std::vector<Observation> takeLateCopies() { return std::move(lateCopies_); }
private:
    struct Seen { Execution fields; uint32_t ns; bool accepted = false, checked = false; };
    int64_t hour_;
    const fill::Index& catalog_;
    FlowBarBuilder validator_;
    std::unordered_map<uint64_t, Seen> seen_;
    std::vector<flow::Trade> accepted_;
    std::vector<Observation> lateCopies_;
    Evidence evidence_;
    void lose(int64_t ms);
};

struct Saved {
    Evidence evidence;
    Plan plan;
};
using DayIndex = std::map<int64_t, Saved>;
// Only the disposable locator uses this duplicate proof. A damaged idgaps
// document must not allow forgetting a pin and asking for a replacement.
nlohmann::json locatorPins(const DayIndex&, int64_t day);
std::vector<Pin> readLocatorPins(const std::string& symbol, const nlohmann::json&);
std::string encodeDay(const std::string& symbol, int64_t day, uint64_t rule, const DayIndex&);
DayIndex decodeDay(const std::string& symbol, int64_t day, uint64_t rule, std::span<const uint8_t>);
} // namespace sentinel::flow::admission
