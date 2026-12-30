#include "ExecutionVolumeGroups.hpp"
#include <algorithm>
#include <limits>

namespace sentinel::marketdata {
namespace {
using Groups = ExecutionVolumeGroups;
using IdRange = Groups::IdRange;
constexpr auto MaxId = std::numeric_limits<uint64_t>::max();
constexpr auto MaxInt = std::numeric_limits<int64_t>::max();
// Group indexes and member counts are at most the number of retained fills.
static_assert(ExecutionRunStore::MaxRecords < std::numeric_limits<uint32_t>::max());

constexpr int64_t hourOf(int64_t ms) { return ms - ms % Groups::HourMs; } // ms >= 0

bool valid(const Groups::Evidence& e) {
    if (e.inserted.size() > Groups::MaxEvidence || e.withdrawn.size() > Groups::MaxEvidence ||
        e.evicted.size() > Groups::MaxEvidence || e.covered.size() > Groups::MaxCoverageSpans ||
        e.uncovered.size() > Groups::MaxCoverageSpans)
        return false;
    const auto time = [](Groups::TimeRange r) { return r.from < r.to; };
    return std::all_of(e.inserted.begin(), e.inserted.end(), [](const ExecutionFill& f) {
               return f.exchangeMs >= 0 && f.price > 0 && f.size > 0;
           }) &&
        std::all_of(e.evicted.begin(), e.evicted.end(), [](IdRange r) { return r.first <= r.last; }) &&
        std::all_of(e.covered.begin(), e.covered.end(), time) &&
        std::all_of(e.uncovered.begin(), e.uncovered.end(), time);
}
} // namespace

// Every read of the store. Rows cost by what is stored, never by id distance.
struct ExecutionVolumeGroups::Reader {
    const Store& store;
    Session session;
    Work& work;

