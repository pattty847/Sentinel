#pragma once

#include "LiveExecutionFeed.hpp"
#include "marketdata/model/TradeData.h"
#include "protocol/TradeHistoryWire.hpp"
#include <string_view>

// Confined to the feed's worker. No upstream object, timer or I/O. Each apply
// consumes at most one decoded page and one bounded batch of live trades.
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
public:
    struct Reply {
        std::shared_ptr<const Page> page;
        bool timedOut = false;
        std::string error;
    };
    struct Batch {
        quint64 lease = 0, generation = 0;
        uint32_t ticks = 0;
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
        Feed::Change change;
        std::optional<Request> request;
    };
    Output apply(const Batch&);
    static bool validViewport(Range);
    static bool safeId(uint64_t);

private:
    enum class Purpose { Older, Join, Repair };
    struct Job {
        Window window;
        Purpose purpose;
        unsigned retries = 0;
    };

    void beginDemand(const Batch&, bool selection);
    void readReply(const Reply&);
    void readRows(const Page&);
    void readLive(const std::vector<Trade>&);
    std::optional<Fill> normalize(std::string_view id, int64_t ms, double price, double size,
                                  AggressorSide side, uint32_t count);
    void merge(const Fill&, bool live);
    void checkOverlap(size_t from);
    void unavailable(Problem, History = History::Partial);

    void plan(int64_t now);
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
};
