#include "ProfileDataCache.hpp"
#include "flow/FlowRowStep.hpp"
#include "SentinelLogging.hpp"
#include <QDateTime>
#include <algorithm>

namespace p = sentinel::profile;
namespace f = sentinel::flow;
namespace {
int64_t hourOf(int64_t t) { return t / p::HourMs * p::HourMs; }
size_t profileBytes(const p::Profile& profile) {
    const auto& d = profile.data();
    return (d.timeCount.capacity() + d.buy.capacity() + d.sell.capacity()) * sizeof(int64_t) +
        d.firstHour.capacity() * sizeof(std::optional<p::RowRange>) +
        d.revisions.capacity() * sizeof(p::SlabRevision);
}
size_t slabBytes(const p::Slab& slab) {
    const auto& d = slab.data();
    return sizeof(slab) + d.key.grid.symbol.capacity() + d.occupied.capacity() / 8 +
        (d.buy.capacity() + d.sell.capacity()) * sizeof(int64_t) +
        d.minuteExtremes.capacity() * sizeof(std::optional<p::RowRange>) + d.minuteStates.capacity() * sizeof(p::MinuteState) +
        d.minutePrices.capacity() * sizeof(std::optional<p::PriceRange>);
}
p::MinuteState state(const f::chunks::FlowChunk& chunk, int64_t time) {
    const auto slot = (time - chunk.key.startMs) / p::MinuteMs;
    for (const auto& run : chunk.coverage) {
        if (slot < run.fromSlot || slot >= run.toSlot) continue;
        if (run.status == f::chunks::Status::Complete) return p::MinuteState::Complete;
        if (run.status == f::chunks::Status::Partial) return p::MinuteState::Partial;
        if (run.status == f::chunks::Status::Unrecorded) return p::MinuteState::Unrecorded;
    }
    throw std::invalid_argument("profile chunk lacks sealed minute coverage");
}
std::optional<f::FlowBar> minuteBar(const f::chunks::FlowChunk& c, int64_t time) {
    const auto slot = (time - c.key.startMs) / p::MinuteMs;
    const auto it = std::lower_bound(c.slot.begin(), c.slot.end(), slot);
    if (it == c.slot.end() || *it != slot) return {};
    const auto i = size_t(it - c.slot.begin());
    const auto& g = c.grids[c.grid.empty() ? 0 : c.grid[i]];
    f::FlowBar b;
    b.startMs = time; b.timeframeMs = p::MinuteMs;
    b.priceScale = g.priceScale; b.baseScale = g.baseScale; b.quoteScale = g.quoteScale;
    const auto tick = g.rowTickUnits * int64_t(c.key.priceStep);
    b.nativeTick = double(tick) / g.priceScale;
    b.open = double(c.open[i]) / g.priceScale; b.high = double(c.high[i]) / g.priceScale;
    b.low = double(c.low[i]) / g.priceScale; b.close = double(c.close[i]) / g.priceScale;
    b.lowRow = recording::floorDiv(c.low[i], tick);
    b.baseVolume = c.baseVol[i]; b.quoteVolume = c.quoteVol[i];
    b.buyVol = c.buyVol[i]; b.sellVol = c.sellVol[i]; b.delta = b.buyVol - b.sellVol;
    b.count = c.count[i];
    if (c.rowBegin.empty()) throw std::invalid_argument("profile requires flow.rows");
    for (auto r = c.rowBegin[i]; r < c.rowBegin[i + 1]; ++r) {
        const auto& v = c.row[r];
        b.rows.push_back({c.offset[r], v.bidVol, v.askVol, v.bidCount, v.askCount});
    }
    return b;
}
std::vector<p::SlabRevision> revisions(std::span<const p::Slab* const> slabs) {
    std::vector<p::SlabRevision> out;
    for (const auto* s : slabs) out.push_back({s->data().key.periodStart, s->data().key.periodLen, s->data().revision});
    return out;
}
int64_t lastDataMinuteEnd(std::span<const p::Slab* const> slabs) {
    // The cache supplies chronological slabs. Read retained minute extrema, so
    // sealed data survives chunk eviction and empty live minutes cannot move the edge.
    for (auto it = slabs.rbegin(); it != slabs.rend(); ++it) {
        const auto& d = (*it)->data();
        for (size_t minute = d.minuteExtremes.size(); minute-- > 0;)
            if (d.minuteExtremes[minute]) return d.key.periodStart + int64_t(minute + 1) * p::MinuteMs;
    }
    return 0;
}
}
ProfileDataCache::MemoryApprox ProfileDataCache::approxMemory() const {
    MemoryApprox out;
    out.slabBytes = bytes_; out.slabBudget = budget_;
    for (const auto& [key, held] : results_) {
        if (held.result.profile) out.foldedBytes += profileBytes(*held.result.profile);
        if (held.prefix && held.prefix != held.result.profile) out.prefixBytes += profileBytes(*held.prefix);
        if (held.result.periods) {
            out.periodBytes += held.result.periods->capacity() * sizeof(ProfilePeriod);
            for (const auto& period : *held.result.periods)
                out.periodBytes += period.rows.capacity() * sizeof(p::RowRange);
        }
    }
    for (const auto& [key, live] : live_) {
        out.liveRowBytes += live.bar.rows.capacity() * sizeof(f::Row);
        out.liveNotableBytes += live.bar.notable.capacity() * sizeof(f::Notable);
    }
    return out;
}
void ProfileDataCache::live(const std::string& symbol, f::FlowViewBar bar) {
    const auto t = bar.bar.startMs;
    if (bar.bar.timeframeMs != p::MinuteMs || t % p::MinuteMs ||
        t + p::MinuteMs <= liveFrom_[symbol] || retiredHours_.contains({symbol, hourOf(t)})) return;
    const HourKey key{symbol, t};
    const auto old = live_.find(key);
    if (old != live_.end() && (old->second.revision > bar.revision ||
        (old->second.revision == bar.revision && old->second.complete >= bar.complete))) return;
    live_[key] = std::move(bar);
    liveRevisions_[{symbol, hourOf(t)}] = ++revision_;
    dirtyHours_.insert(hourOf(t));
}
void ProfileDataCache::resetLive() {
    for (const auto& [key, revision] : liveRevisions_) dirtyHours_.insert(key.second);
    live_.clear(); liveRevisions_.clear();
}
void ProfileDataCache::retention(const std::string& symbol, int64_t from) {
    liveFrom_[symbol] = std::max(liveFrom_[symbol], from);
    std::erase_if(live_, [&](const auto& e) {
        if (e.first.first != symbol || e.first.second + p::MinuteMs > from) return false;
        liveRevisions_[{symbol, hourOf(e.first.second)}] = ++revision_;
        dirtyHours_.insert(hourOf(e.first.second));
        return true;
    });
    std::erase_if(liveRevisions_, [&](const auto& e) { return e.first.first == symbol && e.first.second + p::HourMs <= from; });
    std::erase_if(retiredHours_, [&](const auto& k) { return k.first == symbol && k.second + p::HourMs <= from; });
}
void ProfileDataCache::clear() {
    slabs_.clear(); lru_.clear(); results_.clear(); live_.clear(); liveRevisions_.clear();
    selected_.clear(); pending_.clear(); availability_.clear(); invalidations_.clear();
    retiredHours_.clear(); liveFrom_.clear(); bytes_ = 0;
    followed_.clear(); failed_.clear(); dirtyHours_.clear(); dirtyAll_ = true;
    activeGrid_.reset(); activeSpecs_.clear();
}
void ProfileDataCache::cancelSelection() {
    resetLive(); results_.clear(); selected_.clear(); pending_.clear(); discardProvisional({}); evict();
    follow({}); activeGrid_.reset(); activeSpecs_.clear(); dirtyAll_ = true;
}
void ProfileDataCache::discardProvisional(const std::set<Key>& selected) {
    for (auto it = slabs_.begin(); it != slabs_.end();) {
        if (!selected.contains(it->first) && it->second.slab->data().coverage.building()) {
            bytes_ -= it->second.bytes; lru_.erase(it->second.lru); it = slabs_.erase(it);
        } else ++it;
    }
}
void ProfileDataCache::setBudget(size_t bytes) { budget_ = bytes; evict(); }
void ProfileDataCache::evict() {
    for (auto it = lru_.end(); bytes_ > budget_ && it != lru_.begin();) {
        --it;
        const auto node = slabs_.find(*it);
        if (selected_.contains(node->first) || node->second.slab->data().coverage.building()) continue;
        bytes_ -= node->second.bytes;
        slabs_.erase(node); it = lru_.erase(it);
    }
}
std::shared_ptr<const p::Slab> ProfileDataCache::slab(const p::Grid& grid, int64_t start, int64_t len,
                                                    f::FlowChunkCache& chunks) {
    const Key key{grid.symbol, grid.profileTick, grid.priceScale, grid.baseScale, start, len};
    const auto old = slabs_.find(key);
    if (old != slabs_.end() && !dirty(start, start + len)) return old->second.slab;
    ++revalidations_;
    const auto available = availability_.find(grid.symbol);
    const auto* a = available == availability_.end() ? nullptr : &available->second;
    const auto before = oldest(grid.symbol);
    std::vector<Source> sources;
    std::map<int64_t, f::FlowChunkCache::Body> bodies;
    for (auto h = hourOf(start); h < start + len; h += p::HourMs) {
        const protocol::chunks::Key ck{"coinbase:" + grid.symbol, "flow.rows", p::MinuteMs, 1, h};
        const auto entry = chunks.inspect(ck);
        const auto epoch = a ? a->epoch(ck) : entry ? entry->epoch : 0;
        const bool listed = a ? a->contains(ck) : bool(entry);
        const auto invalidation = invalidations_.find({grid.symbol, h});
        const auto stamp = invalidation == invalidations_.end() ? 0 : invalidation->second;
        const auto liveRevision = liveRevisions_.find({grid.symbol, h});
        Source source; source.hour = h; source.epoch = epoch; source.listed = listed;
        source.invalidation = stamp; source.unrecordedBefore = std::clamp(before, h, h + p::HourMs);
        if (entry && !entry->hidden && listed && entry->epoch == epoch) {
            source.hash = entry->hash; source.readable = true; bodies[h] = entry->body;
        } else if (!entry && a && listed && old != slabs_.end()) {
            // Availability has no per-key hashes. Within one listed epoch the
            // build's hash remains authoritative until a revision/hide event.
            for (const auto& previous : old->second.sources)
                if (previous.hour == h && previous.readable && previous.epoch == epoch && previous.invalidation == stamp) {
                    source.hash = previous.hash; source.readable = true; break;
                }
        }
        if (!source.readable && liveRevision != liveRevisions_.end()) source.liveRevision = liveRevision->second;
        sources.push_back(source);
    }
    if (old != slabs_.end() && old->second.sources == sources) {
        for (const auto& source : sources) if (source.listed && !source.readable) pending_.insert(source.hour);
        lru_.splice(lru_.begin(), lru_, old->second.lru);
        return old->second.slab;
    }
    // A changed slab must be reconstructed from all of its source hours. A
    // remembered hash validates an unchanged slab, but is not a decoded body.
    for (auto& source : sources) {
        if (bodies.contains(source.hour)) {
            if (source.hour + p::HourMs > liveFrom_[grid.symbol]) retiredHours_.insert({grid.symbol, source.hour});
        } else {
            source.readable = false; source.hash = 0;
            if (source.listed) pending_.insert(source.hour);
        }
    }
    std::vector<std::optional<f::FlowBar>> bars(size_t(len / p::MinuteMs));
    std::vector<p::MinuteInput> input;
    for (int64_t t = start; t < start + len; t += p::MinuteMs) {
        auto& bar = bars[size_t((t - start) / p::MinuteMs)];
        auto coverage = t < before ? p::MinuteState::Unrecorded : p::MinuteState::Live;
        if (const auto body = bodies.find(hourOf(t)); body != bodies.end()) {
            coverage = state(*body->second, t);
            bar = minuteBar(*body->second, t);
            live_.erase({grid.symbol, t});
        } else if (coverage == p::MinuteState::Live && !retiredHours_.contains({grid.symbol, hourOf(t)})) {
            const auto live = live_.find({grid.symbol, t});
            if (live != live_.end()) bar = live->second.bar;
        }
        input.push_back({t, coverage, bar ? &*bar : nullptr});
    }
    auto value = std::make_shared<const p::Slab>(p::buildSlab({grid, start, len}, input, ++revision_));
    ++builds_;
    if (old != slabs_.end()) {
        bytes_ -= old->second.bytes; lru_.erase(old->second.lru); slabs_.erase(old);
    }
    lru_.push_front(key);
    const auto bytes = slabBytes(*value) + sizeof(Node) + sizeof(Key) + sizeof(void*) * 8 + sources.capacity() * sizeof(Source);
    slabs_.emplace(key, Node{value, std::move(sources), bytes, lru_.begin()}); bytes_ += bytes;
    return value;
}
ProfileResult ProfileDataCache::fold(const p::Grid& grid, const p::ProfileSpec& spec,
                                    const std::vector<const p::Slab*>& slabs) {
    auto& held = results_[{grid.symbol, grid.profileTick, grid.priceScale, grid.baseScale, spec.t0, spec.t1 - spec.t0}];
    if (held.unrecorded) held = {};
    const auto rev = revisions(slabs);
    if (held.result.profile && held.result.profile->data().revisions == rev) return held.result;
    const auto end = std::find_if(slabs.begin(), slabs.end(), [](auto* s) { return s->data().coverage.building(); });
    const auto prefixCount = size_t(end - slabs.begin());
    const auto prefixTo = end == slabs.end() ? spec.t1 : (*end)->data().key.periodStart;
    const auto prefixSlabs = std::span(slabs).first(prefixCount);
    if (!held.prefix || held.prefix->data().revisions != revisions(prefixSlabs)) {
        held.prefix = std::make_shared<const p::Profile>(p::fold(grid, {spec.t0, prefixTo, spec.periodLen}, prefixSlabs));
        ++folds_;
    }
    auto value = held.prefix;
    if (prefixTo < spec.t1) {
        auto tail = p::fold(grid, {prefixTo, spec.t1, spec.periodLen}, std::span(slabs).subspan(prefixCount));
        value = std::make_shared<const p::Profile>(p::merge(*held.prefix, tail));
        ++folds_;
    }
    held.result = {value, p::statistics(*value, p::Measure::Time), p::statistics(*value, p::Measure::Volume),
                   lastDataMinuteEnd(slabs), profilePeriods(slabs), {}};
    sLog_Probe("profile.fold", "t0=" << spec.t0 << " slabs=" << slabs.size() << " periods=" << held.result.periods->size());
    return held.result;
}
ProfileSnapshot ProfileDataCache::compose(const p::Grid& grid, const std::vector<p::ProfileSpec>& specs,
                                          f::FlowChunkCache& chunks, const std::function<bool()>& cancelled) {
    ProfileSnapshot out; out.symbol = grid.symbol;
    follow(grid.symbol);
    if (activeGrid_ != grid || activeSpecs_ != specs) dirtyAll_ = true;
    if (dirtyAll_) { selected_.clear(); pending_.clear(); }
    else for (const auto hour : dirtyHours_) pending_.erase(hour);
    std::set<Key> sessions;
    for (const auto& spec : specs) {
        if (cancelled && cancelled()) throw ProfileCompositionCancelled{};
        if (spec.periodLen <= 0 || spec.periodLen % p::MinuteMs || spec.t0 % p::MinuteMs ||
            spec.t1 % p::MinuteMs || spec.t0 < 0 || spec.t1 <= spec.t0)
            throw std::invalid_argument("invalid profile cache range");
        const Key session{grid.symbol, grid.profileTick, grid.priceScale, grid.baseScale, spec.t0, spec.t1 - spec.t0};
        if (dirtyAll_) sessions.insert(session);
        if (!dirty(spec.t0, spec.t1)) {
            const auto held = results_.find(session);
            if (held != results_.end()) { out.profiles.push_back(held->second.result); continue; }
        }
        if (spec.t1 <= oldest(grid.symbol)) {
            out.profiles.push_back(unrecorded(grid, spec));
            continue;
        }
        std::vector<std::shared_ptr<const p::Slab>> owners;
        std::vector<const p::Slab*> pointers;
        for (auto t = spec.t0; t < spec.t1; t += spec.periodLen) {
            if (cancelled && cancelled()) throw ProfileCompositionCancelled{};
            const auto len = std::min(spec.periodLen, spec.t1 - t);
            selected_.emplace(grid.symbol, grid.profileTick, grid.priceScale, grid.baseScale, t, len);
            owners.push_back(slab(grid, t, len, chunks)); pointers.push_back(owners.back().get());
        }
        out.profiles.push_back(fold(grid, spec, pointers));
    }
    nakedLevels(grid, out);
    if (dirtyAll_) {
        std::erase_if(results_, [&](const auto& e) { return !sessions.contains(e.first); });
        discardProvisional(selected_);
    }
    activeGrid_ = grid; activeSpecs_ = specs; dirtyAll_ = false; dirtyHours_.clear();
    evict();
    out.slabBytes = bytes_; out.slabBudget = budget_; out.slabCount = slabs_.size();
    out.chunkBytes = chunks.stats().bytes; out.chunkWantedBytes = chunks.stats().wantedBytes;
    out.folds = folds_; out.builds = builds_; out.revalidations = revalidations_; out.levelScans = levelScans_;
    return out;
}

