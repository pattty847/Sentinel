#include "ProfileDataCache.hpp"
#include "flow/FlowRowStep.hpp"
#include <algorithm>

namespace p = sentinel::profile;
namespace f = sentinel::flow;
namespace {
int64_t hourOf(int64_t t) { return t / p::HourMs * p::HourMs; }
size_t slabBytes(const p::Slab& slab) {
    const auto& d = slab.data();
    return sizeof(slab) + d.key.grid.symbol.capacity() + d.occupied.capacity() / 8 +
        (d.buy.capacity() + d.sell.capacity()) * sizeof(int64_t) +
        d.minuteExtremes.capacity() * sizeof(std::optional<p::RowRange>);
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
}
void ProfileDataCache::resetLive() {
    live_.clear(); liveRevisions_.clear();
}
void ProfileDataCache::retention(const std::string& symbol, int64_t from) {
    liveFrom_[symbol] = std::max(liveFrom_[symbol], from);
    std::erase_if(live_, [&](const auto& e) {
        if (e.first.first != symbol || e.first.second + p::MinuteMs > from) return false;
        liveRevisions_[{symbol, hourOf(e.first.second)}] = ++revision_;
        return true;
    });
    std::erase_if(liveRevisions_, [&](const auto& e) { return e.first.first == symbol && e.first.second + p::HourMs <= from; });
    std::erase_if(retiredHours_, [&](const auto& k) { return k.first == symbol && k.second + p::HourMs <= from; });
}
void ProfileDataCache::clear() {
    slabs_.clear(); lru_.clear(); results_.clear(); live_.clear(); liveRevisions_.clear();
    retiredHours_.clear(); liveFrom_.clear(); bytes_ = 0;
}
void ProfileDataCache::cancelSelection() {
    resetLive(); results_.clear(); discardProvisional({});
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
        if (node->second.slab->data().coverage.building()) continue;
        bytes_ -= node->second.bytes;
        slabs_.erase(node); it = lru_.erase(it);
    }
}
std::shared_ptr<const p::Slab> ProfileDataCache::slab(const p::Grid& grid, int64_t start, int64_t len,
                                                    f::FlowChunkCache& chunks) {
    const Key key{grid.symbol, grid.profileTick, grid.priceScale, grid.baseScale, start, len};
    std::vector<Source> sources;
    std::map<int64_t, f::FlowChunkCache::Body> bodies;
    for (auto h = hourOf(start); h < start + len; h += p::HourMs) {
        const protocol::chunks::Key ck{"coinbase:" + grid.symbol, "flow.rows", p::MinuteMs, 1, h};
        const auto entry = chunks.inspect(ck);
        auto body = chunks.read(ck);
        const auto liveRevision = liveRevisions_.find({grid.symbol, h});
        sources.push_back({h, entry ? entry->hash : 0, entry ? entry->epoch : 0,
                           liveRevision == liveRevisions_.end() ? 0 : liveRevision->second, bool(body)});
        if (body) {
            bodies[h] = std::move(body);
            if (h + p::HourMs > liveFrom_[grid.symbol]) retiredHours_.insert({grid.symbol, h});
        }
    }
    const auto old = slabs_.find(key);
    if (old != slabs_.end() && old->second.sources == sources) {
        lru_.splice(lru_.begin(), lru_, old->second.lru);
        return old->second.slab;
    }
    std::vector<std::optional<f::FlowBar>> bars(size_t(len / p::MinuteMs));
    std::vector<p::MinuteInput> input;
    for (int64_t t = start; t < start + len; t += p::MinuteMs) {
        auto& bar = bars[size_t((t - start) / p::MinuteMs)];
        auto coverage = p::MinuteState::Live;
        if (const auto body = bodies.find(hourOf(t)); body != bodies.end()) {
            coverage = state(*body->second, t);
            bar = minuteBar(*body->second, t);
            live_.erase({grid.symbol, t});
        } else if (!retiredHours_.contains({grid.symbol, hourOf(t)})) {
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
    held.result = {value, p::statistics(*value, p::Measure::Time), p::statistics(*value, p::Measure::Volume)};
    return held.result;
}
ProfileSnapshot ProfileDataCache::compose(const p::Grid& grid, const std::vector<p::ProfileSpec>& specs,
                                          f::FlowChunkCache& chunks) {
    ProfileSnapshot out; out.symbol = grid.symbol;
    std::set<Key> selected, sessions;
    for (const auto& spec : specs) {
        if (spec.periodLen <= 0 || spec.periodLen % p::MinuteMs || spec.t0 % p::MinuteMs ||
            spec.t1 % p::MinuteMs || spec.t0 < 0 || spec.t1 <= spec.t0)
            throw std::invalid_argument("invalid profile cache range");
        sessions.emplace(grid.symbol, grid.profileTick, grid.priceScale, grid.baseScale, spec.t0, spec.t1 - spec.t0);
        std::vector<std::shared_ptr<const p::Slab>> owners;
        std::vector<const p::Slab*> pointers;
        for (auto t = spec.t0; t < spec.t1; t += spec.periodLen) {
            const auto len = std::min(spec.periodLen, spec.t1 - t);
            selected.emplace(grid.symbol, grid.profileTick, grid.priceScale, grid.baseScale, t, len);
            owners.push_back(slab(grid, t, len, chunks)); pointers.push_back(owners.back().get());
        }
        out.profiles.push_back(fold(grid, spec, pointers));
    }
    std::erase_if(results_, [&](const auto& e) { return !sessions.contains(e.first); });
    discardProvisional(selected);
    evict();
    out.slabBytes = bytes_; out.slabBudget = budget_; out.slabCount = slabs_.size();
    out.chunkBytes = chunks.stats().bytes; out.chunkWantedBytes = chunks.stats().wantedBytes;
    out.folds = folds_; out.builds = builds_;
    return out;
}
