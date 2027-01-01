#include "LiveVolumeMap.hpp"
#include <algorithm>
#include <cmath>

namespace chart {
namespace {
using Group = LiveVolumeMap::Group;
using Hour = LiveVolumeMap::Hour;
using Gap = LiveVolumeMap::Gap;
using Delta = LiveVolumeMap::Delta;
using State = sentinel::marketdata::VolumeHourState;
using Closed = sentinel::marketdata::VolumeGroupState;
constexpr int64_t hourMs = sentinel::marketdata::ExecutionVolumeGroups::HourMs;
constexpr int64_t threshold = sentinel::marketdata::ExecutionVolumeGroups::Threshold;

bool priced(State state) { return state == State::Broken || state == State::Live || state == State::Complete; }

// What follows the hour's last group, when that is unpriced.
std::optional<Gap> tail(const Hour& hour) {
    switch (hour.state) {
    case State::Unproved: return Gap::Unverified;
    case State::Withdrawn: return Gap::Withdrawn;
    case State::Broken: return hour.verifiedThrough == hour.lastId ? Gap::Closing : Gap::Missing;
    case State::Live:
    case State::Complete: break;
    }
    return std::nullopt;
}

bool validHour(const Hour& hour) {
    return hour.hourMs >= 0 && hour.hourMs % hourMs == 0 && hour.firstId <= hour.lastId &&
           (priced(hour.state) || hour.groups == 0);
}

bool validPrices(const Group& g) {
    return g.low > 0 && g.low <= std::min(g.open, g.close) && g.high >= std::max(g.open, g.close) && g.satoshis > 0;
}

// Only the last group of an hour can be below 1 BTC, and only as the open
// remainder of a live hour or the witnessed remainder of a finished one.
bool validState(const Group& g, const Hour& hour) {
    if (g.state == Closed::Threshold) return g.satoshis >= threshold;
    if (g.satoshis >= threshold || g.index + 1 != hour.groups) return false;
    return g.state == Closed::Forming ? hour.state == State::Live : hour.state == State::Complete;
}

bool validGroup(const Group& g, const Hour& hour, uint32_t index) {
    const bool inHour = g.hourMs == hour.hourMs && g.firstId >= hour.firstId && g.lastId <= hour.lastId &&
                        g.firstMs >= hour.hourMs && g.firstMs < hour.hourMs + hourMs &&
                        g.lastMs >= hour.hourMs && g.lastMs < hour.hourMs + hourMs;
    return inHour && g.index == index && g.fills > 0 && g.firstId <= g.lastId &&
           g.lastId - g.firstId == uint64_t(g.fills - 1) && validPrices(g) && validState(g, hour);
}

const Delta* changeOf(std::span<const Delta> hours, int64_t hour) {
    const auto it = std::lower_bound(hours.begin(), hours.end(), hour,
                                     [](const Delta& d, int64_t at) { return d.hour.hourMs < at; });
    return it != hours.end() && it->hour.hourMs == hour ? &*it : nullptr;
}
} // namespace

void LiveVolumeMap::clear() {
    hours_.clear();
    runs_.clear();
    total_ = hidden_ = groups_ = 0;
    base_ = originSlot;
    tailGap_ = false;
    past_ = Past::None;
}

LiveVolumeMap::Outcome LiveVolumeMap::refuse() {
    Outcome out;
    out.dirtyFrom = before_.base;
    out.dirtyTo = before_.base + int64_t(before_.shown);
    clear();
    return out;
}

bool LiveVolumeMap::accepts(const Delta& d) const {
    if (!validHour(d.hour)) return false;
    if (d.removed) return true;
    if (d.firstIndex > d.fromIndex || d.fromIndex > d.hour.groups ||
        d.groups.size() > d.hour.groups - d.fromIndex) return false;
    const auto found = hours_.find(d.hour.hourMs);
    const Held* held = found == hours_.end() ? nullptr : &found->second;
    const Group* prior = nullptr;
    if (d.fromIndex > d.firstIndex) {
        // The kept part must already be here. A suffix cannot rebuild it.
        if (!held || d.firstIndex < held->first || d.fromIndex > held->end()) return false;
        prior = &held->groups[d.fromIndex - 1 - held->first];
    }
    uint32_t index = d.fromIndex;
    for (const auto& g : d.groups) {
        if (!validGroup(g, d.hour, index++) || (prior && g.firstId != prior->lastId + 1)) return false;
        prior = &g;
    }
    return true;
}

bool LiveVolumeMap::accepts(std::span<const Delta> hours) const {
    size_t held = groups_, count = hours_.size();
    const Delta* prior = nullptr;
    for (const auto& d : hours) {
        if ((prior && d.hour.hourMs <= prior->hour.hourMs) || !accepts(d)) return false;
        prior = &d;
        const auto found = hours_.find(d.hour.hourMs);
        const size_t old = found == hours_.end() ? 0 : found->second.groups.size();
        if (d.removed) {
            held -= old;
            count -= found != hours_.end();
            continue;
        }
        const size_t kept = d.fromIndex - d.firstIndex;
        held = held - old + kept + d.groups.size();
        count += found == hours_.end();
    }
    return held <= maxGroups && count <= maxHours;
}

// The cost is the groups that change. Groups left alone are not touched.
void LiveVolumeMap::put(const Delta& d, Work& work) {
    if (d.removed) {
        hours_.erase(d.hour.hourMs);
        return;
    }
    auto& held = hours_[d.hour.hourMs];
    held.meta = d.hour;
    auto& groups = held.groups;
    for (; !groups.empty() && held.first < d.firstIndex; ++held.first) groups.pop_front();
    const size_t keep = d.fromIndex > held.first ? std::min<size_t>(d.fromIndex - held.first, groups.size()) : 0;
    groups.erase(groups.begin() + std::ptrdiff_t(keep), groups.end());
    if (groups.empty()) held.first = d.fromIndex;
    groups.insert(groups.end(), d.groups.begin(), d.groups.end());
    work.written += d.groups.size();
}

// One pass over the hours. A gap is drawn only between two shown groups or
// after the newest one. Groups the worker holds outside the delivered run are
// a crop: nothing is drawn for them and nothing may be shown beyond them.
bool LiveVolumeMap::layout(Work& work) {
    runs_.clear();
    total_ = hidden_ = groups_ = 0;
    tailGap_ = false;
    past_ = Past::None;
    Laying at;
    const Held* prior = nullptr;
    for (const auto& [hour, held] : hours_) {
        ++work.laid;
        if (prior && held.meta.firstId != prior->meta.lastId + 1) at.note(Gap::Missing);
        if (!place(held, at)) return false;
        prior = &held;
    }
    if (!runs_.empty() && at.gap && !at.crop) {
        tailGap_ = true;
        tailWhy_ = at.why;
        ++total_;
    }
    hideOldest();
    return true;
}

// One hour: what it leaves out, its shown groups, then what follows them.
bool LiveVolumeMap::place(const Held& held, Laying& at) {
    const bool started = !runs_.empty();
    if (held.first > 0 || (held.groups.empty() && held.meta.groups)) {
        at.crop = started;
        if (!started) past_ = Past::Cropped;
    }
    if (!held.groups.empty()) {
        if (started && at.crop) return false; // two delivered runs
        const bool separated = started && at.gap;
        total_ += separated;
        runs_.push_back({&held, total_, separated, at.why});
        total_ += held.groups.size();
        groups_ += held.groups.size();
        at.gap = at.crop = false;
    }
    if (!runs_.empty() && held.end() < held.meta.groups) at.crop = true;
    if (const auto reason = tail(held.meta)) {
        if (runs_.empty() && past_ == Past::None) past_ = Past::Unpriced;
        at.note(*reason);
    }
    return true;
}

// The shown window is the newest maxPositions. It never starts on a gap.
void LiveVolumeMap::hideOldest() {
    if (total_ <= maxPositions) return;
    hidden_ = total_ - maxPositions;
    past_ = Past::Cropped;
    const auto run = runAt(hidden_);
    if (run != runs_.end() && run->gapBefore && run->start == hidden_ + 1) ++hidden_;
}

LiveVolumeMap::Runs::const_iterator LiveVolumeMap::runAt(size_t offset) const {
    auto run = std::upper_bound(runs_.begin(), runs_.end(), offset,
                                [](size_t at, const Run& r) { return at < r.start; });
    if (run == runs_.begin()) return run;
    --run;
    return offset < run->start + run->hour->groups.size() ? run : run + 1;
}

std::optional<size_t> LiveVolumeMap::offsetOf(uint64_t id) const {
    auto run = std::upper_bound(runs_.begin(), runs_.end(), id, [](uint64_t at, const Run& r) {
        return at < r.hour->groups.front().firstId;
    });
    if (run == runs_.begin()) return std::nullopt;
    --run;
    const auto& held = run->hour->groups;
    const auto group = std::lower_bound(held.begin(), held.end(), id,
                                        [](const Group& g, uint64_t at) { return g.lastId < at; });
    if (group == held.end() || group->firstId > id) return std::nullopt;
    return run->start + size_t(group - held.begin());
}

std::optional<int64_t> LiveVolumeMap::slotOf(uint64_t id) const {
    const auto offset = offsetOf(id);
    if (!offset || *offset < hidden_) return std::nullopt;
    return base_ + int64_t(*offset - hidden_);
}

const Group* LiveVolumeMap::find(uint64_t id) const {
    const auto slot = slotOf(id);
    return slot ? at(*slot).group : nullptr;
}

const Group* LiveVolumeMap::oldest() const {
    for (int64_t slot = base_; slot < endSlot(); ++slot)
        if (const auto entry = at(slot); entry.group) return entry.group;
    return nullptr;
}

const Group* LiveVolumeMap::newest() const {
    return runs_.empty() ? nullptr : &runs_.back().hour->groups.back();
}

const Group* LiveVolumeMap::confirmedNewest() const {
    if (runs_.empty() || tailGap_) return nullptr;
    const auto& last = hours_.rbegin()->second;
    return runs_.back().hour == &last && last.end() == last.meta.groups ? newest() : nullptr;
}

const Group* LiveVolumeMap::nearest(uint64_t id) const {
    const Group* below = nullptr;
    const auto first = oldest();
    if (!first) return nullptr;
    // The last shown group that starts at or below the id, else the first shown.
    for (auto run = runs_.rbegin(); run != runs_.rend() && !below; ++run) {
        const auto& held = run->hour->groups;
        auto group = std::upper_bound(held.begin(), held.end(), id,
                                      [](uint64_t at, const Group& g) { return at < g.firstId; });
        if (group != held.begin()) below = &*(group - 1);
    }
    return below && below->firstId >= first->firstId ? below : first;
}

std::optional<int64_t> LiveVolumeMap::pricedEnd() const {
    if (runs_.empty()) return std::nullopt;
    const auto& last = runs_.back();
    return base_ + int64_t(last.start + last.hour->groups.size() - hidden_);
}

size_t LiveVolumeMap::separators() const {
    size_t count = tailGap_;
    for (const auto& run : runs_) count += run.gapBefore && run.start > hidden_;
    return count;
}

std::optional<int64_t> LiveVolumeMap::slotAt(double position) {
    if (!std::isfinite(position)) return std::nullopt;
    const double slot = std::floor(position / double(unit));
    if (slot < double(minSlot) || slot >= double(maxSlot)) return std::nullopt;
    return int64_t(slot);
}

LiveVolumeMap::Entry LiveVolumeMap::at(int64_t slot) const {
    if (slot < base_ || slot >= endSlot()) return {};
    const size_t offset = size_t(slot - base_) + hidden_;
    if (tailGap_ && offset + 1 == total_) return {Entry::Kind::Gap, nullptr, tailWhy_};
    const auto run = runAt(offset);
    if (run == runs_.end()) return {};
    if (offset < run->start) return {Entry::Kind::Gap, nullptr, run->why};
    return {Entry::Kind::Group, &run->hour->groups[offset - run->start], {}};
}

std::optional<Gap> LiveVolumeMap::gapIn(int64_t from, int64_t to) const {
    const int64_t lo = std::max(from, base_), hi = std::min(to, endSlot());
    if (lo >= hi) return std::nullopt;
    const size_t begin = size_t(lo - base_) + hidden_, end = size_t(hi - base_) + hidden_;
    // A separator sits directly before a run, or after the last one.
    for (auto run = runAt(begin); run != runs_.end() && run->start <= end; ++run)
        if (run->gapBefore && run->start > begin && run->start - 1 < end) return run->why;
    if (tailGap_ && end == total_) return tailWhy_;
    return std::nullopt;
}

void LiveVolumeMap::remember(std::optional<uint64_t> anchor) {
    before_.runs.clear();
    for (const auto& run : runs_)
        before_.runs.push_back({run.hour->meta.hourMs, run.hour->first, run.hour->end(), run.start});
    before_.base = base_;
    before_.hidden = hidden_;
    before_.shown = positions();
    const auto first = oldest();
    before_.firstId = first ? first->firstId : 0;
    before_.lastId = first ? newest()->lastId : 0;
    before_.newestId = first ? newest()->firstId : 0;
    before_.gapAtEnd = tailGap_;
    before_.anchor = anchor ? slotOf(*anchor) : std::nullopt;
}

// The groups of one hour that an update left alone and that were shown before
// and are shown now: how many, the slot the first of them had, and how far the
// current base would move it.
std::optional<LiveVolumeMap::Kept> LiveVolumeMap::keptIn(const Run& run, const Mark& mark,
                                                         std::span<const Delta> hours) const {
    const auto* change = changeOf(hours, mark.hourMs);
    const uint32_t first = run.hour->first;
    const auto visibleFrom = [](uint32_t index, size_t start, size_t hidden) {
        return start >= hidden ? index : index + uint32_t(hidden - start);
    };
    const uint32_t from = std::max(visibleFrom(mark.first, mark.start, before_.hidden),
                                   visibleFrom(first, run.start, hidden_));
    const uint32_t to = std::min({mark.end, run.hour->end(), change ? change->fromIndex : UINT32_MAX});
    if (from >= to) return std::nullopt;
    const int64_t was = before_.base + int64_t(mark.start + (from - mark.first)) - int64_t(before_.hidden);
    const int64_t now = base_ + int64_t(run.start + (from - first)) - int64_t(hidden_);
    return Kept{was, now - was, to - from};
}

void LiveVolumeMap::gatherKept(std::span<const Delta> hours) {
    kept_.clear();
    auto mark = before_.runs.begin();
    for (const auto& run : runs_) {
        while (mark != before_.runs.end() && mark->hourMs < run.hour->meta.hourMs) ++mark;
        if (mark == before_.runs.end()) break;
        if (mark->hourMs != run.hour->meta.hourMs) continue;
        if (const auto kept = keptIn(run, *mark, hours)) kept_.push_back(*kept);
    }
}

// The anchored execution left the shown groups. The surviving group nearest
// to where it was stays exactly where it is. Nothing jumps to the newest edge.
void LiveVolumeMap::holdNeighbour(uint64_t anchor, Outcome& out) {
    out.anchorLost = true;
    const int64_t at = *before_.anchor;
    const Kept* best = nullptr;
    int64_t reach = 0, bestSlot = 0;
    for (const auto& kept : kept_) {
        const int64_t slot = std::clamp(at, kept.was, kept.was + int64_t(kept.count) - 1);
        const int64_t distance = slot > at ? slot - at : at - slot;
        if (best && distance >= reach) continue;
        best = &kept;
        reach = distance;
        bestSlot = slot;
    }
    if (best) {
        base_ -= best->shift;
        out.neighbour = this->at(bestSlot).group->firstId;
        return;
    }
    const auto* neighbour = nearest(anchor); // no group survived in place: a real one takes the slot
    out.neighbour = neighbour->firstId;
    base_ = at - int64_t(*offsetOf(neighbour->firstId) - hidden_);
}

// No group was left alone. An execution shown before and now keeps its slot,
// else older ids go to the left of the old slots and newer ids to the right.
void LiveVolumeMap::alignById() {
    const auto place = [&](size_t offset, int64_t slot) { base_ = slot - int64_t(offset - hidden_); };
    const auto shownAt = [&](uint64_t id) {
        const auto offset = offsetOf(id);
        return offset && *offset >= hidden_ ? offset : std::nullopt;
    };
    const int64_t end = before_.base + int64_t(before_.shown);
    if (!before_.shown) base_ = originSlot;
    else if (const auto same = shownAt(before_.firstId)) place(*same, before_.base);
    else if (const auto last = shownAt(before_.newestId)) place(*last, end - 1 - (before_.gapAtEnd ? 1 : 0));
    else if (newest()->lastId < before_.firstId) base_ = before_.base - int64_t(positions());
    else if (oldest()->firstId > before_.lastId) base_ = end;
    else base_ = before_.base;
}

bool LiveVolumeMap::align(std::span<const Delta> hours, std::optional<uint64_t> anchor, Outcome& out) {
    if (!oldest()) {
        base_ = before_.shown ? before_.base : originSlot;
        return true;
    }
    gatherKept(hours);
    const int64_t start = base_;
    const auto offset = before_.anchor ? offsetOf(*anchor) : std::nullopt;
    if (offset && *offset >= hidden_) base_ = *before_.anchor - int64_t(*offset - hidden_);
    else if (before_.anchor) holdNeighbour(*anchor, out);
    else if (!kept_.empty()) base_ -= kept_.front().shift; // the oldest survivor stays
    else alignById();
    for (const auto& kept : kept_)
        if (kept.shift + (base_ - start) != 0) out.work.moved += kept.count;
    return base_ >= minSlot && endSlot() <= maxSlot;
}

LiveVolumeMap::Outcome LiveVolumeMap::apply(std::span<const Delta> hours, bool reset,
                                            std::optional<uint64_t> anchor) {
    remember(anchor);
    const size_t held = groups_;
    if (reset) {
        hours_.clear();
        runs_.clear();
        before_.runs.clear(); // nothing survives a reset as the same group
        total_ = hidden_ = groups_ = 0;
        tailGap_ = false;
    }
    if (!accepts(hours)) return refuse();
    Outcome out;
    for (const auto& delta : hours) put(delta, out.work);
    if (!layout(out.work) || !align(hours, anchor, out)) return refuse();
    out.work.dropped = held + out.work.written - groups_;
    out.applied = true;
    out.dirtyFrom = std::min(before_.base, base_);
    out.dirtyTo = std::max(before_.base + int64_t(before_.shown), endSlot());
    return out;
}

} // namespace chart
