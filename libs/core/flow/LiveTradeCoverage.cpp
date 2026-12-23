#include "LiveTradeCoverage.hpp"
#include "roller/TradeRecordWindow.hpp"
#include <algorithm>

namespace sentinel::flow {
namespace {
using namespace admission;
constexpr auto Window = roller::TradeRecordWindow::Capacity;
constexpr int64_t Grace = 10'000;
int64_t minute(int64_t ms) { return ms / Minute * Minute; }

void span(std::set<int64_t>& losses, int64_t a, int64_t b, int64_t keepFrom) {
    if (b < a) std::swap(a, b);
    // A clock jump must not allocate a minute for every historical bucket.
    for (auto t = minute(std::max({a, keepFrom, b - 2 * Day})); t <= b; t += Minute)
        losses.insert(t);
}
}

void LiveTradeCoverage::lose(int64_t ms) {
    if (ms >= 0) permanent_.insert(minute(ms));
}

bool LiveTradeCoverage::observe(const ::Trade& t, bool excluded, bool duplicate) {
    const auto id = admission::numericId(t.trade_id);
    if (!id) {
        if (!t.trade_id.empty() && t.trade_id.find_first_not_of("0123456789") == std::string::npos)
            lose(admission::trade(t).exchangeMs); // overflow or noncanonical numeric id
        return !duplicate && !excluded;
    }
    const auto v = admission::execution(*id, admission::trade(t));
    const auto previous = recent_.find(*id);
    if (previous != recent_.end()) {
        if (previous->second.value != v || previous->second.ns != t.subMsNs) {
            lose(previous->second.value.ms); lose(v.ms);
            dirty_ = true;
        }
        return false;
    }
    if (duplicate) return false;
    if (!excluded) {
        const auto fill = fills_.find(*id);
        if (fill != fills_.end() && (fill->second.value != v || fill->second.ns != t.subMsNs)) {
            // An accepted WS copy supplants an installed
            // fill. Do not lose a field conflict when splitting the gap.
            lose(fill->second.value.ms); lose(v.ms);
        }
    }
    if (recent_.size() >= Window) {
        recent_.erase(order_.front());
        order_.pop_front();
    }
    order_.push_back(*id);
    recent_.emplace(*id, Print{v, t.subMsNs, excluded});
    if (v.aggressor == Side::Unknown) lose(v.ms);
    if (excluded) dirty_ = true;
    return !excluded;
}

void LiveTradeCoverage::disconnected(int64_t receive) {
    if (!down_ && receive >= 0) down_ = receive;
}

void LiveTradeCoverage::gap(const Print& a, const Print& b, int64_t since, bool disconnect) {
    if (b.value.id <= a.value.id) return;
    if (admission::inverted(a.value, b.value) ||
        (b.value.id - a.value.id > 1 && (b.value.id == UINT64_MAX || gaps_.size() >= Window))) {
        span(permanent_, a.value.ms, b.value.ms, 0);
        return;
    }
    if (b.value.id - a.value.id > 1) {
        gaps_.emplace(a.value.id, Candidate{a, b, since, disconnect});
        dirty_ = true;
    }
}

void LiveTradeCoverage::accept(const ::Trade& t, int64_t receive) {
    const auto id = admission::numericId(t.trade_id);
    if (!id) return;
    const auto& print = recent_.at(*id);
    if (!high_ || *id > high_->value.id) {
        if (high_) gap(*high_, print, receive, down_.has_value());
        else if (down_) span(permanent_, *down_, print.value.ms, 0);
        high_ = print;
        down_.reset();
        return;
    }
    if (admission::reset(high_->value.id, *id)) {
        lose(high_->value.ms); lose(print.value.ms);
        return;
    }
    const auto it = gaps_.lower_bound(*id);
    if (it == gaps_.begin()) return;
    const auto prev = std::prev(it);
    const auto old = prev->second;
    if (*id >= old.b.value.id) return;
    gaps_.erase(prev);
    dirty_ = true;
    gap(old.a, print, old.since, old.disconnect);
    gap(print, old.b, old.since, old.disconnect);
}

std::optional<LiveTradeCoverage::Execution> LiveTradeCoverage::takeFill(uint64_t id) {
    const auto it = fills_.find(id);
    if (it == fills_.end()) return {};
    auto value = it->second.value;
    fills_.erase(it);
    return value;
}

void LiveTradeCoverage::resolve(Candidate& c, const admission::State& state,
                                std::map<uint64_t, Print>& next) {
    const auto& index = *state.catalog;
    const auto& a = c.a.value;
    const auto& b = c.b.value;
    c.resolved = false;
    if (state.unavailable) { c.conflict = true; return; }
    c.conflict = std::any_of(state.damaged.begin(), state.damaged.end(),
        [&](const auto& p) { return p.a <= b.id && p.b >= a.id; });
    for (const auto* endpoint : {&c.a, &c.b}) {
        auto it = index.ids.find(endpoint->value.id);
        if (it == index.ids.end()) continue;
        const auto& entry = it->second;
        if (entry.conflict() || entry.values.front() != endpoint->value ||
            (endpoint->ns < 1'000'000 && entry.subMsNs != endpoint->ns &&
             !admission::endpointTimingOnly(endpoint->value, endpoint->ns, entry))) {
            c.conflict = true;
            for (const auto& v : entry.values) lose(v.ms);
        }
    }
    if (c.conflict) return;
    std::vector<fill::Interval> resolved;
    for (const auto& r : index.goneRanges)
        if (r.first < b.id && r.last > a.id)
            resolved.push_back({std::max(r.first, a.id + 1), std::min(r.last, b.id - 1)});
    for (auto it = index.ids.upper_bound(a.id); it != index.ids.end() && it->first < b.id; ++it) {
        const auto& [id, entry] = *it;
        const auto& v = entry.values.front();
        const auto seen = recent_.find(id);
        const auto differs = seen != recent_.end() &&
            (seen->second.value != v || seen->second.ns != entry.subMsNs) &&
            !(seen->second.late && entry.subMsNs &&
              admission::timingOnly(seen->second.value, seen->second.ns, v, *entry.subMsNs));
        if (!entry.backfilled || entry.conflict() || differs ||
            admission::inverted(a, v) || admission::inverted(v, b) || next.size() >= Window) {
            c.conflict = true;
            for (const auto& field : entry.values) lose(field.ms);
            if (differs) lose(seen->second.value.ms);
            continue;
        }
        next.emplace(id, Print{v, entry.subMsNs.value_or(UINT32_MAX)});
        resolved.push_back({id, id});
    }
    std::sort(resolved.begin(), resolved.end(), [](auto l, auto r) { return l.first < r.first; });
    uint64_t cursor = a.id + 1;
    for (auto r : resolved) {
        if (r.first > cursor) break;
        cursor = std::max(cursor, r.last + 1);
    }
    c.resolved = !c.conflict && cursor == b.id;
}

LiveTradeCoverage::Update LiveTradeCoverage::refresh(const std::string& symbol, int64_t receive,
        int64_t keepFrom, const std::shared_ptr<const admission::State>& state) {
    Update out;
    const auto revision = state ? state->revision : 0;
    for (auto it = gaps_.begin(); it != gaps_.end();) {
        const auto& c = it->second;
        if (std::max(c.a.value.ms, c.b.value.ms) < keepFrom) {
            it = gaps_.erase(it);
            dirty_ = true;
        } else ++it;
    }
    if (dirty_ || revision_ != revision) {
        std::map<uint64_t, Print> next;
        for (auto& [id, c] : gaps_) {
            c.resolved = c.conflict = false;
            if (state && state->catalog) resolve(c, *state, next);
        }
        for (const auto& [id, before] : fills_)
            if (!next.contains(id) || next.at(id) != before) out.withdraw.push_back(before.value);
        for (const auto& [id, after] : next)
            if (!fills_.contains(id) || fills_.at(id) != after) out.insert.push_back(after.value);
        fills_.swap(next);
        revision_ = revision;
        dirty_ = false;
    }
    permanent_.erase(permanent_.begin(), permanent_.lower_bound(keepFrom));
    out.losses = permanent_;
    if (down_) span(out.losses, *down_, std::max(*down_, receive), keepFrom);
    for (auto& [id, c] : gaps_) {
        if (c.resolved) continue;
        const bool due = receive >= c.since && receive - c.since >= Grace;
        if (c.disconnect || c.conflict || due)
            span(out.losses, c.a.value.ms, c.b.value.ms, keepFrom);
        if (!c.conflict && due && (c.sent == INT64_MIN || receive - c.sent >= admission::Hour)) {
            out.open.push_back({symbol, c.a.value, c.b.value});
            c.sent = receive;
        }
    }
    return out;
}
} // namespace sentinel::flow
