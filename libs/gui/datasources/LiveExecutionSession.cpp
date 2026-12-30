#include "LiveExecutionSession.hpp"
#include "models/ChartInstrument.hpp"
#include "profile/ProfileTicks.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <utility>

namespace {
namespace wire = protocol::SentinelProtocol;
using Range = LiveExecutionFeed::IdRange;
using Window = LiveExecutionFeed::Window;
constexpr int64_t Hint = 3 * 60'000;
constexpr int64_t Hour = wire::kTradeHistoryMaxWindowMs;
constexpr int64_t MaxTime = INT64_MAX - 60'000;
constexpr uint64_t Block = 1000;
constexpr size_t RangeLimit = sentinel::marketdata::ExecutionRunStore::MaxRecords / Block;
constexpr uint64_t Closed = 208;
constexpr unsigned Retries = 2;
constexpr int backoff(unsigned attempt) { return attempt == 0 ? 250 : 1000; }

int64_t units(double value, int64_t scale) {
    // The decoded double must be the representation of exactly one grid
    // value. In particular, multiplication alone may put a cent just below
    // an integer. Reject ambiguity and overflow before converting to int64.
    const double scaled = value * double(scale);
    if (!std::isfinite(scaled) || scaled <= 0 || scaled >= 0x1p53) return 0;
    const auto n = std::llround(scaled);
    if (double(n) / scale != value || double(n - 1) / scale == value || double(n + 1) / scale == value)
        return 0;
    return n;
}

void expand(std::optional<Range>& range, Range next) {
    if (!range) range = next;
    else {
        range->first = std::min(range->first, next.first);
        range->last = std::max(range->last, next.last);
    }
}

void coalesce(std::vector<Range>& ranges) {
    std::sort(ranges.begin(), ranges.end(), [](Range a, Range b) { return a.first < b.first; });
    size_t n = 0;
    for (const auto r : ranges) {
        if (n && r.first <= ranges[n - 1].last + 1)
            ranges[n - 1].last = std::max(ranges[n - 1].last, r.last);
        else ranges[n++] = r;
    }
    ranges.resize(n);
}
} // namespace

bool LiveExecutionSession::safeId(uint64_t id) {
    // Even the exclusive end of its widest slot and a full chart of padding
    // must have exact integral axis positions in a double. Check before multiplying.
    constexpr uint64_t unitsPerBlock = Block * instrument::unitsPerExecution;
    constexpr uint64_t limit = (uint64_t{1} << 53) / unitsPerBlock - 48'000;
    return id / Block < limit;
}

bool LiveExecutionSession::validViewport(Range range) {
    return range.first <= range.last && safeId(range.last) &&
        range.last / Block - range.first / Block < Feed::MaxPinnedBlocks;
}

std::optional<LiveExecutionSession::Fill> LiveExecutionSession::normalize(
    std::string_view text, int64_t ms, double price, double size, AggressorSide side, uint32_t count) {
    using sentinel::flow::Side;
    if (text.empty() || (text.size() > 1 && text.front() == '0')) return {};
    uint64_t id = 0;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, id);
    if (parsed.ptr != end) return {};
    if (parsed.ec == std::errc::result_out_of_range || !safeId(id)) {
        unavailable(Problem::UnsafePosition);
        return {};
    }
    if (parsed.ec != std::errc{} || ms <= 0 || ms >= MaxTime || count != 1) return {};
    // Both DTOs already carry the aggressor. Their enum values differ from flow::Side.
    Side aggressor;
    switch (side) {
    case AggressorSide::Buy: aggressor = Side::Buy; break;
    case AggressorSide::Sell: aggressor = Side::Sell; break;
    default: return {};
    }
    static const auto btc = sentinel::profile::productGrid("BTC-USD").value();
    const auto cents = units(price, btc.priceScale), sats = units(size, btc.baseScale);
    if (!cents || !sats) return {};
    return Fill{id, ms, cents, sats, aggressor, 1};
}

void LiveExecutionSession::mark(uint64_t id) {
    const auto key = id / ticks_;
    if (dirty_.empty() || dirty_.back() != key) dirty_.push_back(key);
}