    bool current() {
        ++work.lookups;
        return store.gaps(session, {0, 0}).has_value();
    }
    std::optional<uint64_t> latest() {
        ++work.lookups;
        return store.latestId(session);
    }
    std::optional<ExecutionFill> any(uint64_t id) {
        ++work.lookups;
        return store.find(session, id);
    }
    // An agreeing fill stamped in this hour.
    std::optional<ExecutionFill> find(uint64_t id, int64_t hour) {
        auto fill = any(id);
        if (fill && hourOf(fill->exchangeMs) != hour) fill.reset();
        return fill;
    }
    // Runs of stored ids, quarantined ones included. gaps() says nothing more.
    std::vector<IdRange> present(IdRange range) {
        ++work.lookups;
        std::vector<IdRange> runs;
        const auto gaps = store.gaps(session, range);
        if (!gaps) return runs;
        auto next = range.first;
        for (const auto gap : *gaps) {
            if (gap.first > next) runs.push_back({next, gap.first - 1});
            if (gap.last >= range.last) return runs;
            next = gap.last + 1;
        }
        runs.push_back({next, range.last});
        return runs;
    }
    // The lowest and the highest fill of the hour in [lo, hi], in widening
    // windows so that the usual answer next to the edge stays cheap.
    std::optional<ExecutionFill> first(uint64_t lo, uint64_t hi, int64_t hour) {
        for (uint64_t width = 1024;; width = std::min(width, MaxId / 2) * 2) {
            const auto end = lo + std::min(width - 1, hi - lo);
            for (const auto run : present({lo, end}))
                for (auto id = run.first;; ++id) {
                    if (const auto fill = find(id, hour)) return fill;
                    if (id == run.last) break;
                }
            if (end == hi) return {};
            lo = end + 1;
        }
    }
    std::optional<ExecutionFill> last(uint64_t lo, uint64_t hi, int64_t hour) {
        for (uint64_t width = 1024;; width = std::min(width, MaxId / 2) * 2) {
            const auto begin = hi - std::min(width - 1, hi - lo);
            const auto runs = present({begin, hi});
            for (auto run = runs.rbegin(); run != runs.rend(); ++run)
                for (auto id = run->last;; --id) {
                    if (const auto fill = find(id, hour)) return fill;
                    if (id == run->first) break;
                }
            if (begin == lo) return {};
            hi = begin - 1;
        }
    }
};

void ExecutionVolumeGroups::clear() {
    hours_.clear();
    firstIds_.clear();
    coverage_.clear();
    live_.reset();
    liveHour_.reset();
    touched_.clear();
    changed_.clear();
    closed_ = published_ = implicated_ = 0;
    corrupt_ = false;
}

bool ExecutionVolumeGroups::reset(Session session) {
    if (session_ && session <= *session_) return false;
    clear();
    session_ = session;
    active_ = true;
    return true;
}

bool ExecutionVolumeGroups::invalidate(Session session) {
    if (!current(session)) return false;
    clear();
    active_ = false;
    return true;
}

bool ExecutionVolumeGroups::cover(TimeRange r) {
    auto from = r.from, to = r.to;
    auto it = coverage_.upper_bound(from);
    if (it != coverage_.begin()) {
        const auto before = std::prev(it);
        if (before->second >= to) return false;
        if (before->second >= from) it = before; // overlapping or abutting
    }
    while (it != coverage_.end() && it->first <= to) {
        from = std::min(from, it->first);
        to = std::max(to, it->second);
        it = coverage_.erase(it);
    }
    coverage_.emplace(from, to);
    return true;
}

bool ExecutionVolumeGroups::uncover(TimeRange r) {
    bool changed = false;
    auto it = coverage_.upper_bound(r.from);
    if (it != coverage_.begin()) --it;
    while (it != coverage_.end() && it->first < r.to) {
        const auto [from, to] = *it;
        if (to <= r.from) {
            ++it;
            continue;
        }
        it = coverage_.erase(it);
        if (from < r.from) coverage_.emplace(from, r.from);
        if (to > r.to) coverage_.emplace(r.to, to);
        changed = true;
    }
    return changed;
}

bool ExecutionVolumeGroups::spans(int64_t from, int64_t to) const {
    auto it = coverage_.upper_bound(from);
    return it != coverage_.begin() && std::prev(it)->second >= to;
}

void ExecutionVolumeGroups::mark(Hours::iterator it, size_t index) {
    auto& h = it->second;
    if (!h.changedFrom) changed_.push_back(it->first);
    h.changedFrom = std::min(h.changedFrom.value_or(uint32_t(index)), uint32_t(index));
}

// True for an append above its hour that cannot change any other hour.
bool ExecutionVolumeGroups::admit(const ExecutionFill& f) {
    const auto key = hourOf(f.exchangeMs);
    bool plain = true;
    if (f.id != MaxId) {
        // This fill may be the guard of the hour that starts right above it.
        const auto next = firstIds_.find(f.id + 1);
        if (next != firstIds_.end() && next->second != key) {
            hours_.find(next->second)->second.guardDirty = true;
            plain = false;
        }
    }
    const auto [it, created] = hours_.try_emplace(key);
    auto& h = it->second;
    if (created || f.id < h.min) {
        if (!created) firstIds_.erase(h.min);
        if (!firstIds_.emplace(f.id, key).second) corrupt_ = true; // one id in two hours
        h.min = f.id;
        if (created) h.max = f.id;
        h.firstMs = f.exchangeMs;
        h.minChanged = h.guardDirty = true;
        mark(it, 0);
        return false;
    }
    if (f.id <= h.max) { // a late fill inside the extent
        h.dirtyFrom = std::min(h.dirtyFrom.value_or(f.id), f.id);
        return false;
    }
    // Without any inversion the hours are in id order, so the next hour
    // bounds every later one.
    const auto after = std::next(it);
    plain = plain && (after == hours_.end() || (!implicated_ && after->second.min > f.id));
    const auto old = h.max;
    h.max = f.id;
    mark(it, h.closed.size());
    if (h.active) {
        if (!h.dirtyFrom && h.verified == old && f.id == old + 1 && fold(it, f)) h.verified = f.id;
        touched_.push_back(key);
    }
    return plain;
}

void ExecutionVolumeGroups::erase(Hours::iterator it) {
    const auto& h = it->second;
    closed_ -= h.closed.size();
    published_ -= h.published;
    if (const auto first = firstIds_.find(h.min); first != firstIds_.end() && first->second == it->first)
        firstIds_.erase(first);
    if (!h.changedFrom) changed_.push_back(it->first);
    if (liveHour_ == it->first) liveHour_.reset();
    hours_.erase(it);
}

// Withdrawn ids and evicted ranges. The store is the truth afterwards: an id
// that was lost and admitted again in the same update is simply found.
void ExecutionVolumeGroups::lose(Reader& in, const Evidence& e) {
    std::vector<IdRange> lost;
    lost.reserve(e.withdrawn.size() + e.evicted.size());
    for (const auto id : e.withdrawn) lost.push_back({id, id});
    lost.insert(lost.end(), e.evicted.begin(), e.evicted.end());
    std::sort(lost.begin(), lost.end(), [](IdRange a, IdRange b) { return a.first < b.first; });
    size_t n = 0;
    for (const auto r : lost) {
        if (n && (r.first <= lost[n - 1].last || r.first - lost[n - 1].last == 1))
            lost[n - 1].last = std::max(lost[n - 1].last, r.last);
        else lost[n++] = r;
    }
    lost.resize(n);
    // The first lost range that ends at or after this id.
    const auto from = [&lost](uint64_t id) {
        return std::lower_bound(lost.begin(), lost.end(), id,
                                [](IdRange r, uint64_t value) { return r.last < value; });
    };

    for (auto next = hours_.begin(); next != hours_.end();) {
        const auto it = next++;
        const auto key = it->first;
        auto& h = it->second;
        if (h.min > 0) {
            const auto guard = from(h.min - 1);
            if (guard != lost.end() && guard->first <= h.min - 1) h.guardDirty = true;
        }
        const auto hit = from(h.min);
        if (hit == lost.end() || hit->first > h.max) continue;
        const auto at = std::max(hit->first, h.min);
        h.dirtyFrom = std::min(h.dirtyFrom.value_or(at), at);

        auto low = in.find(h.min, key);
        if (!low && h.min != h.max) low = in.first(h.min + 1, h.max, key);
        if (!low) {
            erase(it);
            continue;
        }
        if (low->id != h.min) {
            firstIds_.erase(h.min);
            if (!firstIds_.emplace(low->id, key).second) corrupt_ = true;
            h.min = low->id;
            h.minChanged = h.guardDirty = true;
            mark(it, 0);
        }
        if (h.firstMs != low->exchangeMs) mark(it, 0); // evicted, then admitted again
        h.firstMs = low->exchangeMs;
        if (!in.find(h.max, key)) {
            const auto high = in.last(h.min, h.max - 1, key);
            h.max = high ? high->id : h.min;
            mark(it, h.closed.size());
        }
    }
}

// Whole fills only. False when the sum cannot be represented.
bool ExecutionVolumeGroups::fold(Hours::iterator it, const ExecutionFill& f) {
    auto& h = it->second;
    auto& bar = h.open;
    if (!bar.fills) {
        bar = Bar{f.id, f.id, f.exchangeMs, f.exchangeMs, f.price, f.price, f.price, f.price, f.size, 1};
    } else {
        if (f.size > MaxInt - bar.satoshis || bar.fills == std::numeric_limits<uint32_t>::max())
            return false;
        bar.lastId = f.id;
        bar.lastMs = f.exchangeMs;
        bar.high = std::max(bar.high, f.price);
        bar.low = std::min(bar.low, f.price);
        bar.close = f.price;
        bar.satoshis += f.size;
        ++bar.fills;
    }
    mark(it, h.closed.size());
    ++folds_;
    if (bar.satoshis >= Threshold) { // the next group starts from zero
        h.closed.push_back(bar);
        ++closed_;
        bar = {};
    }
    return true;
}

void ExecutionVolumeGroups::drop(Hours::iterator it, size_t keep) {
    auto& h = it->second;
    if (keep < h.closed.size() || h.open.fills) mark(it, keep);
    closed_ -= h.closed.size() - keep;
    if (keep) h.closed.resize(keep);
    else std::vector<Bar>().swap(h.closed);
    h.open = {};
    if (keep) h.verified = h.closed.back().lastId;
    else h.verified.reset();
}

// Read consecutive ids back from the last group boundary that still stands.
void ExecutionVolumeGroups::rescan(Reader& in, Hours::iterator it, bool all) {
    auto& h = it->second;
    if (all) drop(it, 0);
    else if (h.dirtyFrom && h.verified && *h.dirtyFrom <= *h.verified) {
        const auto first = std::lower_bound(h.closed.begin(), h.closed.end(), *h.dirtyFrom,
                                            [](const Bar& bar, uint64_t id) { return bar.lastId < id; });
        drop(it, size_t(first - h.closed.begin()));
    }
    if (h.verified && *h.verified >= h.max) return;
    for (auto id = h.verified ? *h.verified + 1 : h.min;; ++id) {
        const auto fill = in.find(id, it->first);
        if (!fill || !fold(it, *fill)) return;
        h.verified = id;
        if (id == h.max) return;
    }
}

void ExecutionVolumeGroups::resolve(Reader& in) {
    // A fill of a later hour below a fill of an earlier hour implicates both.
    implicated_ = 0;
    std::optional<uint64_t> bound;
    for (auto& [key, h] : hours_) {
        h.implicated = bound && *bound > h.min;
        bound = std::max(bound.value_or(0), h.max);
    }
    bound.reset();
    for (auto it = hours_.rbegin(); it != hours_.rend(); ++it) {
        auto& h = it->second;
        if (bound && *bound < h.max) h.implicated = true;
        bound = std::min(bound.value_or(MaxId), h.min);
        if (h.implicated) ++implicated_;
    }

    for (auto it = hours_.begin(); it != hours_.end(); ++it) {
        auto& h = it->second;
        if (h.guardDirty) {
            const auto before = h.guardMs;
            h.guardMs.reset();
            if (h.min > 0)
                if (const auto guard = in.any(h.min - 1)) h.guardMs = guard->exchangeMs;
            if (h.guardMs != before) mark(it, h.closed.size());
            h.guardDirty = false;
        }
        const bool proved = h.guardMs && hourOf(*h.guardMs) < it->first && h.firstMs < MaxInt &&
            spans(*h.guardMs, h.firstMs + 1);
        const bool active = proved && !h.implicated;
        if (!active) drop(it, 0);
        else if (!h.active || h.minChanged || h.dirtyFrom) rescan(in, it, !h.active || h.minChanged);
        h.active = active;
        h.minChanged = false;
        h.dirtyFrom.reset();
    }
    for (auto it = hours_.begin(); it != hours_.end(); ++it) settle(in, it);
}

// What may be shown after the closed groups, once every origin is decided.
void ExecutionVolumeGroups::settle(Reader& in, Hours::iterator it) {
    auto& h = it->second;
    ++in.work.hours;
    auto state = h.implicated ? VolumeHourState::Withdrawn : VolumeHourState::Unproved;
    size_t shown = h.closed.size();
    if (h.active) {
        state = VolumeHourState::Broken;
        if (h.verified == h.max) {
            const auto next = h.max == MaxId ? firstIds_.end() : firstIds_.find(h.max + 1);
            if (next == firstIds_.end()) {
                if (live_ == h.max && in.latest() == h.max) state = VolumeHourState::Live;
            } else if (hours_.find(next->second)->second.active &&
                       (!h.open.fills || next->second - it->first == HourMs)) {
                // The next hour's proved origin is this hour's last fill. A
                // remainder is short only when that hour is the very next one.
                state = VolumeHourState::Complete;
            }
        }
        if (h.open.fills && state != VolumeHourState::Broken) ++shown;
    }
    if (state != h.state || shown != h.published) mark(it, h.closed.size());
    published_ = published_ - h.published + shown;
    h.state = state;
    h.published = uint32_t(shown);
    if (state == VolumeHourState::Live) liveHour_ = it->first;
    else if (liveHour_ == it->first) liveHour_.reset();
}

ExecutionVolumeGroups::Update ExecutionVolumeGroups::update(const Store& store, Session session,
                                                            const Evidence& e) {
    Update out;
    if (!current(session)) return out;
    if (!valid(e)) {
        out.result = Result::Invalid;
        return out;
    }
    Reader in{store, session, out.work};
    folds_ = 0;
    const auto fail = [&] {
        clear();
        active_ = false;
        out.result = Result::Inconsistent;
        out.changed.clear();
    };
    if (!in.current()) {
        fail();
        return out;
    }

    bool full = false;
    for (const auto r : e.uncovered) full |= uncover(r);
    for (const auto r : e.covered) full |= cover(r);
    while (coverage_.size() > MaxCoverageSpans) {
        coverage_.erase(coverage_.begin());
        out.coverageTrimmed = full = true;
    }
    for (const auto& fill : e.inserted) full |= !admit(fill);
    if (!e.withdrawn.empty() || !e.evicted.empty()) {
        lose(in, e);
        full = true;
    }
    live_ = e.liveEdge;

    if (full) {
        resolve(in);
    } else {
        // Only the appended hours and the two that can hold the live edge.
        if (liveHour_) touched_.push_back(*liveHour_);
        if (!hours_.empty()) touched_.push_back(hours_.rbegin()->first);
        std::sort(touched_.begin(), touched_.end());
        touched_.erase(std::unique(touched_.begin(), touched_.end()), touched_.end());
        for (const auto key : touched_)
            if (const auto it = hours_.find(key); it != hours_.end()) settle(in, it);
    }
    touched_.clear();

    // Every hour and every closed group holds at least one retained fill.
    if (corrupt_ || closed_ > store.retained() || hours_.size() > store.retained()) {
        fail();
        return out;
    }
    std::sort(changed_.begin(), changed_.end());
    changed_.erase(std::unique(changed_.begin(), changed_.end()), changed_.end());
    out.changed.reserve(changed_.size());
    for (const auto key : changed_) {
        uint32_t index = 0;
        if (const auto it = hours_.find(key); it != hours_.end()) {
            index = it->second.changedFrom.value_or(0);
            it->second.changedFrom.reset();
        }
        out.changed.push_back({key, index});
    }
    changed_.clear();
    out.work.folds = folds_;
    out.result = Result::Applied;
    return out;
}

VolumeHour ExecutionVolumeGroups::describe(Hours::const_iterator it) const {
    const auto& h = it->second;
    return {it->first, h.state, h.published, h.min, h.max, h.firstMs, h.guardMs, h.verified};
}

VolumeGroup ExecutionVolumeGroups::group(Hours::const_iterator it, size_t index) {
    const auto& h = it->second;
    const bool closed = index < h.closed.size();
    const auto& bar = closed ? h.closed[index] : h.open;
    const auto state = closed ? VolumeGroupState::Threshold
        : h.state == VolumeHourState::Complete ? VolumeGroupState::Short : VolumeGroupState::Forming;
    return {it->first, uint32_t(index), bar.fills, bar.firstId, bar.lastId, bar.firstMs, bar.lastMs,
            bar.open, bar.high, bar.low, bar.close, bar.satoshis, state};
}

std::optional<VolumeHour> ExecutionVolumeGroups::hourAtOrAfter(Session session, int64_t hourMs) const {
    if (!current(session)) return {};
    const auto it = hours_.lower_bound(hourMs);
    if (it == hours_.end()) return {};
    return describe(it);
}

std::optional<VolumeHour> ExecutionVolumeGroups::hourAtOrBefore(Session session, int64_t hourMs) const {
    if (!current(session)) return {};
    const auto it = hours_.upper_bound(hourMs);
    if (it == hours_.begin()) return {};
    return describe(std::prev(it));
}

size_t ExecutionVolumeGroups::groups(Session session, int64_t hourMs, uint32_t fromIndex,
                                     std::span<VolumeGroup> out) const {
    if (!current(session)) return 0;
    const auto it = hours_.find(hourMs);
    if (it == hours_.end() || fromIndex >= it->second.published) return 0;
    const auto n = std::min<size_t>(out.size(), it->second.published - fromIndex);
    for (size_t i = 0; i < n; ++i) out[i] = group(it, fromIndex + i);
    return n;
}

std::optional<VolumeGroup> ExecutionVolumeGroups::find(Session session, uint64_t id) const {
    if (!current(session)) return {};
    // A priced hour shares no id with any other hour's extent.
    auto first = firstIds_.upper_bound(id);
    if (first == firstIds_.begin()) return {};
    const auto it = hours_.find(std::prev(first)->second);
    const auto& h = it->second;
    if (!h.active || !h.verified || id > *h.verified) return {};
    const auto bar = std::lower_bound(h.closed.begin(), h.closed.end(), id,
                                      [](const Bar& b, uint64_t value) { return b.lastId < value; });
    const auto index = size_t(bar - h.closed.begin());
    if (index >= h.published) return {};
    return group(it, index);
}

bool ExecutionVolumeGroups::covered(Session session, TimeRange r) const {
    return current(session) && r.from < r.to && spans(r.from, r.to);
}

} // namespace sentinel::marketdata
