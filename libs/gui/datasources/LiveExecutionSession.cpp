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
constexpr unsigned BridgeHours = 8; // newest hours examined for an unproved origin, per plan
constexpr size_t BridgeLedger = 64;
constexpr int64_t hourOf(int64_t ms) { return ms - ms % Hour; } // ms >= 0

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
    ++work_.tickKeys;
    const auto key = id / ticks_;
    if (dirty_.empty() || dirty_.back() != key) dirty_.push_back(key);
}

LiveExecutionSession::Store::Result LiveExecutionSession::merge(const Fill& fill, bool live) {
    const auto before = store_.latestId(token_);
    const auto update = store_.insert(token_, fill);
    if (update.result == Store::Result::Invalid || update.result == Store::Result::Overflow) {
        ++status_.rejected;
        status_.uncertain = true;
        return update.result;
    }
    if (live && (update.result == Store::Result::Duplicate || update.result == Store::Result::Inserted))
        liveHigh_ = std::max(liveHigh_.value_or(0), fill.id);
    if (!update.changed()) return update.result;
    if (update.result == Store::Result::Conflict) status_.uncertain = true;

    if (update.evicted) {
        blocks_.erase(update.evicted->first / Block);
        output_.change.evicted.push_back(*update.evicted);
        if (volume()) lost_.push_back(*update.evicted);
    }
    auto& block = blocks_.try_emplace(fill.id / Block, Range{fill.id, fill.id}).first->second;
    block.first = std::min(block.first, fill.id);
    block.last = std::max(block.last, fill.id);
    if (volume()) {
        // The store's own disposition of this admission is the only evidence
        // the groups get. No id is divided by anything on this path.
        if (update.result == Store::Result::Inserted) {
            inserted_.push_back(fill);
            const auto hour = hourOf(fill.exchangeMs);
            if (!topHour_ || hour > *topHour_) {
                topHour_ = hour;
                if (live) {
                    newHour_ = true;
                    newHourEnd_ = fill.exchangeMs + 1; // exclusive, as a cold start ends
                }
            }
        } else withdrawn_.push_back(fill.id);
    } else {
        mark(fill.id);
        if (before && fill.id > *before && *before / ticks_ != fill.id / ticks_) mark(*before);
    }
    if (live && before && fill.id > *before + 1) expand(repairIds_, {*before + 1, fill.id - 1});
    return update.result;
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
    bool stored = true;
    int64_t last = page.startMs;
    for (const auto& row : page.rows) {
        if (row.exchangeMs < last || row.exchangeMs >= page.endMs ||
            row.id.size() > wire::kTradeHistoryMaxIdBytes) {
            ++status_.rejected;
            continue;
        }
        last = row.exchangeMs;
        if (auto fill = normalize(row.id, row.exchangeMs, row.price, row.size, row.side, row.count))
            stored &= merge(*fill, false) != Store::Result::OutsideWindow;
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
    // Proof needs more than the diagnostic above: a complete or partial reply,
    // its own nonempty interval, and every delivered row held by the store.
    pageProof_ = stored && status_.rejected == rejected && page.coveredFromMs < page.coveredToMs &&
        (page.status == "complete" || page.status == "partial");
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
    pageProof_ = false;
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
    if (volume()) return volumeReply(job, page);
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
    if (selection) {
        selection_ = batch.selection;
        ticks_ = volume() ? 0 : selection_.ticks;
        if (volume()) enterVolume();
        else leaveVolume();
    }
    status_.detached = batch.detached;
    store_.pin(token_, batch.detached);
    status_.requests = pending_ ? 1 : 0;
    emptyPages_ = 0;
    if (!pending_) joins_ = repairs_ = 0;
    repairIds_.reset();
    // Proof belongs to one generation: a volume selection asks for the current
    // hour again even when rows are retained.
    initial_ = !pending_ && (blocks_.empty() || (selection && volume()));
    cursor_.reset();
    olderTried_.reset();
    olderOff_ = false;
    if (initial_) {
        // A timeout with no retained data cannot taint a fresh request.
        status_.uncertain = status_.rejected != 0;
        status_.coverage.reset();
        status_.pageStatus.clear();
        status_.reason.clear();
    } else if (const auto anchor = volume() ? std::nullopt : olderAnchor()) {
        if (auto first = store_.find(token_, *anchor)) cursor_ = first->exchangeMs;
    }
    const auto end = cursor_.value_or(batch.utcMs);
    floor_ = end > 6 * Hour ? end - 6 * Hour : 0;
}

LiveExecutionSession::Range LiveExecutionSession::target() const {
    ++work_.tickKeys;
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
    // A volume selection's turn is what its own ids have cost on this lease,
    // never what an earlier, different hole left behind.
    if (volume()) repairs_ = 0;
    // The recorded scope is one inclusive id range. A volume request therefore
    // ends at the first gap it cannot take along, so that it never charges a
    // gap it did not ask for. Before anything is selected, gaps that cannot be
    // served are passed over and a later independent one can still be reached.
    const auto skip = [&] {
        status_.uncertain = true;
        return volume() && repair.has_value();
    };
    for (const auto gap : *gaps) {
        if (gap.last < visible.first || gap.first > visible.last) continue;
        // A retune, small pan or partial repair cannot buy another pair of
        // attempts for the same missing ids.
        const auto overlaps = [gap](Range range) { return range.first <= gap.last && gap.first <= range.last; };
        const auto used = unsigned(std::count_if(repairAttempts_.begin(), repairAttempts_.end(), overlaps));
        if (used >= Retries) {
            if (skip()) break;
            continue;
        }
        const auto a = store_.find(token_, gap.first - 1);
        const auto b = store_.find(token_, gap.last + 1);
        if (!a || !b || (volume() && std::min(a->exchangeMs, b->exchangeMs) < floor_)) {
            if (skip()) break; // unknown brackets, or older than this demand may fetch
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
        else if (skip()) break;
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
    if (planRepair()) return;
    status_.history = status_.uncertain ? History::Partial : History::Ready;
}

bool LiveExecutionSession::planRepair() {
    if (!repairIds_) return false;
    if (auto window = repairWindow(*repairIds_)) {
        if (repairs_ < Retries) {
            request({*window, Purpose::Repair}, backoff(repairs_));
            return true;
        }
        status_.uncertain = true;
    }
    repairIds_.reset();
    repairs_ = 0;
    return false;
}

void LiveExecutionSession::describe() {
    status_.retained = store_.retained();
    status_.extent.reset();
    status_.loadingBefore.reset();
    status_.loadingAfter.reset();
    if (blocks_.empty()) return;
    const auto last = blocks_.rbegin()->second.last;
    status_.extent = Range{blocks_.begin()->second.first, last};
    if (status_.stream != Stream::Unavailable) {
        const bool current = joined_ && liveHigh_ == last && store_.find(token_, last);
        status_.stream = current ? Stream::Live : Stream::Syncing;
    }
}

void LiveExecutionSession::retire(std::vector<Range>& evicted) {
    if (evicted.empty()) return;
    coalesce(evicted);
    evictions_.insert(evictions_.end(), evicted.begin(), evicted.end());
    coalesce(evictions_);
    if (evictions_.size() > RangeLimit) {
        const auto keep = evictions_.end() - RangeLimit;
        status_.unknownBefore = std::max(status_.unknownBefore.value_or(0), (keep - 1)->last + 1);
        evictions_.erase(evictions_.begin(), keep);
    }
    const auto first = blocks_.begin()->second.first;
    std::erase_if(repairAttempts_, [first](Range r) { return r.last < first; });
    std::erase_if(bridges_, [first](const auto& spent) { return spent.first < first; });
}

void LiveExecutionSession::project(const Feed::Status& previous) {
    auto& change = output_.change;
    ++work_.tickKeys;
    describe();
    if (status_.extent) {
        const auto [first, last] = *status_.extent;
        if (pending_ && pending_->purpose == Purpose::Older && target().first < first)
            status_.loadingBefore = first;
        if (pending_ && pending_->purpose == Purpose::Join && !joined_)
            status_.loadingAfter = last;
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
    retire(change.evicted);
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
    if (!volume()) {
        plan(batch.utcMs);
        if (ended_ && !joined_ && !unverified_.empty()) unavailable(Problem::NoOverlap, status_.history);
        project(previous);
        return std::move(output_);
    }
    // Everything this batch admitted reaches the groups in one update, before
    // the planner reads them and before anything is published.
    applyEvidence(batch.utcMs);
    if (status_.stream == Stream::Unavailable) newHour_ = false;
    if (newHour_ && !pending_ && splits_.empty()) {
        // A new hour seen live is one new bounded demand for its own origin,
        // so a long session does not run out of requests. It does not resume
        // older paging that had ended.
        if (ended_) olderOff_ = true;
        ended_ = newHour_ = false;
        status_.requests = 0;
        // Its own six hours of exchange time. What each id has already cost
        // stays in the lease's ledgers.
        floor_ = std::max<int64_t>(0, newHourEnd_ - 6 * Hour);
    }
    planVolume(batch.utcMs);
    if (ended_ && !joined_ && !unverified_.empty()) unavailable(Problem::NoOverlap, status_.history);
    applyEvidence(batch.utcMs); // a stream that just became unavailable has no live edge
    projectVolume(previous, selection);
    return std::move(output_);
}

// ---- Whole-fill 1 BTC groups ----

void LiveExecutionSession::leaveVolume() {
    groups_.reset();
    inserted_ = {};
    withdrawn_ = {};
    lost_ = {};
    covered_ = {};
    cover_.clear();
    shown_.clear();
    touched_ = {};
    anchorMs_.reset();
    topHour_.reset();
    volume_ = shownVolume_ = {};
    work_ = {};
    croppedHours_ = 0;
    pageProof_ = coverChanged_ = newHour_ = false;
}

void LiveExecutionSession::enterVolume() {
    leaveVolume();
    groups_ = std::make_unique<Groups>();
    groups_->reset(token_);
    // Rows a tick selection left behind are admitted once, by walking only
    // the stored runs of each occupied block. No coverage comes with them.
    std::vector<Fill> seed;
    seed.reserve(store_.retained());
    const auto run = [&](uint64_t first, uint64_t last) {
        for (auto id = first;; ++id) {
            ++work_.seeded;
            if (const auto fill = store_.find(token_, id)) {
                seed.push_back(*fill);
                topHour_ = std::max(topHour_.value_or(0), hourOf(fill->exchangeMs));
            }
            if (id == last) return;
        }
    };
    for (const auto& [block, range] : blocks_) {
        const auto gaps = store_.gaps(token_, range);
        if (!gaps) continue;
        auto next = range.first;
        for (const auto gap : *gaps) {
            if (gap.first > next) run(next, gap.first - 1);
            next = gap.last + 1;
        }
        if (next <= range.last) run(next, range.last);
    }
    if (!seed.empty()) report(seed, {});
}

void LiveExecutionSession::lose() {
    groups_.reset();
    cover_.clear();
    coverChanged_ = true;
    touched_.clear();
    volume_.inconsistent = true;
    volume_.liveEdge.reset();
    unavailable(Problem::Discontinuity);
}

void LiveExecutionSession::report(std::span<const Fill> inserted, std::optional<uint64_t> edge) {
    const auto update = groups_->update(store_, token_, {inserted, withdrawn_, lost_, covered_, {}, edge});
    work_.lookups += update.work.lookups;
    work_.folds += update.work.folds;
    work_.hours += update.work.hours;
    if (update.result != Groups::Result::Applied || groups_->coverageSpans() != cover_.size()) return lose();
    volume_.liveEdge = edge;
    volume_.coverageTrimmed |= update.coverageTrimmed;
    touched_.insert(touched_.end(), update.changed.begin(), update.changed.end());
}

void LiveExecutionSession::applyEvidence(int64_t utcMs) {
    // A clock that jumps back cannot make a withdrawn remainder current again.
    if (utcMs >= 0) clockHour_ = std::max(clockHour_, hourOf(utcMs));
    volume_.hourMs = std::max<int64_t>(clockHour_, 0);
    if (!groups_) return;
    std::optional<uint64_t> edge;
    const auto latest = store_.latestId(token_);
    if (joined_ && latest && liveHigh_ == latest && status_.stream != Stream::Unavailable) {
        const auto fill = store_.find(token_, *latest);
        if (fill && hourOf(fill->exchangeMs) == clockHour_) edge = latest;
    }
    if (inserted_.empty() && withdrawn_.empty() && lost_.empty() && covered_.empty() &&
        edge == volume_.liveEdge) return;
    report(inserted_, edge);
    inserted_.clear();
    withdrawn_.clear();
    lost_.clear();
    covered_.clear();
}

// The interval this reply attests, merged exactly as the helper merges it.
void LiveExecutionSession::attest(const Page& page) {
    covered_.push_back({page.coveredFromMs, page.coveredToMs});
    if (!anchorMs_) anchorMs_ = page.coveredToMs - 1;
    auto from = page.coveredFromMs, to = page.coveredToMs;
    auto it = cover_.upper_bound(from);
    if (it != cover_.begin()) {
        const auto before = std::prev(it);
        if (before->second >= to) return;
        if (before->second >= from) it = before;
    }
    while (it != cover_.end() && it->first <= to) {
        from = std::min(from, it->first);
        to = std::max(to, it->second);
        it = cover_.erase(it);
    }
    cover_.emplace(from, to);
    while (cover_.size() > Groups::MaxCoverageSpans) cover_.erase(cover_.begin());
    coverChanged_ = true;
}

void LiveExecutionSession::volumeReply(const Job& job, const Page& page) {
    if (pageProof_) attest(page);
    if (job.purpose == Purpose::Older) emptyPages_ = page.rows.empty() ? emptyPages_ + 1 : 0;
    if (job.purpose == Purpose::Bridge && pageProof_) {
        // Only a reply that attested part of the missing interval is not a
        // spent attempt.
        const auto spent = std::find_if(bridges_.begin(), bridges_.end(),
                                        [&](const auto& b) { return b.first == job.key; });
        if (spent != bridges_.end() && spent->second) --spent->second;
    }
    inspectGaps_ = true;
}

unsigned LiveExecutionSession::failures(uint64_t key) const {
    const auto spent = std::find_if(bridges_.begin(), bridges_.end(),
                                    [key](const auto& b) { return b.first == key; });
    return spent == bridges_.end() ? 0 : spent->second;
}

// The lowest millisecond attested without a break below the first proof.
std::optional<int64_t> LiveExecutionSession::chainFloor() const {
    if (!anchorMs_) return {};
    const auto it = cover_.upper_bound(*anchorMs_);
    if (it == cover_.begin() || std::prev(it)->second <= *anchorMs_) return {};
    return std::prev(it)->first;
}

// The newest unattested piece of the interval, at most one request wide.
std::optional<Window> LiveExecutionSession::uncovered(Window need) const {
    auto to = need.to;
    auto below = cover_.upper_bound(to - 1);
    if (below != cover_.begin() && std::prev(below)->second >= to) {
        --below;
        to = below->first;
    }
    if (to <= need.from) return {};
    auto from = need.from;
    if (below != cover_.begin()) from = std::max(from, std::prev(below)->second);
    return Window{std::max(from, to - Hour), to};
}

// An hour whose exact predecessor is held but whose boundary time is not
// attested: a live pair, a hole between two replies, or rows a reply carried
// outside its interval. Newest first, two spent attempts per origin per lease.
std::optional<LiveExecutionSession::Job> LiveExecutionSession::bridge() {
    auto hour = groups_->hourAtOrBefore(token_, MaxTime);
    for (unsigned n = 0; hour && n < BridgeHours; ++n) {
        using sentinel::marketdata::VolumeHourState;
        if (hour->state == VolumeHourState::Unproved && hour->guardMs && *hour->guardMs < hour->hourMs) {
            if (const auto piece = uncovered({*hour->guardMs, hour->firstMs + 1})) {
                // The guard's side may already be attested. Only what is
                // still missing has to lie inside this demand's floor.
                auto lowest = *hour->guardMs;
                const auto above = cover_.upper_bound(lowest);
                if (above != cover_.begin() && std::prev(above)->second > lowest) lowest = std::prev(above)->second;
                if (lowest >= floor_ && failures(hour->firstId) < Retries)
                    return Job{*piece, Purpose::Bridge, 0, hour->firstId};
                status_.uncertain = true;
            }
        }
        if (hour->hourMs == 0) break;
        hour = groups_->hourAtOrBefore(token_, hour->hourMs - 1);
    }
    return {};
}

bool LiveExecutionSession::wantOlder() const {
    if (blocks_.empty()) return emptyPages_ < 2;
    const auto lowest = blocks_.begin()->second.first;
    // The guard of the newest hour is one exact id. Quiet hours on the way to
    // it are followed to the demand's floor, never assumed.
    const auto newest = groups_->hourAtOrBefore(token_, MaxTime);
    if (newest && !newest->guardMs && newest->firstId == lowest && lowest > 0) return true;
    if (status_.detached && status_.detached->first < lowest) return emptyPages_ < 2;
    return groups_->groupCount() < Closed && emptyPages_ < 2;
}

LiveExecutionSession::Range LiveExecutionSession::volumeTarget() const {
    const auto latest = store_.latestId(token_).value_or(0);
    if (status_.detached) return *status_.detached;
    const auto oldest = groups_->hourAtOrAfter(token_, hourOf(floor_));
    return {oldest ? std::min(oldest->firstId, latest) : latest, latest};
}

void LiveExecutionSession::planVolume(int64_t now) {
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
        // From the first millisecond of the exchange hour. A recent hint or
        // whatever row happens to be retained cannot start an hour.
        return request({{hourOf(now - 1), now}, Purpose::Older});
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
    if (!groups_) return;
    if (const auto job = bridge()) {
        const auto spent = std::find_if(bridges_.begin(), bridges_.end(),
                                        [&](const auto& b) { return b.first == job->key; });
        const auto delay = backoff(spent == bridges_.end() ? 0 : spent->second);
        if (spent != bridges_.end()) ++spent->second;
        else {
            if (bridges_.size() == BridgeLedger) bridges_.erase(bridges_.begin());
            bridges_.push_back({job->key, 1});
        }
        return request(*job, delay);
    }
    if (!olderOff_ && wantOlder()) {
        // Each older request must start strictly below the last one. A reply
        // that does not extend the attested chain ends the paging.
        const auto low = chainFloor();
        if (low && *low > floor_ && (!olderTried_ || *low < *olderTried_)) {
            olderTried_ = *low;
            return request({{std::max(floor_, *low - Hour), *low}, Purpose::Older});
        }
        status_.uncertain = true;
    }
    if (inspectGaps_) {
        inspectGaps_ = false;
        repairIds_ = volumeTarget();
    }
    if (planRepair()) return;
    status_.history = status_.uncertain ? History::Partial : History::Ready;
}

void LiveExecutionSession::show(const sentinel::marketdata::VolumeHour& hour, Shown next,
                                uint32_t changedFrom, bool fresh) {
    const auto [it, created] = shown_.try_emplace(hour.hourMs);
    const auto old = it->second;
    // Whatever the consumer keeps must already be there and be unchanged.
    auto from = next.first;
    if (!created && !fresh && next.first >= old.first)
        from = std::min(next.end, std::max(next.first, std::min(old.end, changedFrom)));
    Feed::VolumeHourChange change{hour, false, next.first, from, {}};
    change.groups.resize(next.end - from);
    if (groups_->groups(token_, hour.hourMs, from, change.groups) != change.groups.size())
        volume_.inconsistent = true;
    work_.copied += change.groups.size();
    volume_.delivered = volume_.delivered + (next.end - next.first) - (old.end - old.first);
    croppedHours_ += size_t(next.cropped()) - size_t(!created && old.cropped());
    it->second = next;
    output_.volume.hours.push_back(std::move(change));
}

// How many groups, among all in order, end below this id (byLast) or start at
// or below it. Every group of an hour lies inside the hour's id extent, so only
// an hour that straddles the id is read, by halving. Unpriced ids and hours
// without groups count nothing.
size_t LiveExecutionSession::groupsBelow(const std::vector<std::pair<sentinel::marketdata::VolumeHour, Shown>>& plan,
                                         uint64_t id, bool byLast) const {
    size_t count = 0;
    for (const auto& [hour, slice] : plan) {
        if (!hour.groups || (byLast ? hour.firstId >= id : hour.firstId > id)) continue;
        if (byLast ? hour.lastId < id : hour.lastId <= id) {
            count += hour.groups;
            continue;
        }
        uint32_t low = 0, high = hour.groups; // groups [0, low) qualify
        while (low < high) {
            const auto middle = low + (high - low) / 2;
            sentinel::marketdata::VolumeGroup group;
            if (groups_->groups(token_, hour.hourMs, middle, {&group, 1}) &&
                (byLast ? group.lastId < id : group.firstId <= id)) low = middle + 1;
            else high = middle;
        }
        count += low;
    }
    return count;
}

void LiveExecutionSession::projectVolume(const Feed::Status& previous, bool reset) {
    using sentinel::marketdata::VolumeHour;
    auto& change = output_.volume;
    describe();
    retire(output_.change.evicted);
    output_.change = {};
    reset |= !groups_;
    if (reset) {
        shown_.clear();
        croppedHours_ = 0;
        volume_.delivered = 0;
    }
    volume_.hours = groups_ ? groups_->hourCount() : 0;
    volume_.groups = groups_ ? groups_->groupCount() : 0;
    if (coverChanged_) {
        volume_.coverage.clear();
        for (const auto& [from, to] : cover_) volume_.coverage.push_back({from, to});
        coverChanged_ = false;
    }
    if (groups_) {
        std::sort(touched_.begin(), touched_.end(), [](const auto& a, const auto& b) {
            return a.hourMs != b.hourMs ? a.hourMs < b.hourMs : a.fromIndex < b.fromIndex;
        });
        touched_.erase(std::unique(touched_.begin(), touched_.end(), [](const auto& a, const auto& b) {
            return a.hourMs == b.hourMs;
        }), touched_.end());
        const auto next = [&](std::optional<VolumeHour> hour) {
            return groups_->hourAtOrAfter(token_, hour ? hour->hourMs + 1 : 0);
        };
        for (const auto& hit : touched_) {
            const auto hour = groups_->hourAtOrAfter(token_, hit.hourMs);
            const auto old = shown_.find(hit.hourMs);
            if ((hour && hour->hourMs == hit.hourMs) || old == shown_.end()) continue;
            volume_.delivered -= old->second.end - old->second.first;
            croppedHours_ -= size_t(old->second.cropped());
            shown_.erase(old);
            VolumeHour gone;
            gone.hourMs = hit.hourMs;
            change.hours.push_back({gone, true, 0, 0, {}});
        }
        const bool over = volume_.groups > Feed::MaxVolumeGroups;
        if (over || croppedHours_) {
            // The delivered window: the newest groups, or from the pinned
            // hour upwards. Every hour keeps its metadata either way.
            std::vector<std::pair<VolumeHour, Shown>> plan;
            for (auto hour = next({}); hour; hour = next(hour))
                plan.push_back({*hour, {over ? hour->groups : 0, hour->groups, hour->groups}});
            if (over) {
                // One run of MaxVolumeGroups consecutive groups across the
                // hours: the newest, or the run centred on the pinned ids.
                const size_t cap = Feed::MaxVolumeGroups;
                size_t start = volume_.groups - cap;
                if (status_.detached) {
                    // A group intersects the pin when its last id reaches the
                    // lower end and its first id is at or below the upper end.
                    const auto first = groupsBelow(plan, status_.detached->first, true);
                    const auto end = groupsBelow(plan, status_.detached->last, false);
                    const auto spare = (cap - std::min(cap, end > first ? end - first : 0)) / 2;
                    start = std::min(start, first > spare ? first - spare : 0);
                }
                size_t before = 0;
                for (auto& [hour, slice] : plan) {
                    const size_t groups = hour.groups;
                    const auto clip = [&](size_t at) {
                        return uint32_t(std::clamp(at, before, before + groups) - before);
                    };
                    slice = {clip(start), clip(start + cap), hour.groups};
                    before += groups;
                }
            }
            auto hit = touched_.begin();
            for (const auto& [hour, slice] : plan) {
                while (hit != touched_.end() && hit->hourMs < hour.hourMs) ++hit;
                const bool changed = hit != touched_.end() && hit->hourMs == hour.hourMs;
                const auto old = shown_.find(hour.hourMs);
                if (reset || changed || old == shown_.end() || old->second != slice)
                    show(hour, slice, changed ? hit->fromIndex : UINT32_MAX, reset);
            }
        } else if (reset) {
            for (auto hour = next({}); hour; hour = next(hour))
                show(*hour, {0, hour->groups, hour->groups}, 0, true);
        } else {
            for (const auto& hit : touched_) {
                const auto hour = groups_->hourAtOrAfter(token_, hit.hourMs);
                if (hour && hour->hourMs == hit.hourMs)
                    show(*hour, {0, hour->groups, hour->groups}, hit.fromIndex, false);
            }
        }
        std::sort(change.hours.begin(), change.hours.end(), [](const auto& a, const auto& b) {
            return a.hour.hourMs < b.hour.hourMs;
        });
        if (volume_.inconsistent) {
            // The helper could not supply a group it had just announced.
            lose();
            change.hours.clear();
            shown_.clear();
            croppedHours_ = 0;
            volume_.delivered = volume_.hours = volume_.groups = 0;
            volume_.coverage.clear();
            coverChanged_ = false;
            reset = true;
        }
    }
    touched_.clear();
    volume_.cropped = croppedHours_ > 0;
    if (reset || !change.hours.empty() || previous != status_ || shownVolume_ != volume_) {
        change.generation = generation_;
        change.satoshis = selection_.satoshis;
        change.reset = reset;
        change.status = status_;
        change.volume = shownVolume_ = volume_;
        change.work = std::exchange(work_, {});
    }
}
