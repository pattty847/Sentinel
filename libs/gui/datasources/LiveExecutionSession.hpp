#pragma once

#include "LiveExecutionFeed.hpp"
#include "marketdata/model/TradeData.h"
#include "protocol/TradeHistoryWire.hpp"
#include <map>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

// Confined to the feed's worker. No upstream object, timer or I/O. Each apply
// consumes at most one decoded page and one bounded batch of live trades.
//
// A volume selection projects the same store through ExecutionVolumeGroups and
// never uses a tick count. Its proof is the union of the time intervals that
// validated complete or partial replies of the current generation attest. The
// last-page diagnostic, a building or refused reply, a live pair, an empty
// interval and the clock prove nothing. The clock only decides whether the
// newest live fill is still in the current hour, and that hour never moves back.
class LiveExecutionSession {
    using Feed = LiveExecutionFeed;
    using Store = sentinel::marketdata::ExecutionRunStore;
    using Fill = sentinel::marketdata::ExecutionFill;
    using Range = Feed::IdRange;
    using Window = Feed::Window;
    using History = Feed::History;
    using Stream = Feed::Stream;
    using Problem = Feed::Problem;
    using Page = protocol::tradewire::Page;
    using Groups = sentinel::marketdata::ExecutionVolumeGroups;
    using Mode = Feed::Mode;
public:
    struct Reply {
        std::shared_ptr<const Page> page;
        bool timedOut = false;
        std::string error;
    };
    struct Batch {
        quint64 lease = 0, generation = 0;
        Feed::Selection selection;
        int64_t utcMs = 0;
        std::optional<Range> detached;
        std::vector<Trade> trades;
        std::optional<Reply> reply;
    };
    struct Request {
        Window window;
        int delayMs = 0;
    };
    struct Output {
        Feed::Change change;       // a tick selection
        Feed::VolumeChange volume; // a volume selection
        std::optional<Request> request;
    };
    Output apply(const Batch&);
    static bool validViewport(Range);
    static bool safeId(uint64_t);

private:
    enum class Purpose { Older, Join, Repair, Bridge };
    struct Job {
        Window window;
        Purpose purpose;
        unsigned retries = 0;
        uint64_t key = 0; // Bridge: the first id of the hour whose origin it serves
    };
    struct Shown {
        uint32_t first = 0, end = 0, groups = 0; // delivered [first, end) of groups
        bool cropped() const { return first > 0 || end < groups; }
        bool operator==(const Shown&) const = default;
    };

    void beginDemand(const Batch&, bool selection);
    void readReply(const Reply&);
    void readRows(const Page&);
    void readLive(const std::vector<Trade>&);
    std::optional<Fill> normalize(std::string_view id, int64_t ms, double price, double size,
                                  AggressorSide side, uint32_t count);
    Store::Result merge(const Fill&, bool live);
    void checkOverlap(size_t from);
    void unavailable(Problem, History = History::Partial);

    void plan(int64_t now);
    bool planRepair();
    void describe();
    void retire(std::vector<Range>& evicted);

    bool volume() const { return selection_.mode == Mode::Volume; }
    void enterVolume();
    void leaveVolume();
    void attest(const Page&);
    void volumeReply(const Job&, const Page&);
    void applyEvidence(int64_t utcMs);
    void report(std::span<const Fill> inserted, std::optional<uint64_t> edge);
    void lose();
    void planVolume(int64_t now);
    bool wantOlder() const;
    std::optional<int64_t> chainFloor() const;
    std::optional<Window> uncovered(Window) const;
    std::optional<Job> bridge();
    unsigned failures(uint64_t key) const;
    Range volumeTarget() const;
    void projectVolume(const Feed::Status& previous, bool reset);
    void show(const sentinel::marketdata::VolumeHour&, Shown, uint32_t changedFrom, bool fresh);
    size_t groupsBelow(const std::vector<std::pair<sentinel::marketdata::VolumeHour, Shown>>&, uint64_t id,
                       bool byLast) const;
    void request(Job, int delayMs = 0, bool split = false);
    void refuse(Job, const std::string& reason);
    void retry(Job, History);
    void finish(History);
    Range target() const;
    std::optional<uint64_t> olderAnchor() const;
    std::optional<Window> repairWindow(Range);
    void project(const Feed::Status& previous);
    void mark(uint64_t id);

    Store store_;
    Store::Session token_{};
    // Only the endpoints of nonempty 1000-id blocks. The store owns all rows,
    // including quarantine. Retuning visits at most 250 * 100 actual buckets.
    std::map<uint64_t, Range> blocks_;
    std::vector<Range> evictions_, repairAttempts_;
    std::vector<Fill> unverified_;
    std::optional<uint64_t> liveHigh_;
    bool joined_ = false;
    quint64 generation_ = 0;
    uint32_t ticks_ = 0;
    Feed::Selection selection_;
    Feed::Status status_;

    std::optional<Job> pending_;
    std::vector<Job> splits_;
    std::optional<int64_t> cursor_;
    int64_t floor_ = 0;
    unsigned emptyPages_ = 0, joins_ = 0, repairs_ = 0;
    bool initial_ = false, ended_ = false, inspectGaps_ = false;
    std::optional<Range> repairIds_, repairScope_;

    Output output_;
    std::vector<uint64_t> dirty_;

    // Volume only, rebuilt for every volume selection and dropped for ticks.
    // The helper and every span handed to it stay on this thread.
    std::unique_ptr<Groups> groups_;
    std::vector<Fill> inserted_;
    std::vector<uint64_t> withdrawn_;
    std::vector<Range> lost_;
    std::vector<Groups::TimeRange> covered_;
    std::map<int64_t, int64_t> cover_; // the attested union, as the helper merges it
    std::map<int64_t, Shown> shown_;   // what the consumer holds, per hour
    std::vector<Groups::HourChange> touched_;
    std::optional<int64_t> anchorMs_, olderTried_, topHour_;
    Feed::VolumeStatus volume_, shownVolume_;
    mutable Feed::VolumeWork work_; // tickKeys is counted from const tick helpers
    size_t croppedHours_ = 0;
    bool pageProof_ = false, coverChanged_ = false, olderOff_ = false, newHour_ = false;
    // Lease-bound, so that a reselection or a clock jump buys nothing.
    std::vector<std::pair<uint64_t, unsigned>> bridges_; // failed proofs by the hour's first id
    int64_t clockHour_ = -1, newHourEnd_ = 0;
};