void LiveExecutionSession::merge(const Fill& fill, bool live) {
    const auto before = store_.latestId(token_);
    const auto update = store_.insert(token_, fill);
    if (update.result == Store::Result::Invalid || update.result == Store::Result::Overflow) {
        ++status_.rejected;
        status_.uncertain = true;
        return;
    }
    if (live && (update.result == Store::Result::Duplicate || update.result == Store::Result::Inserted))
        liveHigh_ = std::max(liveHigh_.value_or(0), fill.id);
    if (!update.changed()) return;
    if (update.result == Store::Result::Conflict) status_.uncertain = true;

    // Future UTC volume projection starts here: invalidate the affected UTC
    // input on inserts, withdrawals and eviction. Read agreeing fills from
    // store_.find(token_, id); numeric ids do not establish an execution rank.
    if (update.evicted) {
        blocks_.erase(update.evicted->first / Block);
        output_.change.evicted.push_back(*update.evicted);
    }
    auto& block = blocks_.try_emplace(fill.id / Block, Range{fill.id, fill.id}).first->second;
    block.first = std::min(block.first, fill.id);
    block.last = std::max(block.last, fill.id);
    mark(fill.id);
    if (before && fill.id > *before) {
        if (*before / ticks_ != fill.id / ticks_) mark(*before);
        if (live && fill.id > *before + 1)
            expand(repairIds_, {*before + 1, fill.id - 1});
    }
}

void LiveExecutionSession::checkOverlap(size_t from) {
    bool agreed = false;
    for (size_t i = from; i < unverified_.size(); ++i) {
        const auto& fill = unverified_[i];
        if (const auto known = store_.find(token_, fill.id)) {
            if (*known != fill) {
                merge(fill, false); // quarantine the conflicting history identity
                unavailable(Problem::ConflictingOverlap);
                return;
            }
            agreed = true;
        }
    }
    if (!agreed) return;
    joined_ = true;
    for (const auto& fill : unverified_) merge(fill, true);
    unverified_.clear();
}

void LiveExecutionSession::readLive(const std::vector<Trade>& trades) {
    const size_t first = unverified_.size();
    for (const auto& trade : trades) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            trade.timestamp.time_since_epoch()).count();
        const auto fill = normalize(trade.trade_id, ms, trade.price, trade.size, trade.side, 1);
        if (!fill) {
            if (status_.stream == Stream::Unavailable) return;
            ++status_.rejected;
            status_.uncertain = true;
        } else if (joined_) {
            merge(*fill, true);
        } else if (unverified_.size() == 2 * Feed::MaxBatch) {
            unavailable(Problem::Pressure);
            return;
        } else unverified_.push_back(*fill);
    }
    if (!joined_) checkOverlap(first);
}

void LiveExecutionSession::readRows(const Page& page) {
    const auto rejected = status_.rejected;
    int64_t last = page.startMs;
    for (const auto& row : page.rows) {
        if (row.exchangeMs < last || row.exchangeMs >= page.endMs ||
            row.id.size() > wire::kTradeHistoryMaxIdBytes) {
            ++status_.rejected;
            continue;
        }
        last = row.exchangeMs;
        if (auto fill = normalize(row.id, row.exchangeMs, row.price, row.size, row.side, row.count))
            merge(*fill, false);
        else if (status_.stream == Stream::Unavailable) return;
        else ++status_.rejected;
    }
    // A partial page can contain sound individual executions outside its
    // certified interval. Never turn malformed rows into evidence of coverage.
    if (status_.rejected == rejected && page.coveredFromMs < page.coveredToMs)
        status_.coverage = Window{page.coveredFromMs, page.coveredToMs};
    if (!status_.coverage || page.status != "complete" ||
        page.coveredFromMs != page.startMs || page.coveredToMs != page.endMs)
        status_.uncertain = true;
    if (!joined_) checkOverlap(0);
}

void LiveExecutionSession::finish(History why) {
    ended_ = true;
    status_.history = why;
    status_.uncertain = true;
    pending_.reset();
    splits_.clear();
    output_.request.reset();
}

void LiveExecutionSession::unavailable(Problem why, History history) {
    status_.stream = Stream::Unavailable;
    status_.problem = why;
    finish(history);
    unverified_.clear();
}