void ProfileDataCache::nakedLevels(const p::Grid& grid, ProfileSnapshot& out) {
    // Every compose, on this worker: a later revision anywhere can end an earlier line. The
    // timeline is the selection's held slabs; a period with none (unrecorded) is unknown.
    if (!levels_) return; // Naked off: no scan at all
    std::vector<p::TimelinePeriod> timeline;
    for (const auto& result : out.profiles) {
        const auto& spec = result.profile->data().spec;
        for (auto t = spec.t0; t < spec.t1; t += spec.periodLen) {
            const auto len = std::min(spec.periodLen, spec.t1 - t);
            const auto slab = slabs_.find({grid.symbol, grid.profileTick, grid.priceScale, grid.baseScale, t, len});
            timeline.push_back({t, len, slab == slabs_.end() ? nullptr : slab->second.slab.get()});
        }
    }
    // Only finished sessions: the wall clock is past their end (the developing session can
    // hold a trade in its last minute, so the data's own edge is no proof it ended).
    const auto now = clock_ ? clock_() : QDateTime::currentMSecsSinceEpoch();
    for (auto& result : out.profiles) {
        const auto end = result.profile->data().spec.t1;
        if (end > now) continue;
        result.nakedTime = p::nakedLevels(result.time, grid.profileTick, end, timeline);
        result.nakedVolume = p::nakedLevels(result.volume, grid.profileTick, end, timeline);
        levelScans_ += 2;
    }
}
bool ProfileDataCache::dirty(int64_t from, int64_t to) const {
    const auto it = dirtyHours_.lower_bound(hourOf(from));
    return dirtyAll_ || (it != dirtyHours_.end() && *it < to);
}
void ProfileDataCache::follow(const std::string& symbol) {
    if (followed_ == symbol) return;
    followed_ = symbol; dirtyAll_ = true; dirtyHours_.clear();
    // Invalidation identities are meaningful only while following a symbol.
    // Drop its warm slabs too: a later visit cannot validate missed revisions.
    slabs_.clear(); lru_.clear(); selected_.clear(); pending_.clear(); results_.clear(); bytes_ = 0;
    invalidations_.clear(); failed_.clear(); availability_.clear();
}
void ProfileDataCache::sourceChanged(const protocol::chunks::Key& key) {
    if (key.instrument == "coinbase:" + followed_ && key.channel == "flow.rows" &&
        key.levelMs == p::MinuteMs && key.priceStep == 1) dirtyHours_.insert(key.startMs);
}
void ProfileDataCache::failed(const protocol::chunks::Key& key) {
    if (key.instrument != "coinbase:" + followed_ || key.channel != "flow.rows" ||
        key.levelMs != p::MinuteMs || key.priceStep != 1) return;
    const auto a = availability_.find(followed_);
    failed_[{followed_, key.startMs}] = a == availability_.end() ? 0 : a->second.epoch(key);
}
void ProfileDataCache::resetFailures() { failed_.clear(); }
void ProfileDataCache::availability(const protocol::chunks::Availability& a) {
    const auto symbol = a.instrument.substr(9);
    follow(symbol);
    const auto old = availability_.find(symbol);
    if (old != availability_.end() && old->second == a) return;
    std::erase_if(failed_, [&](const auto& e) {
        const protocol::chunks::Key key{a.instrument, "flow.rows", p::MinuteMs, 1, e.first.second};
        return !a.contains(key) || e.second != a.epoch(key);
    });
    availability_[symbol] = a; dirtyAll_ = true; retention(symbol, a.liveFromMs);
}
void ProfileDataCache::invalidate(const protocol::chunks::Key& key) {
    if (key.instrument == "coinbase:" + followed_ && key.channel == "flow.rows" &&
        key.levelMs == p::MinuteMs && key.priceStep == 1) {
        invalidations_[{followed_, key.startMs}] = ++revision_;
        sourceChanged(key);
    }
}
int64_t ProfileDataCache::oldest(const std::string& symbol) const {
    const auto a = availability_.find(symbol);
    if (a == availability_.end()) return 0;
    const protocol::chunks::Key key{"coinbase:" + symbol, "flow.rows", p::MinuteMs, 1, 0};
    const auto* level = a->second.level(key);
    return level && level->oldestMs ? *level->oldestMs : a->second.liveFromMs;
}
std::vector<int64_t> ProfileDataCache::pendingHours(size_t limit,
                                                   const std::function<bool(int64_t)>& blocked) const {
    std::vector<int64_t> out;
    for (auto it = pending_.rbegin(); it != pending_.rend() && out.size() < limit; ++it) {
        if (failed_.contains({followed_, *it}) || (blocked && blocked(*it))) continue;
        out.push_back(*it);
    }
    std::reverse(out.begin(), out.end()); return out;
}
ProfileResult ProfileDataCache::unrecorded(const p::Grid& grid, const p::ProfileSpec& spec) {
    auto& held = results_[{grid.symbol, grid.profileTick, grid.priceScale, grid.baseScale, spec.t0, spec.t1 - spec.t0}];
    if (held.unrecorded) return held.result;
    std::vector<p::Slab> slabs;
    for (auto t = spec.t0; t < spec.t1; t += spec.periodLen) {
        const auto len = std::min(spec.periodLen, spec.t1 - t);
        std::vector<p::MinuteInput> input;
        for (auto m = t; m < t + len; m += p::MinuteMs) input.push_back({m, p::MinuteState::Unrecorded, nullptr});
        slabs.push_back(p::buildSlab({grid, t, len}, input, ++revision_));
    }
    std::vector<const p::Slab*> pointers;
    for (const auto& slab : slabs) pointers.push_back(&slab);
    auto profile = std::make_shared<const p::Profile>(p::fold(grid, spec, pointers)); ++folds_;
    held = {{profile, p::statistics(*profile, p::Measure::Time), p::statistics(*profile, p::Measure::Volume), 0,
             profilePeriods(pointers), {}}, {}, true};
    return held.result;
}
