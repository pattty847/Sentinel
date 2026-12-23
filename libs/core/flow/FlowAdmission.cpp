#include "FlowAdmission.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>

namespace sentinel::flow::admission {
namespace {
int64_t minute(int64_t ms) { return ms / Minute * Minute; }
bool earlier(const flow::Trade& a, const flow::Trade& b) {
    const auto x = numericId(a.id), y = numericId(b.id);
    if (x && y) return *x < *y;
    if (x || y) return bool(x);
    return a.id < b.id;
}
}
bool timingOnly(const Execution& ws, uint32_t ns, const Execution& rest, uint32_t restNs) {
    if (ns >= 1'000'000 || restNs >= 1'000'000 || ws.ms / 1000 != rest.ms / 1000) return false;
    auto copy = ws;
    copy.ms = rest.ms;
    return copy == rest && (rest.ms - ws.ms) * 1'000'000 + restNs - ns == 1000;
}

// The REST bracket is evidence only. Preserve the journal print and L1's
// matching millisecond. A backfilled overlap always requires exact equality.
bool endpointTimingOnly(const Execution& ws, uint32_t ns, const fill::Entry& entry) {
    return !entry.backfilled && !entry.conflict() && entry.subMsNs && ws == entry.values.front() &&
           timingOnly(ws, ns, entry.values.front(), *entry.subMsNs);
}

std::optional<uint64_t> numericId(std::string_view text) {
    if (text.empty() || (text.size() > 1 && text.front() == '0')) return {};
    uint64_t n;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
    if (ec != std::errc{} || end != text.data() + text.size()) return {};
    return n;
}
bool reset(uint64_t highest, uint64_t candidate) {
    return highest > candidate && highest - candidate > 100'000;
}
bool inverted(const Execution& a, const Execution& b) {
    return a.id < b.id && a.ms > b.ms && a.ms - b.ms > 1000;
}
Execution execution(uint64_t id, const flow::Trade& t) {
    return {id, t.exchangeMs, t.price, t.size, t.side};
}
flow::Trade trade(const Execution& v) {
    return {std::to_string(v.id), v.ms, v.price, v.size, v.aggressor};
}
flow::Trade trade(const ::Trade& t) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t.timestamp.time_since_epoch()).count();
    return {t.trade_id, ms, t.price, t.size, t.side == AggressorSide::Buy ? Side::Buy :
        t.side == AggressorSide::Sell ? Side::Sell : Side::Unknown};
}
bool Evidence::contains(uint64_t id) const {
    if (!first || id < first->id || id > last->id) return false;
    const auto gap = std::upper_bound(gaps.begin(), gaps.end(), id,
        [](uint64_t x, const Gap& g) { return x < g.b.id; });
    return gap == gaps.end() || id <= gap->a.id;
}
std::optional<Observation> Evidence::bound(uint64_t id) const {
    if (!first || fractions.empty()) return {};
    if (first->id == id) return Observation{*first, fractions.at(0)};
    if (last->id == id) return Observation{*last, fractions.at(1)};
    const auto gap = std::lower_bound(gaps.begin(), gaps.end(), id,
        [](const Gap& g, uint64_t n) { return g.b.id < n; });
    if (gap == gaps.end()) return {};
    const auto offset = 2 + 2 * size_t(gap - gaps.begin());
    if (gap->a.id == id) return Observation{gap->a, fractions.at(offset)};
    if (gap->b.id == id) return Observation{gap->b, fractions.at(offset + 1)};
    return {};
}
std::optional<Observation> Collector::original(uint64_t id) const {
    const auto i = seen_.find(id);
    if (i == seen_.end() || !i->second.accepted) return {};
    return Observation{i->second.fields, i->second.ns};
}
Status Plan::status(int slot) const {
    const auto bit = uint64_t{1} << slot;
    return unrecorded & bit ? Status::Unrecorded : losses & bit ? Status::Partial : Status::Complete;
}
Collector::Collector(int64_t hour, const FlowScales& s, const fill::Index& catalog)
    : hour_(hour), catalog_(catalog), validator_(Minute, s.nativeTick, s.priceScale, s.baseScale, s.quoteScale) {}