void LiveExecutionSession::request(Job job, int delayMs, bool split) {
    if (status_.requests == Feed::MaxRequests) return finish(History::Exhausted);
    // Disjoint split children partition an attempt. Busy retries still count.
    if (!split && job.purpose == Purpose::Repair) {
        if (!repairScope_ || repairs_ >= Retries || repairAttempts_.size() == RangeLimit)
            return finish(History::Exhausted);
        ++repairs_;
        repairAttempts_.push_back(*repairScope_);
    }
    if (!split && job.purpose == Purpose::Join) {
        if (joins_ >= Retries) return unavailable(Problem::NoOverlap);
        ++joins_;
    }
    ++status_.requests;
    pending_ = job;
    output_.request = Request{job.window, delayMs};
    status_.history = History::Loading;
}

void LiveExecutionSession::retry(Job job, History state) {
    if (job.retries == Retries) return finish(History::Exhausted);
    const int delay = backoff(job.retries++);
    request(job, delay);
    if (pending_) status_.history = state;
}

void LiveExecutionSession::refuse(Job job, const std::string& reason) {
    if (reason == "busy") return retry(job, History::Busy);
    const auto [from, to] = job.window;
    if (to - from <= 1 || (reason != "trade history exceeds 100000 trades" &&
                           reason != "trade history frame exceeds 48 MiB cap"))
        return finish(History::Refused);
    // Each half is strictly smaller. A whole millisecond always belongs to
    // exactly one child. Depth-first, newest first, at most ceil(log2(1h)) siblings.
    const int64_t mid = from + (to - from) / 2;
    splits_.push_back({{from, mid}, job.purpose});
    request({{mid, to}, job.purpose}, 0, true);
}

void LiveExecutionSession::readReply(const Reply& reply) {
    if (!pending_) return;
    const auto job = *pending_;
    pending_.reset();
    status_.coverage.reset();
    status_.pageStatus.clear();
    status_.reason = reply.error;
    if (!reply.page) return finish(reply.timedOut ? History::TimedOut : History::Failed);
    const auto& page = *reply.page;
    if (page.symbol != "BTC-USD" || page.startMs != job.window.from || page.endMs != job.window.to ||
        page.coveredFromMs < page.startMs || page.coveredToMs > page.endMs ||
        page.coveredFromMs > page.coveredToMs || page.rows.size() > wire::kTradeHistoryMaxTrades ||
        (page.status == "refused" && !page.rows.empty()) ||
        (page.status != "refused" && page.status != "complete" &&
         page.status != "partial" && page.status != "building"))
        return finish(History::Invalid);
    status_.pageStatus = page.status;
    status_.reason = page.reason.substr(0, 4096);
    if (page.status == "refused") return refuse(job, page.reason);
    readRows(page);
    if (ended_) return;
    if (page.status == "building") return retry(job, History::Building);
    if (job.purpose == Purpose::Older) {
        // Page status alone says nothing about how far this window reached.
        const auto coverage = status_.coverage;
        if (coverage && (!cursor_ || coverage->from < *cursor_)) cursor_ = coverage->from;
        else cursor_.reset();
        emptyPages_ = page.rows.empty() ? emptyPages_ + 1 : 0;
        inspectGaps_ = true;
    }
}

void LiveExecutionSession::beginDemand(const Batch& batch, bool selection) {
    if (selection) pending_.reset();
    splits_.clear();
    ended_ = false;
    inspectGaps_ = true;
    generation_ = batch.generation;
    ticks_ = batch.ticks;
    status_.detached = batch.detached;
    store_.pin(token_, batch.detached);
    status_.requests = pending_ ? 1 : 0;
    emptyPages_ = 0;
    if (!pending_) joins_ = repairs_ = 0;
    repairIds_.reset();
    initial_ = blocks_.empty() && !pending_;
    cursor_.reset();
    if (initial_) {
        // A timeout with no retained data cannot taint a fresh request.
        status_.uncertain = status_.rejected != 0;
        status_.coverage.reset();
        status_.pageStatus.clear();
        status_.reason.clear();
    } else if (auto anchor = olderAnchor()) {
        if (auto first = store_.find(token_, *anchor)) cursor_ = first->exchangeMs;
    }
    const auto end = cursor_.value_or(batch.utcMs);
    floor_ = end > 6 * Hour ? end - 6 * Hour : 0;
}

LiveExecutionSession::Range LiveExecutionSession::target() const {
    const auto latest = store_.latestId(token_).value_or(0);
    const auto key = latest / ticks_;
    return status_.detached.value_or(Range{key > Closed ? (key - Closed) * ticks_ : 0, latest});
}

