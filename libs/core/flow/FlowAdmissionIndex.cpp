#include "FlowAdmission.hpp"
#include "Crc32.hpp"
#include <QCryptographicHash>
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace sentinel::flow::admission {
namespace {
using nlohmann::json;
void check(bool ok) {
    if (!ok) throw std::runtime_error("invalid flow idgaps index");
}
uint64_t digest(const json& data) {
    const auto body = data.dump();
    const auto bytes = QCryptographicHash::hash(QByteArrayView(body.data(), body.size()), QCryptographicHash::Sha256);
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= uint64_t(uint8_t(bytes[i])) << (i * 8);
    return value;
}
json bound(const std::optional<Execution>& x) {
    if (!x) return nullptr;
    return json::array({x->id, x->ms, x->price, x->size, unsigned(x->aggressor)});
}
std::optional<Execution> parseBound(const json& v) {
    if (v.is_null()) return {};
    Execution x{v.at(0), v.at(1), v.at(2), v.at(3), Side(v.at(4).get<unsigned>())};
    check(x.ms >= 0 && std::isfinite(x.price) && x.price > 0 && std::isfinite(x.size) && x.size > 0 &&
          unsigned(x.aggressor) <= 2);
    return x;
}
json pins(const std::vector<Pin>& values) {
    auto out = json::array();
    for (const auto& p : values) out.push_back({p.a, p.b, p.revision, p.manifestSha256});
    return out;
}
std::vector<Pin> parsePins(const std::string& symbol, const json& list) {
    std::vector<Pin> out;
    for (const auto& v : list) {
        Pin p{symbol, v.at(0), v.at(1), v.at(2), v.at(3)};
        check(p.b > p.a && p.b - p.a > 1 && p.b < UINT64_MAX && p.revision && p.manifestSha256.size() == 64 &&
              p.manifestSha256.find_first_not_of("0123456789abcdef") == std::string::npos);
        out.push_back(std::move(p));
    }
    return out;
}
json encode(const Evidence& e) {
    auto gaps = json::array(), conflicts = json::array();
    for (const auto& gap : e.gaps) gaps.push_back({bound(gap.a), bound(gap.b)});
    for (const auto& c : e.conflicts) conflicts.push_back({c.id, c.minute, c.other, int(c.kind)});
    return {{"raw", e.prefix}, {"first", bound(e.first)}, {"last", bound(e.last)}, {"gaps", gaps},
            {"late_range", e.lateRange ? json(*e.lateRange) : json(nullptr)}, {"conflicts", conflicts},
            {"unchecked_range", e.uncheckedRange ? json(*e.uncheckedRange) : json(nullptr)}, {"bound_ns", e.fractions},
            {"losses", e.losses}, {"unrecorded", e.unrecorded}, {"late", e.late}, {"rejected", e.rejected},
            {"endpoint_timing_differences", e.endpointTimingDifferences}, {"regressions", e.regressions}};
}
json encode(const Plan& p) {
    json data = {{"before", bound(p.before)}, {"after", bound(p.after)},
            {"pins", pins(p.pins)}, {"damaged", pins(p.damaged)}, {"losses", p.losses},
            {"unrecorded", p.unrecorded}, {"timing_differences", p.timingDifferences},
            {"fill_rejected", p.fillRejected}, {"rejected_minutes", p.rejectedMinutes}, {"payload", p.payload}};
    if (!p.suppressed.empty()) data["suppressed"] = p.suppressed;
    if (!p.duplicates.sources.empty()) {
        data["checked_hours"] = p.duplicates.sources;
        auto& conflicts = data["duplicate_conflicts"] = json::array();
        for (const auto& c : p.duplicates.differences) conflicts.push_back({c.id, c.minute, c.other});
    }
    if (!p.observers.empty()) data["observers"] = p.observers;
    return data;
}
uint64_t sealIdentity(const Evidence& e, const Plan& p) { return digest({encode(e), encode(p)}); }

int64_t floorHour(int64_t ms) { return ms / Hour * Hour; }
uint64_t mask(int64_t start, int64_t lo, int64_t hi) {
    if (lo > hi) std::swap(lo, hi);
    if (lo >= start + Hour || hi < start) return 0;
    const auto first = (std::max(lo, start) - start) / Minute;
    const auto end = (std::min(hi, start + Hour - 1) - start) / Minute + 1;
    return ((uint64_t{1} << end) - 1) ^ ((uint64_t{1} << first) - 1);
}
bool overlaps(const Pin& p, uint64_t a, uint64_t b) { return p.a <= b && p.b >= a; }
void addPins(Plan& plan, const State& state, uint64_t a, uint64_t b) {
    for (const auto& p : state.catalog->pins)
        if (overlaps(p, a, b)) plan.pins.push_back(p);
    for (const auto& p : state.damaged)
        if (overlaps(p, a, b)) plan.damaged.push_back(p);
}
void uniquePins(std::vector<Pin>& pins) {
    std::sort(pins.begin(), pins.end(), [](const auto& a, const auto& b) {
        return std::tie(a.a, a.b, a.revision, a.manifestSha256) < std::tie(b.a, b.b, b.revision, b.manifestSha256);
    });
    pins.erase(std::unique(pins.begin(), pins.end()), pins.end());
}
} // namespace

void Plan::seal(const Evidence& e) {
    uniquePins(pins);
    uniquePins(damaged);
    std::sort(fills.begin(), fills.end());
    fills.erase(std::unique(fills.begin(), fills.end()), fills.end());
    // The payload digest excludes coverage and neighbouring bounds. A new
    // right witness can re-encode the summary without replaying this hour.
    payload = digest({e.prefix, fills, fills.empty() ? json(nullptr) : admission::pins(pins)});
    if (!suppressed.empty()) {
        std::sort(suppressed.begin(), suppressed.end());
        size_t count = 0;
        for (const auto& range : suppressed) {
            if (count && suppressed[count - 1].second >= range.first)
                suppressed[count - 1].second = std::max(range.second, suppressed[count - 1].second);
            else suppressed[count++] = range;
        }
        suppressed.resize(count);
        payload = digest({payload, suppressed});
    }
    identity = sealIdentity(e, *this);
}

int64_t State::replayEnd(int64_t from, int64_t to) const {
    if (from >= to) return from;
    auto it = replayThrough.lower_bound(to);
    if (it == replayThrough.begin()) return from;
    return std::clamp(std::prev(it)->second, from, to);
}

DuplicateChecks State::duplicateTargets() const {
    DuplicateChecks result;
    if (std::none_of(hours.begin(), hours.end(), [](const auto& h) { return h.second.uncheckedRange; }))
        return result;
    // Query just the overlapping accepted ranges. Prefix maxima keep this
    // valid even when a reset or reused ID makes ranges overlap.
    struct Range { uint64_t first, last, high; int64_t hour; };
    std::vector<Range> ranges;
    for (const auto& [h, e] : hours) if (e.first)
        ranges.push_back({e.first->id, e.last->id, e.last->id, h});
    std::sort(ranges.begin(), ranges.end(), [](const auto& a, const auto& b) {
        return std::tie(a.first, a.hour) < std::tie(b.first, b.hour);
    });
    for (size_t i = 1; i < ranges.size(); ++i) ranges[i].high = std::max(ranges[i-1].high, ranges[i].last);
    for (const auto& [observer, e] : hours) if (e.uncheckedRange) {
        const auto [lo, hi] = *e.uncheckedRange;
        auto i = std::lower_bound(ranges.begin(), ranges.end(), lo,
            [](const auto& range, auto id) { return range.high < id; });
        for (; i != ranges.end() && i->first <= hi; ++i) {
            if (i->hour == observer || i->last < lo) continue;
            result[observer].sources.emplace_back(i->hour, hours.at(i->hour).prefix);
        }
    }
    return result;
}

void State::resolve(const std::string& symbol, DuplicateChecks checks) {
    plans.clear(); open.clear();
    for (const auto& [id, entry] : catalog->ids) for (const auto& v : entry.values) {
        auto& end = replayThrough[floorHour(v.ms)];
        end = std::max(end, v.ms / Minute * Minute + Minute);
    }
    std::vector<Gap> gaps;
    std::vector<fill::Interval> membership;
    struct Run { Execution first, last; };
    std::vector<Run> acceptedRuns;
    std::optional<Execution> left, highest;
    std::set<uint64_t> blocked;
    int64_t previous = -Hour;
    for (const auto& [start, e] : hours) {
        auto& p = plans[start];
        p.unrecorded = e.unrecorded;
        p.losses = e.losses;
        if (start != previous + Hour || e.unrecorded == AllMinutes) left.reset();
        p.before = left;
        if (e.first) {
            // Carry the product high across scan boundaries. An apparent
            // new low range after a reset cannot schedule repairs either.
            if (highest && reset(highest->id, e.first->id)) {
                const auto other = floorHour(highest->ms);
                plans.at(other).losses |= mask(other, highest->ms, highest->ms);
                blocked.insert(e.first->id);
                auto last = e.first->ms;
                for (const auto& gap : e.gaps) if (reset(highest->id, gap.a.id)) {
                    blocked.insert(gap.a.id);
                    last = std::max(last, gap.a.ms);
                }
                if (reset(highest->id, e.last->id)) {
                    blocked.insert(e.last->id);
                    last = std::max(last, e.last->ms);
                }
                p.losses |= mask(start, e.first->ms, last);
            }
            if (!highest || highest->id < e.last->id) highest = e.last;
            if (left && e.first->id > left->id && e.first->id - left->id > 1)
                gaps.push_back({symbol, *left, *e.first});
            if (left && e.first->id <= left->id) {
                p.losses |= mask(start, e.first->ms, e.first->ms);
                plans.at(floorHour(left->ms)).losses |= mask(floorHour(left->ms), left->ms, left->ms);
            }
            auto cursor = *e.first;
            for (const auto& gap : e.gaps) {
                acceptedRuns.push_back({cursor, gap.a});
                cursor = gap.b;
            }
            acceptedRuns.push_back({cursor, *e.last});
            gaps.insert(gaps.end(), e.gaps.begin(), e.gaps.end());
            addPins(p, *this, e.first->id, e.last->id);
            left = e.last;
        }
        if (e.lateRange) addPins(p, *this, e.lateRange->first, e.lateRange->second);
        previous = start;
    }
    std::optional<Execution> right;
    for (auto it = hours.rbegin(); it != hours.rend(); ++it) {
        const auto& [start, e] = *it;
        auto& p = plans.at(start);
        if (start + Hour != previous || e.unrecorded == AllMinutes) right.reset();
        p.after = right;
        const auto lo = p.before ? p.before : e.first;
        const auto hi = p.after ? p.after : e.last;
        // A print exactly at the start can share its timestamp with lower
        // IDs. Prove [start, end) strictly from the outside on both sides.
        const auto first = lo ? lo->ms / Minute * Minute + Minute : start + Hour;
        const auto last = hi ? hi->ms / Minute * Minute - 1 : start - 1;
        p.losses |= first <= last ? AllMinutes ^ mask(start, first, last) : AllMinutes;
        if (e.first) right = e.first;
        previous = start;
    }
    std::set<std::pair<int64_t, uint64_t>> timed;
    const auto mark = [&](int64_t ms) {
        if (auto it = plans.find(floorHour(ms)); it != plans.end()) it->second.losses |= mask(it->first, ms, ms);
    };
    for (auto& [observer, proof] : checks) {
        const auto source = std::pair{observer, hours.at(observer).prefix};
        for (const auto& c : proof.differences) {
            blocked.insert(c.id);
            for (auto ms : {c.minute, c.other}) {
                mark(ms);
                auto it = plans.find(floorHour(ms));
                if (it == plans.end()) continue;
                auto& seen = it->second.observers;
                if (seen.empty() || seen.back() != source) seen.push_back(source);
                auto& end = replayThrough[it->first];
                end = std::max(end, ms + Minute);
            }
        }
        plans.at(observer).duplicates = std::move(proof);
    }
    // One binary search per sparse fill, even during a full backfill. Merge
    // overlapping accepted runs from anomalous hours conservatively.
    std::sort(acceptedRuns.begin(), acceptedRuns.end(),
        [](const auto& a, const auto& b) { return a.first.id < b.first.id; });
    // Distinct runs within one hour never overlap. An ID observed in more
    // than one accepting hour is necessarily a conflict. Keep the earlier
    // hour once. No comparison window is needed across a long disconnect.
    for (auto i = acceptedRuns.begin(); i != acceptedRuns.end(); ++i) {
        membership.push_back({i->first.id, i->last.id});
        for (auto j = std::next(i); j != acceptedRuns.end() && j->first.id <= i->last.id; ++j) {
            const auto lo = j->first.id, hi = std::min(i->last.id, j->last.id);
            const auto later = floorHour(std::max(i->first.ms, j->first.ms));
            plans.at(later).suppressed.emplace_back(lo, hi);
            for (const auto& run : {*i, *j}) {
                const auto start = floorHour(run.first.ms);
                const auto a = lo == run.last.id ? run.last.ms : run.first.ms;
                const auto b = hi == run.first.id ? run.first.ms : run.last.ms;
                plans.at(start).losses |= mask(start, a, b);
            }
        }
    }
    size_t runs = 0;
    for (auto range : membership) {
        if (runs && membership[runs - 1].last >= range.first)
            membership[runs - 1].last = std::max(membership[runs - 1].last, range.last);
        else membership[runs++] = range;
    }
    membership.resize(runs);
    const auto accepted = [&](uint64_t id) {
        const auto it = std::lower_bound(membership.begin(), membership.end(), id,
            [](const auto& r, uint64_t n) { return r.last < n; });
        return it != membership.end() && it->first <= id;
    };
    // Reconnect snapshots can repeat an accepted endpoint or excluded trade
    // after the original scan sealed. Against a single verified REST copy the
    // two permitted relationships (exact and +1 µs) identify distinct WS
    // timestamps. Mixing them is a genuine conflict, even across scans.
    std::set<uint64_t> endpointTiming, lateExact;
    for (const auto& [start, e] : hours) for (const auto& c : e.conflicts) {
        if (c.kind == Difference::EndpointTiming) endpointTiming.insert(c.id);
        if (c.kind == Difference::LateExact) lateExact.insert(c.id);
    }
    for (const auto& [start, e] : hours) for (const auto& c : e.conflicts) {
        if (c.kind == Difference::EndpointTiming) continue;
        if (c.kind == Difference::LateEndpointTiming && endpointTiming.contains(c.id)) continue;
        if (c.kind == Difference::LateExact && !endpointTiming.contains(c.id)) continue;
        if (c.kind == Difference::Timing && !accepted(c.id) && !lateExact.contains(c.id)) {
            timed.emplace(floorHour(c.other), c.id);
            continue;
        }
        mark(c.minute); mark(c.other);
        blocked.insert(c.id);
        if (auto i = plans.find(floorHour(c.other)); i != plans.end()) addPins(i->second, *this, c.id, c.id);
    }
    for (const auto& gap : gaps) {
        const auto& [product, a, b] = gap;
        const auto low = std::min(a.ms, b.ms), high = std::max(a.ms, b.ms);
        const auto touched = [&](auto fn) {
            for (auto i = plans.lower_bound(floorHour(low)); i != plans.end() && i->first <= high; ++i)
                fn(i->first, i->second);
        };
        touched([&](auto, auto& p) { addPins(p, *this, a.id, b.id); });
        // No unsigned addition until both the ordering and the REST cursor
        // have been checked. Sparse gone ranges can span almost all of u64.
        const bool damagedGap = std::any_of(damaged.begin(), damaged.end(),
            [&](const Pin& pin) { return overlaps(pin, a.id, b.id); });
        const auto inside = std::upper_bound(membership.begin(), membership.end(), a.id,
            [](uint64_t n, const auto& range) { return n < range.last; });
        const bool overlap = inside != membership.end() && inside->first < b.id;
        const bool invalid = b.id <= a.id || b.id == UINT64_MAX || inverted(a, b) || damagedGap || overlap ||
            blocked.contains(a.id) || blocked.contains(b.id);
        bool conflict = false;
        std::vector<fill::Interval> resolved;
        if (!invalid) {
            for (const auto& r : catalog->goneRanges)
                if (r.first < b.id && r.last > a.id)
                    resolved.push_back({std::max(r.first, a.id + 1), std::min(r.last, b.id - 1)});
            for (auto i = catalog->ids.upper_bound(a.id); i != catalog->ids.end() && i->first < b.id; ++i) {
                const auto& [id, entry] = *i;
                const auto& v = entry.values.front();
                auto where = plans.find(floorHour(v.ms));
                if (!entry.backfilled || entry.conflict() || blocked.contains(id) ||
                    where == plans.end() || inverted(a, v) || inverted(v, b)) {
                    conflict = true;
                    for (const auto& value : entry.values) mark(value.ms);
                    continue;
                }
                if (accepted(id)) continue;
                where->second.fills.push_back(id);
                // touched() already pinned all intersecting hours. A permitted
                // sub-second inversion can place the fill just outside one.
                if (where->first < floorHour(low) || where->first > floorHour(high))
                    addPins(where->second, *this, a.id, b.id);
                resolved.push_back({id, id});
                if (timed.contains({where->first, id})) ++where->second.timingDifferences;
            }
        }
        std::sort(resolved.begin(), resolved.end(), [](auto x, auto y) { return x.first < y.first; });
        uint64_t next = a.id + 1;
        for (auto r : resolved) {
            if (r.first > next) break;
            next = std::max(next, r.last + 1);
        }
        if (invalid || conflict || next < b.id) {
            touched([&](auto start, auto& p) { p.losses |= mask(start, low, high); });
            if (!invalid && !conflict) open.push_back(gap);
        }
    }
    for (auto& [start, p] : plans) {
        const auto& e = hours.at(start);
        if (!p.damaged.empty()) p.losses = AllMinutes;
        if (!p.pins.empty() || !p.damaged.empty()) replayThrough[start] = start + Hour;
        p.seal(e);
    }
}

json locatorPins(const DayIndex& index, int64_t day) {
    std::vector<Pin> proof;
    for (auto i = index.lower_bound(day); i != index.end() && i->first < day + Day; ++i) {
        const auto& plan = i->second.plan;
        proof.insert(proof.end(), plan.pins.begin(), plan.pins.end());
        proof.insert(proof.end(), plan.damaged.begin(), plan.damaged.end());
    }
    uniquePins(proof);
    return pins(proof);
}
std::vector<Pin> readLocatorPins(const std::string& symbol, const json& raw) {
    auto proof = parsePins(symbol, raw);
    uniquePins(proof);
    check(pins(proof) == raw);
    return proof;
}

std::string encodeDay(const std::string& symbol, int64_t day, uint64_t rule, const DayIndex& index) {
    json root{{"version", 2}, {"product", symbol}, {"day", day}, {"rule", rule}, {"hours", json::array()}};
    for (const auto& [hour, value] : index) {
        root["hours"].push_back({{"start", hour}, {"accepted", encode(value.evidence)},
            {"dependencies", encode(value.plan)}, {"identity", value.plan.identity}});
    }
    const auto body = root.dump();
    root["crc"] = sentinel::crc32(body.data(), body.size());
    return root.dump();
}

DayIndex decodeDay(const std::string& symbol, int64_t day, uint64_t rule, std::span<const uint8_t> raw) {
    const auto root = json::parse(raw);
    DayIndex out;
    for (const auto& item : root.at("hours")) {
        const auto hour = item.at("start").get<int64_t>();
        check(hour >= day && hour < day + Day && hour % Hour == 0);
        const auto valid = [&](const Execution& x) { return floorHour(x.ms) == hour; };
        const auto& fields = item.at("accepted");
        auto& saved = out[hour];
        auto& e = saved.evidence;
        e.prefix = fields.at("raw");
        e.first = parseBound(fields.at("first"));
        e.last = parseBound(fields.at("last"));
        check(bool(e.first) == bool(e.last));
        if (e.first) check(valid(*e.first) && valid(*e.last) && e.first->id <= e.last->id);
        for (const auto& gap : fields.at("gaps")) {
            auto a = parseBound(gap.at(0)), b = parseBound(gap.at(1));
            check(e.first && a && b && valid(*a) && valid(*b) && a->id >= e.first->id && b->id <= e.last->id &&
                  a->id < b->id && b->id - a->id > 1 && (e.gaps.empty() || e.gaps.back().b.id <= a->id));
            e.gaps.push_back({symbol, *a, *b});
        }
        if (!fields.at("late_range").is_null()) {
            e.lateRange = fields.at("late_range").get<std::pair<uint64_t, uint64_t>>();
            check(e.lateRange->first <= e.lateRange->second);
        }
        if (!fields.at("unchecked_range").is_null()) {
            e.uncheckedRange = fields.at("unchecked_range").get<std::pair<uint64_t, uint64_t>>();
            check(e.lateRange && e.lateRange->first <= e.uncheckedRange->first &&
                e.uncheckedRange->first <= e.uncheckedRange->second && e.uncheckedRange->second <= e.lateRange->second);
        }
        e.fractions = fields.at("bound_ns").get<std::vector<uint32_t>>();
        check(e.fractions.size() == (e.first ? 2 + 2 * e.gaps.size() : 0));
        for (auto ns : e.fractions) check(ns < 1'000'000 || ns == UINT32_MAX);
        for (const auto& c : fields.at("conflicts")) {
            const auto kind = c.at(3).get<int>();
            check(kind >= 0 && kind <= int(Difference::LateExact));
            Conflict conflict{c.at(0), c.at(1), c.at(2), Difference(kind)};
            check(conflict.minute >= 0 && conflict.other >= 0 &&
                  conflict.minute % Minute == 0 && conflict.other % Minute == 0);
            if (conflict.kind == Difference::EndpointTiming)
                check(e.contains(conflict.id) && floorHour(conflict.minute) == hour && conflict.minute == conflict.other);
            e.conflicts.push_back(conflict);
        }
        e.losses = fields.at("losses");
        e.unrecorded = fields.at("unrecorded");
        e.late = fields.at("late");
        e.rejected = fields.at("rejected");
        e.endpointTimingDifferences = fields.at("endpoint_timing_differences");
        check(e.endpointTimingDifferences == std::count_if(e.conflicts.begin(), e.conflicts.end(),
            [](const auto& c) { return c.kind == Difference::EndpointTiming; }));
        e.regressions = fields.at("regressions");
        const auto& deps = item.at("dependencies");
        auto& p = saved.plan;
        p.before = parseBound(deps.at("before"));
        p.after = parseBound(deps.at("after"));
        check((!p.before || p.before->ms < hour) && (!p.after || p.after->ms >= hour + Hour));
        p.pins = parsePins(symbol, deps.at("pins"));
        p.damaged = parsePins(symbol, deps.at("damaged"));
        p.losses = deps.at("losses");
        p.unrecorded = deps.at("unrecorded");
        if (deps.contains("checked_hours")) {
            p.duplicates.sources = deps.at("checked_hours").get<decltype(p.duplicates.sources)>();
            for (const auto& c : deps.at("duplicate_conflicts")) {
                Conflict conflict{c.at(0), c.at(1), c.at(2), Difference::Duplicate};
                check(e.uncheckedRange && conflict.id >= e.uncheckedRange->first && conflict.id <= e.uncheckedRange->second &&
                    conflict.minute >= 0 && conflict.other >= 0 && conflict.minute % Minute == 0 && conflict.other % Minute == 0);
                p.duplicates.differences.push_back(conflict);
            }
        }
        if (deps.contains("observers")) p.observers = deps.at("observers").get<decltype(p.observers)>();
        if (deps.contains("suppressed")) {
            for (const auto& v : deps.at("suppressed")) {
                const auto lo = v.at(0).get<uint64_t>(), hi = v.at(1).get<uint64_t>();
                check(lo <= hi && e.contains(lo) && e.contains(hi) &&
                      (p.suppressed.empty() || p.suppressed.back().second < lo));
                p.suppressed.emplace_back(lo, hi);
            }
        }
        p.timingDifferences = deps.at("timing_differences");
        p.fillRejected = deps.at("fill_rejected");
        p.rejectedMinutes = deps.at("rejected_minutes");
        p.payload = deps.at("payload");
        p.identity = item.at("identity");
        check((e.losses | e.unrecorded | p.losses | p.unrecorded | p.rejectedMinutes) <= AllMinutes &&
              p.unrecorded == e.unrecorded && p.identity == sealIdentity(e, p));
    }
    // Exact reproduction checks the schema, UTC day, rule, product, ordering,
    // numeric types, and CRC. The caller also matches each sealed FLC prefix.
    const auto canonical = encodeDay(symbol, day, rule, out);
    check(std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()) == canonical);
    return out;
}
} // namespace sentinel::flow::admission