void Collector::lose(int64_t ms) {
    if (ms >= hour_ && ms < hour_ + Hour) evidence_.losses |= uint64_t{1} << ((ms - hour_) / Minute);
}
void Collector::observe(const ::Trade& value, int64_t watermark, uint32_t sealWindowMs, bool duplicate,
                        std::vector<flow::Trade>* excluded) {
    auto t = trade(value);
    const auto ms = t.exchangeMs;
    if (ms < 0) return;
    const auto id = numericId(t.id);
    const bool local = ms >= hour_ && ms < hour_ + Hour;
    const bool late = watermark >= minute(ms) + Minute + sealWindowMs;
    const auto fields = execution(id.value_or(0), t);
    Seen* seen = nullptr;
    if (id) {
        auto [it, inserted] = seen_.try_emplace(*id, fields, value.subMsNs);
        seen = &it->second;
        if (!inserted && (seen->fields != fields || seen->ns != value.subMsNs)) {
            evidence_.conflicts.push_back({*id, minute(seen->fields.ms), minute(ms), Difference::Duplicate});
            lose(seen->fields.ms); lose(ms);
        }
        if (seen->accepted) return;
    }
    // The journal seed remembers IDs, not fields. A seeded duplicate can
    // be this scan's only copy of a trade accepted by an earlier scan.
    if (duplicate && !late) return;
    // A late print can first arrive well past its hour's seal. The scan
    // covering its receive hour records the comparison for that earlier hour.
    if (!local && (!late || ms >= hour_ || watermark < hour_)) return;
    if (late) {
        if (local && !duplicate) {
            ++evidence_.late;
            if (excluded) excluded->push_back(t);
        }
        if (id) {
            if (seen->checked) return;
            seen->checked = true;
            auto& range = evidence_.lateRange;
            if (!range) range = {*id, *id};
            range->first = std::min(range->first, *id);
            range->second = std::max(range->second, *id);
        }
    } else {
        if (!id || t.side == Side::Unknown) lose(ms);
        if (validator_.validate(t) != FlowBarBuilder::AddResult::Accepted) {
            ++evidence_.rejected;
            lose(ms);
            return;
        }
        if (seen) {
            seen->accepted = true;
            seen->fields = fields;
            seen->ns = value.subMsNs;
            if (evidence_.last && reset(evidence_.last->id, *id)) {
                lose(ms); lose(evidence_.last->ms);
                evidence_.conflicts.push_back({*id, minute(ms), minute(evidence_.last->ms), Difference::IdAnomaly});
            }
            if (!evidence_.last || *id > evidence_.last->id) evidence_.last = fields;
        }
        accepted_.push_back(std::move(t));
    }
    if (!id) return;
    const auto it = catalog_.ids.find(*id);
    if (it == catalog_.ids.end()) {
        if (late) {
            lateCopies_.push_back({fields, value.subMsNs});
            auto& range = evidence_.uncheckedRange;
            if (!range) range = {*id, *id};
            range->first = std::min(range->first, *id);
            range->second = std::max(range->second, *id);
        }
        return;
    }
    const auto& entry = it->second;
    if (endpointTimingOnly(fields, value.subMsNs, entry)) {
        if (!late) ++evidence_.endpointTimingDifferences;
        evidence_.conflicts.push_back({*id, minute(ms), minute(ms),
            late ? Difference::LateEndpointTiming : Difference::EndpointTiming});
        return;
    }
    for (const auto& v : entry.values) {
        if (!entry.conflict() && fields == v && entry.subMsNs == value.subMsNs) {
            if (late) evidence_.conflicts.push_back({*id, minute(ms), minute(ms), Difference::LateExact});
            continue;
        }
        auto kind = late ? Difference::Late : Difference::Accepted;
        if (late && entry.backfilled && !entry.conflict() && entry.subMsNs &&
            timingOnly(fields, value.subMsNs, v, *entry.subMsNs)) kind = Difference::Timing;
        evidence_.conflicts.push_back({*id, minute(ms), minute(v.ms), kind});
    }
}
Evidence Collector::bounds(const std::string& symbol) {
    if (!std::is_sorted(accepted_.begin(), accepted_.end(), earlier))
        std::stable_sort(accepted_.begin(), accepted_.end(), earlier);
    std::optional<Execution> previous, latest;
    for (const auto& t : accepted_) {
        const auto id = numericId(t.id);
        if (!id) continue;
        const auto v = execution(*id, t);
        if (!evidence_.first) evidence_.first = v;
        if (previous && *id > previous->id && *id - previous->id > 1)
            evidence_.gaps.push_back({symbol, *previous, v});
        if (latest && inverted(*latest, v)) {
            lose(v.ms); lose(latest->ms);
            evidence_.conflicts.push_back({v.id, minute(v.ms), minute(latest->ms), Difference::IdAnomaly});
        }
        if (!latest || v.ms > latest->ms) latest = v;
        previous = v;
    }
    auto& conflicts = evidence_.conflicts;
    std::sort(conflicts.begin(), conflicts.end());
    conflicts.erase(std::unique(conflicts.begin(), conflicts.end()), conflicts.end());
    if (evidence_.first) {
        auto& times = evidence_.fractions;
        times = {seen_.at(evidence_.first->id).ns, seen_.at(evidence_.last->id).ns};
        for (const auto& gap : evidence_.gaps) {
            times.push_back(seen_.at(gap.a.id).ns);
            times.push_back(seen_.at(gap.b.id).ns);
        }
    }
    return evidence_;
}
Tape Collector::admit(const Plan& plan, uint64_t revision) {
    Tape tape;
    tape.revision = revision;
    for (int i = 0; i < 60; ++i) tape.coverage[i] = plan.status(i);
    tape.executions = std::move(accepted_);
    if (!plan.suppressed.empty()) {
        std::erase_if(tape.executions, [&](const auto& t) {
            const auto id = numericId(t.id);
            if (!id) return false;
            const auto it = std::lower_bound(plan.suppressed.begin(), plan.suppressed.end(), *id,
                [](const auto& range, uint64_t n) { return range.second < n; });
            return it != plan.suppressed.end() && it->first <= *id;
        });
    }
    tape.rejected = evidence_.rejected;
    const auto journalSize = tape.executions.size();
    for (const auto id : plan.fills) {
        const auto& e = catalog_.ids.at(id);
        if (!e.backfilled || e.conflict() || evidence_.contains(id))
            throw std::logic_error("invalid flow fill membership");
        auto t = trade(e.values.front());
        if (t.exchangeMs < hour_ || t.exchangeMs >= hour_ + Hour)
            throw std::logic_error("misplaced flow fill");
        if (validator_.validate(t) != FlowBarBuilder::AddResult::Accepted) {
            ++tape.rejected;
            tape.coverage[(t.exchangeMs - hour_) / Minute] = Status::Partial;
        } else tape.executions.push_back(std::move(t));
    }
    if (journalSize != tape.executions.size())
        std::inplace_merge(tape.executions.begin(), tape.executions.begin() + ptrdiff_t(journalSize),
                           tape.executions.end(), earlier);
    return tape;
}
} // namespace sentinel::flow::admission