std::optional<uint64_t> LiveExecutionSession::olderAnchor() const {
    if (blocks_.empty()) return {};
    const auto wanted = target();
    // A detached view can land between the old pin and the incoming tail.
    // Page backwards from the nearer, newer island. A deliberate eviction
    // is not evidence of a giant hole in the venue's execution sequence.
    if (status_.detached) {
        for (auto it = evictions_.rbegin(); it != evictions_.rend(); ++it) {
            if (it->last < wanted.first) break;
            if (it->first > wanted.last) continue;
            const auto first = std::max(it->first, wanted.first) / Block;
            const auto last = std::min(it->last, wanted.last) / Block;
            for (auto k = last + 1; k > first; --k) {
                auto next = blocks_.lower_bound(k - 1);
                if (next != blocks_.end() && next->first != k - 1) return next->second.first;
            }
        }
    }
    const auto first = blocks_.begin()->second.first;
    return wanted.first < first ? std::optional{first} : std::nullopt;
}

std::optional<Window> LiveExecutionSession::repairWindow(Range visible) {
    if (blocks_.empty()) return {};
    // Include a neighbour on either side, even for a viewport entirely in a
    // sparse gap. gaps() walks stored records, never the distance between ids.
    auto left = blocks_.lower_bound(visible.first / Block);
    if (left != blocks_.begin()) --left;
    auto right = blocks_.upper_bound(visible.last / Block);
    if (right == blocks_.end()) --right;
    const auto gaps = store_.gaps(token_, {left->second.first, right->second.last});
    std::optional<Window> repair;
    repairScope_.reset();
    for (const auto gap : *gaps) {
        if (gap.last < visible.first || gap.first > visible.last) continue;
        // A retune, small pan or partial repair cannot buy another pair of
        // attempts for the same missing ids.
        const auto overlaps = [gap](Range range) { return range.first <= gap.last && gap.first <= range.last; };
        const auto used = unsigned(std::count_if(repairAttempts_.begin(), repairAttempts_.end(), overlaps));
        if (used >= Retries) {
            status_.uncertain = true;
            continue;
        }
        const auto a = store_.find(token_, gap.first - 1);
        const auto b = store_.find(token_, gap.last + 1);
        if (!a || !b) {
            status_.uncertain = true;
            continue;
        }
        // Arrival order and even exchange time can be inverted. Include BOTH
        // bracketing milliseconds, including two endpoints sharing one ms.
        auto from = std::min(a->exchangeMs, b->exchangeMs);
        auto to = std::max(a->exchangeMs, b->exchangeMs) + 1;
        if (repair) {
            from = std::min(from, repair->from);
            to = std::max(to, repair->to);
        }
        if (to - from <= Hour) {
            repair = Window{from, to};
            expand(repairScope_, gap);
            repairs_ = std::max(repairs_, used); // includes prior selections when retrying a busy reply
        }
        else status_.uncertain = true;
    }
    return repair;
}

void LiveExecutionSession::plan(int64_t now) {
    if (ended_ || pending_) return;
    if (!splits_.empty()) {
        const auto next = splits_.back();
        splits_.pop_back();
        return request(next, 0, true);
    }
    if (initial_) {
        initial_ = false;
        if (!unverified_.empty()) now = unverified_.back().exchangeMs + 1;
        if (now <= 0 || now > MaxTime) return finish(History::Invalid);
        floor_ = std::max<int64_t>(0, now - 6 * Hour);
        return request({{std::max<int64_t>(0, now - Hint), now}, Purpose::Older});
    }
    if (!joined_ && !unverified_.empty()) {
        auto from = unverified_.front().exchangeMs, to = from + 1;
        for (const auto& fill : unverified_) {
            from = std::min(from, fill.exchangeMs);
            to = std::max(to, fill.exchangeMs + 1);
        }
        if (to - from > Hour) return unavailable(Problem::NoOverlap);
        return request({{from, to}, Purpose::Join}, backoff(joins_));
    }
    if (inspectGaps_) {
        const auto wanted = target();
        const bool older = blocks_.empty() || olderAnchor().has_value();
        if (older && cursor_ && *cursor_ > floor_ && emptyPages_ < 2) {
            // One shared ms across adjacent pages; an unchanged coverage floor
            // terminates instead of repeating that boundary forever.
            const int64_t to = *cursor_ + 1;
            return request({{std::max(floor_, to - Hour), to}, Purpose::Older});
        }
        if (older || wanted.last > store_.latestId(token_).value_or(0)) status_.uncertain = true;
        inspectGaps_ = false;
        repairIds_ = wanted;
    }
    if (repairIds_) {
        if (auto window = repairWindow(*repairIds_)) {
            if (repairs_ < Retries) return request({*window, Purpose::Repair}, backoff(repairs_));
            status_.uncertain = true;
        }
        repairIds_.reset();
        repairs_ = 0;
    }
    status_.history = status_.uncertain ? History::Partial : History::Ready;
}

void LiveExecutionSession::project(const Feed::Status& previous) {
    auto& change = output_.change;
    status_.retained = store_.retained();
    status_.extent.reset();
    status_.loadingBefore.reset();
    status_.loadingAfter.reset();
    if (!blocks_.empty()) {
        const auto first = blocks_.begin()->second.first, last = blocks_.rbegin()->second.last;
        status_.extent = Range{first, last};
        if (pending_ && pending_->purpose == Purpose::Older && target().first < first)
            status_.loadingBefore = first;
        if (pending_ && pending_->purpose == Purpose::Join && !joined_)
            status_.loadingAfter = last;
        if (status_.stream != Stream::Unavailable) {
            const bool current = joined_ && liveHigh_ == last && store_.find(token_, last);
            status_.stream = current ? Stream::Live : Stream::Syncing;
        }
    }
    if (change.reset) {
        dirty_.clear();
        for (const auto& [block, range] : blocks_)
            for (auto key = range.first / ticks_; key <= range.last / ticks_; ++key)
                dirty_.push_back(key);
    } else {
        if (previous.loadingBefore != status_.loadingBefore) {
            if (previous.loadingBefore) mark(*previous.loadingBefore);
            if (status_.loadingBefore) mark(*status_.loadingBefore);
        }
        if (previous.stream != status_.stream || previous.loadingAfter != status_.loadingAfter) {
            if (previous.extent) mark(previous.extent->last);
            if (status_.extent) mark(status_.extent->last);
        }
        std::sort(dirty_.begin(), dirty_.end());
        dirty_.erase(std::unique(dirty_.begin(), dirty_.end()), dirty_.end());
    }
    const sentinel::marketdata::TickBounds bounds{
        status_.loadingBefore, status_.loadingAfter, status_.stream == Stream::Live};
    for (const auto key : dirty_) {
        const auto slot = store_.slot(token_, ticks_, key, bounds);
        if (slot && (slot->observed || slot->conflicts)) change.changed.push_back(*slot);
    }
    if (!change.evicted.empty()) {
        coalesce(change.evicted);
        evictions_.insert(evictions_.end(), change.evicted.begin(), change.evicted.end());
        coalesce(evictions_);
        if (evictions_.size() > RangeLimit) {
            const auto keep = evictions_.end() - RangeLimit;
            status_.unknownBefore = std::max(status_.unknownBefore.value_or(0), (keep - 1)->last + 1);
            evictions_.erase(evictions_.begin(), keep);
        }
        const auto first = blocks_.begin()->second.first;
        std::erase_if(repairAttempts_, [first](Range r) { return r.last < first; });
    }
    if (change.reset) change.evicted = evictions_;
    if (change.reset || !change.changed.empty() || !change.evicted.empty() || previous != status_) {
        change.generation = generation_;
        change.ticks = ticks_;
        change.status = status_;
    }
}

LiveExecutionSession::Output LiveExecutionSession::apply(const Batch& batch) {
    if (!batch.lease || batch.lease != token_.epoch) {
        *this = LiveExecutionSession{};
        if (!batch.lease) return {};
        token_ = {batch.lease, 1};
        store_.reset(token_);
        status_.stream = Stream::Syncing;
    }
    const auto previous = status_;
    output_ = {};
    dirty_.clear();
    const bool selection = generation_ != batch.generation;
    output_.change.reset = selection;
    if (selection || status_.detached != batch.detached) beginDemand(batch, selection);
    if (batch.reply) readReply(*batch.reply);
    if (status_.stream != Stream::Unavailable) readLive(batch.trades);
    plan(batch.utcMs);
    if (ended_ && !joined_ && !unverified_.empty()) unavailable(Problem::NoOverlap, status_.history);
    project(previous);
    return std::move(output_);
}
