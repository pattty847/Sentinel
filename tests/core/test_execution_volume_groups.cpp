// Synthetic fills only. No market data and no timing claim. Every projection
// is compared with a reference that takes what the store admitted, sorts it
// by id and derives the hours, origins and groups from scratch. The worked
// cases carry their own hand-checked expectations as a second witness.
#include "marketdata/ExecutionVolumeGroups.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <iostream>
#include <limits>
#include <map>
#include <ostream>
#include <random>
#include <set>
#include <string>

namespace sentinel::marketdata {
void PrintTo(const VolumeGroup& g, std::ostream* os) {
    *os << "{hour " << g.hourMs << " #" << g.index << " ids " << g.firstId << ".." << g.lastId << " n "
        << g.fills << " ms " << g.firstMs << ".." << g.lastMs << " ohlc " << g.open << '/' << g.high << '/'
        << g.low << '/' << g.close << " sats " << g.satoshis << " state " << int(g.state) << '}';
}
void PrintTo(const VolumeHour& h, std::ostream* os) {
    *os << "{hour " << h.hourMs << " state " << int(h.state) << " groups " << h.groups << " ids "
        << h.firstId << ".." << h.lastId << " firstMs " << h.firstMs << " guard "
        << (h.guardMs ? std::to_string(*h.guardMs) : "none") << " verified "
        << (h.verifiedThrough ? std::to_string(*h.verifiedThrough) : "none") << '}';
}
} // namespace sentinel::marketdata

namespace {
using namespace sentinel::marketdata;
using sentinel::flow::Side;
using Core = ExecutionVolumeGroups;
using Store = ExecutionRunStore;
using Session = Store::Session;
using Range = Store::IdRange;
using Time = Core::TimeRange;
using Fills = std::vector<ExecutionFill>;
using HS = VolumeHourState;
using GS = VolumeGroupState;
constexpr Session Lease{7, 3};
constexpr int64_t Origin = 1'577'923'200'000; // 2020-01-02T00:00:00Z
constexpr int64_t Hour = 3'600'000;
constexpr int64_t BTC = 100'000'000;
constexpr auto MaxId = std::numeric_limits<uint64_t>::max();
constexpr auto MaxMs = std::numeric_limits<int64_t>::max();
constexpr Time Always{0, MaxMs};

ExecutionFill fill(uint64_t id, int64_t ms, int64_t sats = BTC, int64_t cents = 10'000'000) {
    return {id, ms, cents, sats, Side::Buy};
}

// What the store admitted and still retains, plus the attested coverage as
// loose pieces. Deliberately naive.
struct Model {
    struct Row {
        ExecutionFill fill;
        bool conflict = false;
    };
    std::map<uint64_t, Row> rows;
    std::vector<Time> pieces;
    std::optional<uint64_t> live;

    void remove(Time r) {
        std::vector<Time> next;
        for (const auto p : pieces) {
            if (p.to <= r.from || p.from >= r.to) {
                next.push_back(p);
                continue;
            }
            if (p.from < r.from) next.push_back({p.from, r.from});
            if (p.to > r.to) next.push_back({r.to, p.to});
        }
        pieces = std::move(next);
    }
    void add(Time r) {
        remove(r);
        pieces.push_back(r);
    }
    bool covers(int64_t from, int64_t to) const {
        for (bool moved = true; moved && from < to;) {
            moved = false;
            for (const auto p : pieces)
                if (p.from <= from && from < p.to) {
                    from = p.to;
                    moved = true;
                }
        }
        return from >= to;
    }
};

struct Projection {
    std::vector<VolumeHour> hours;
    std::vector<VolumeGroup> groups;
    bool operator==(const Projection&) const = default;
};

Projection reference(const Model& m) {
    Projection out;
    Fills fills;
    for (const auto& [id, row] : m.rows)
        if (!row.conflict) fills.push_back(row.fill);
    const auto hour = [](const ExecutionFill& f) { return f.exchangeMs / Hour * Hour; };

    // Any fill with a higher hour below it, or a lower hour above it, in id order.
    std::set<int64_t> inverted;
    auto seen = std::numeric_limits<int64_t>::min();
    for (const auto& f : fills) {
        if (seen > hour(f)) inverted.insert(hour(f));
        seen = std::max(seen, hour(f));
    }
    seen = MaxMs;
    for (auto f = fills.rbegin(); f != fills.rend(); ++f) {
        if (seen < hour(*f)) inverted.insert(hour(*f));
        seen = std::min(seen, hour(*f));
    }

    std::map<int64_t, Fills> members;
    for (const auto& f : fills) members[hour(f)].push_back(f);
    struct Start {
        std::optional<int64_t> guardMs;
        bool priced = false;
    };
    std::map<int64_t, Start> starts;
    for (const auto& [h, list] : members) {
        Start start;
        const auto& first = list.front();
        bool proved = false;
        if (first.id > 0) {
            const auto guard = m.rows.find(first.id - 1);
            if (guard != m.rows.end() && !guard->second.conflict) {
                start.guardMs = guard->second.fill.exchangeMs;
                proved = hour(guard->second.fill) < h && first.exchangeMs < MaxMs &&
                    m.covers(*start.guardMs, first.exchangeMs + 1);
            }
        }
        start.priced = proved && !inverted.contains(h);
        starts[h] = start;
    }

    for (const auto& [h, list] : members) {
        VolumeHour vh{h, HS::Unproved, 0, list.front().id, list.back().id, list.front().exchangeMs,
                      starts[h].guardMs, {}};
        if (inverted.contains(h)) vh.state = HS::Withdrawn;
        if (starts[h].priced) {
            std::vector<VolumeGroup> bars;
            VolumeGroup bar;
            auto expect = list.front().id;
            for (const auto& f : list) {
                if (f.id != expect) break;
                // Both are nonnegative and below 2^63: the unsigned sum is exact.
                if (bar.fills && uint64_t(bar.satoshis) + uint64_t(f.size) > uint64_t(MaxMs)) break;
                if (!bar.fills)
                    bar = {h, uint32_t(bars.size()), 0, f.id, f.id, f.exchangeMs, f.exchangeMs,
                           f.price, f.price, f.price, f.price, 0, GS::Threshold};
                ++bar.fills;
                bar.lastId = f.id;
                bar.lastMs = f.exchangeMs;
                bar.high = std::max(bar.high, f.price);
                bar.low = std::min(bar.low, f.price);
                bar.close = f.price;
                bar.satoshis += f.size;
                vh.verifiedThrough = f.id;
                if (bar.satoshis >= BTC) {
                    bars.push_back(bar);
                    bar = {};
                }
                if (f.id == MaxId) break;
                ++expect;
            }
            vh.state = HS::Broken;
            if (vh.verifiedThrough == vh.lastId) {
                std::optional<int64_t> next;
                for (const auto& [g, other] : members)
                    if (vh.lastId != MaxId && other.front().id == vh.lastId + 1) next = g;
                if (next) {
                    if (starts[*next].priced && (!bar.fills || *next == h + Hour)) vh.state = HS::Complete;
                } else if (m.live == vh.lastId && m.rows.rbegin()->first == vh.lastId) {
                    vh.state = HS::Live;
                }
            }
            if (bar.fills && vh.state != HS::Broken) {
                bar.state = vh.state == HS::Complete ? GS::Short : GS::Forming;
                bars.push_back(bar);
            }
            vh.groups = uint32_t(bars.size());
            out.groups.insert(out.groups.end(), bars.begin(), bars.end());
        }
        out.hours.push_back(vh);
    }
    return out;
}

template <class T>
void same(const std::vector<T>& got, const std::vector<T>& want, const char* what) {
    EXPECT_EQ(got.size(), want.size()) << what;
    for (size_t i = 0; i < std::min(got.size(), want.size()); ++i)
        if (!(got[i] == want[i])) {
            ADD_FAILURE() << what << ' ' << i << ": got " << testing::PrintToString(got[i]) << " want "
                          << testing::PrintToString(want[i]);
            return;
        }
}

// The real store, the projection under test and the model, fed together.
struct Rig {
    Store store;
    Core core;
    Model model;
    Session session = Lease;
    Core::Update last;
    Core::Work total;
    Fills inserted;
    std::vector<uint64_t> withdrawn;
    std::vector<Range> evicted;
    std::vector<Time> covered, uncovered;
    struct Seen {
        VolumeHour hour;
        std::vector<VolumeGroup> groups;
    };
    std::map<int64_t, Seen> mirror; // rebuilt only from the reported changes

    Rig() {
        EXPECT_TRUE(store.reset(session));
        EXPECT_TRUE(core.reset(session));
    }
    Store::Result put(const ExecutionFill& f) {
        const auto update = store.insert(session, f);
        if (update.evicted) {
            evicted.push_back(*update.evicted);
            model.rows.erase(model.rows.lower_bound(update.evicted->first),
                             model.rows.upper_bound(update.evicted->last));
        }
        if (update.result == Store::Result::Inserted) {
            inserted.push_back(f);
            model.rows[f.id] = {f};
        } else if (update.result == Store::Result::Conflict) {
            withdrawn.push_back(f.id);
            model.rows[f.id].conflict = true;
        }
        return update.result;
    }
    void cover(Time r) { covered.push_back(r); }
    void uncover(Time r) { uncovered.push_back(r); }
    void live(std::optional<uint64_t> id) { model.live = id; }

    Core::Update flush() {
        for (const auto r : uncovered) model.remove(r);
        for (const auto r : covered) model.add(r);
        last = core.update(store, session, {inserted, withdrawn, evicted, covered, uncovered, model.live});
        inserted.clear();
        withdrawn.clear();
        evicted.clear();
        covered.clear();
        uncovered.clear();
        EXPECT_EQ(last.result, Core::Result::Applied);
        total.lookups += last.work.lookups;
        total.folds += last.work.folds;
        total.hours += last.work.hours;
        EXPECT_TRUE(std::is_sorted(last.changed.begin(), last.changed.end(),
                                   [](auto a, auto b) { return a.hourMs < b.hourMs; }));
        std::vector<VolumeGroup> buffer(64);
        for (const auto change : last.changed) {
            const auto hour = core.hourAtOrAfter(session, change.hourMs);
            if (!hour || hour->hourMs != change.hourMs) {
                mirror.erase(change.hourMs);
                continue;
            }
            auto& seen = mirror[change.hourMs];
            seen.hour = *hour;
            EXPECT_LE(change.fromIndex, seen.groups.size());
            seen.groups.resize(std::min<size_t>(seen.groups.size(), change.fromIndex));
            while (const auto n = core.groups(session, change.hourMs, uint32_t(seen.groups.size()), buffer))
                seen.groups.insert(seen.groups.end(), buffer.begin(), buffer.begin() + n);
        }
        return last;
    }
    Core::Update feed(const Fills& fills) {
        for (const auto& f : fills) put(f);
        return flush();
    }

    Projection read(size_t chunk = 7) const {
        Projection out;
        std::vector<VolumeGroup> buffer(chunk);
        for (auto hour = core.hourAtOrAfter(session, 0); hour;
             hour = core.hourAtOrAfter(session, hour->hourMs + 1)) {
            out.hours.push_back(*hour);
            for (uint32_t from = 0;;) {
                const auto n = core.groups(session, hour->hourMs, from, buffer);
                out.groups.insert(out.groups.end(), buffer.begin(), buffer.begin() + n);
                from += uint32_t(n);
                if (n < chunk) break;
            }
        }
        return out;
    }

    Projection check(const std::string& where, bool deep = true) {
        SCOPED_TRACE(where);
        const auto got = read();
        const auto want = reference(model);
        same(got.hours, want.hours, "hour");
        same(got.groups, want.groups, "group");

        Projection changes;
        for (const auto& [hour, seen] : mirror) {
            changes.hours.push_back(seen.hour);
            changes.groups.insert(changes.groups.end(), seen.groups.begin(), seen.groups.end());
        }
        same(changes.hours, got.hours, "changed hour");
        same(changes.groups, got.groups, "changed group");

        EXPECT_EQ(core.groupCount(), got.groups.size());
        EXPECT_EQ(core.hourCount(), got.hours.size());
        EXPECT_LE(core.groupCount(), store.retained());
        EXPECT_LE(core.hourCount(), store.retained());
        for (const auto& g : got.groups) {
            EXPECT_EQ(g.fills, g.lastId - g.firstId + 1);
            EXPECT_EQ(g.state == GS::Threshold, g.satoshis >= BTC);
        }
        std::vector<VolumeHour> backwards;
        for (auto hour = core.hourAtOrBefore(session, MaxMs); hour;
             hour = hour->hourMs ? core.hourAtOrBefore(session, hour->hourMs - 1) : std::nullopt)
            backwards.push_back(*hour);
        std::reverse(backwards.begin(), backwards.end());
        same(backwards, got.hours, "backwards hour");
        if (!deep) return got;

        // Every retained id maps to its group or to nothing. Priced hours are in id order.
        for (const auto& [id, row] : model.rows) {
            const auto g = std::lower_bound(got.groups.begin(), got.groups.end(), id,
                                            [](const VolumeGroup& bar, uint64_t v) { return bar.lastId < v; });
            const auto found = core.find(session, id);
            if (g != got.groups.end() && g->firstId <= id) EXPECT_EQ(found, *g) << id;
            else EXPECT_FALSE(found) << id;
        }
        return got;
    }
};

// ---------------------------------------------------------------- worked cases

struct Row {
    uint64_t id;
    int64_t ms, sats, cents; // ms relative to Origin
};
struct Want {
    int hour;
    uint64_t first, last;
    int64_t firstMs, lastMs;
    uint32_t fills;
    int64_t sats, open, high, low, close;
    GS state;
};
struct Case {
    const char* name;
    std::vector<Row> rows;
    std::vector<Time> coverage;
    std::optional<uint64_t> live;
    std::vector<Want> want;
};
constexpr auto T = GS::Threshold, S = GS::Short, F = GS::Forming;

// The 18 worked examples of the design, 49 priced groups in all.
const std::vector<Case>& cases() {
    static const std::vector<Case> all{
        {"midnight",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800},
          {105, 3599999, 20000000, 10000900}, {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600003}},
         std::nullopt,
         {
          {0, 100, 102, 0, 7, 3, 120000000, 10000000, 10000300, 9999600, 9999600, T},
          {0, 103, 103, 7, 7, 1, 240000000, 10000400, 10000400, 10000400, 10000400, T},
          {0, 104, 105, 11, 3599999, 2, 100000000, 10000800, 10000900, 10000800, 10000900, T},
          {1, 106, 107, 3600000, 3600002, 2, 140000000, 10000700, 10000700, 10000200, 10000200, T},
         }},
        {"receive-permutation",
         {{106, 3600000, 60000000, 10000700}, {103, 7, 240000000, 10000400}, {102, 7, 50000000, 9999600},
          {100, 0, 30000000, 10000000}, {99, -1, 1000000, 9999999}, {101, 9, 40000000, 10000300},
          {105, 3599999, 20000000, 10000900}, {107, 3600002, 80000000, 10000200}, {104, 11, 80000000, 10000800}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600003}},
         std::nullopt,
         {
          {0, 100, 102, 0, 7, 3, 120000000, 10000000, 10000300, 9999600, 9999600, T},
          {0, 103, 103, 7, 7, 1, 240000000, 10000400, 10000400, 10000400, 10000400, T},
          {0, 104, 105, 11, 3599999, 2, 100000000, 10000800, 10000900, 10000800, 10000900, T},
          {1, 106, 107, 3600000, 3600002, 2, 140000000, 10000700, 10000700, 10000200, 10000200, T},
         }},
        {"duplicate",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800},
          {105, 3599999, 20000000, 10000900}, {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200},
          {102, 7, 50000000, 9999600}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600003}},
         std::nullopt,
         {
          {0, 100, 102, 0, 7, 3, 120000000, 10000000, 10000300, 9999600, 9999600, T},
          {0, 103, 103, 7, 7, 1, 240000000, 10000400, 10000400, 10000400, 10000400, T},
          {0, 104, 105, 11, 3599999, 2, 100000000, 10000800, 10000900, 10000800, 10000900, T},
          {1, 106, 107, 3600000, 3600002, 2, 140000000, 10000700, 10000700, 10000200, 10000200, T},
         }},
        {"overshoot",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 240000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800},
          {105, 3599999, 20000000, 10000900}, {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600003}},
         std::nullopt,
         {
          {0, 100, 101, 0, 9, 2, 270000000, 10000000, 10000300, 10000000, 10000300, T},
          {0, 102, 103, 7, 7, 2, 290000000, 9999600, 10000400, 9999600, 10000400, T},
          {0, 104, 105, 11, 3599999, 2, 100000000, 10000800, 10000900, 10000800, 10000900, T},
          {1, 106, 107, 3600000, 3600002, 2, 140000000, 10000700, 10000700, 10000200, 10000200, T},
         }},
        {"opening-guard-missing",
         {{100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300}, {102, 7, 50000000, 9999600},
          {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800}, {105, 3599999, 20000000, 10000900},
          {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600003}},
         std::nullopt,
         {
          {1, 106, 107, 3600000, 3600002, 2, 140000000, 10000700, 10000700, 10000200, 10000200, T},
         }},
        {"opening-coverage-hole",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800},
          {105, 3599999, 20000000, 10000900}, {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200}},
         {{-1, 0}, {1, 3600000}, {3600000, 3600003}},
         std::nullopt,
         {
          {1, 106, 107, 3600000, 3600002, 2, 140000000, 10000700, 10000700, 10000200, 10000200, T},
         }},
        {"late-missing-middle",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800}, {105, 3599999, 20000000, 10000900},
          {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600003}},
         std::nullopt,
         {
          {1, 106, 107, 3600000, 3600002, 2, 140000000, 10000700, 10000700, 10000200, 10000200, T},
         }},
        {"late-missing-after-close",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {105, 3599999, 20000000, 10000900},
          {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600003}},
         std::nullopt,
         {
          {0, 100, 102, 0, 7, 3, 120000000, 10000000, 10000300, 9999600, 9999600, T},
          {0, 103, 103, 7, 7, 1, 240000000, 10000400, 10000400, 10000400, 10000400, T},
          {1, 106, 107, 3600000, 3600002, 2, 140000000, 10000700, 10000700, 10000200, 10000200, T},
         }},
        {"conflict",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800},
          {105, 3599999, 20000000, 10000900}, {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200},
          {104, 11, 80000000, 10000801}, {104, 11, 80000000, 10000800}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600003}},
         std::nullopt,
         {
          {0, 100, 102, 0, 7, 3, 120000000, 10000000, 10000300, 9999600, 9999600, T},
          {0, 103, 103, 7, 7, 1, 240000000, 10000400, 10000400, 10000400, 10000400, T},
          {1, 106, 107, 3600000, 3600002, 2, 140000000, 10000700, 10000700, 10000200, 10000200, T},
         }},
        {"guard-removed",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800},
          {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600003}},
         std::nullopt,
         {
          {0, 100, 102, 0, 7, 3, 120000000, 10000000, 10000300, 9999600, 9999600, T},
          {0, 103, 103, 7, 7, 1, 240000000, 10000400, 10000400, 10000400, 10000400, T},
         }},
        {"hour-short",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800},
          {105, 3599999, 10000000, 10000900}, {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600003}},
         std::nullopt,
         {
          {0, 100, 102, 0, 7, 3, 120000000, 10000000, 10000300, 9999600, 9999600, T},
          {0, 103, 103, 7, 7, 1, 240000000, 10000400, 10000400, 10000400, 10000400, T},
          {0, 104, 105, 11, 3599999, 2, 90000000, 10000800, 10000900, 10000800, 10000900, S},
          {1, 106, 107, 3600000, 3600002, 2, 140000000, 10000700, 10000700, 10000200, 10000200, T},
         }},
        {"excluded-right-edge",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800},
          {105, 3599999, 10000000, 10000900}, {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200}},
         {{-1, 0}, {0, 3600000}},
         std::nullopt,
         {
          {0, 100, 102, 0, 7, 3, 120000000, 10000000, 10000300, 9999600, 9999600, T},
          {0, 103, 103, 7, 7, 1, 240000000, 10000400, 10000400, 10000400, 10000400, T},
         }},
        {"include-one-ms",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800},
          {105, 3599999, 10000000, 10000900}, {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600001}},
         std::nullopt,
         {
          {0, 100, 102, 0, 7, 3, 120000000, 10000000, 10000300, 9999600, 9999600, T},
          {0, 103, 103, 7, 7, 1, 240000000, 10000400, 10000400, 10000400, 10000400, T},
          {0, 104, 105, 11, 3599999, 2, 90000000, 10000800, 10000900, 10000800, 10000900, S},
          {1, 106, 107, 3600000, 3600002, 2, 140000000, 10000700, 10000700, 10000200, 10000200, T},
         }},
        {"cross-hour-inversion",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 3600000, 80000000, 10000800},
          {105, 3599999, 20000000, 10000900}, {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600003}},
         std::nullopt,
         {
         }},
        {"inversion-then-clean-start",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 3600000, 80000000, 10000800},
          {105, 3599999, 20000000, 10000900}, {106, 3600000, 60000000, 10000700}, {107, 3600002, 80000000, 10000200},
          {108, 7200000, 55000000, 10000300}, {109, 7200001, 55000000, 10000000}},
         {{-1, 0}, {0, 3600000}, {3600000, 7200000}, {7200000, 7200002}},
         std::nullopt,
         {
          {2, 108, 109, 7200000, 7200001, 2, 110000000, 10000300, 10000300, 10000000, 10000000, T},
         }},
        {"quiet-hour",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800},
          {105, 3599999, 20000000, 10000900}, {106, 7200000, 60000000, 10000700}, {107, 7200002, 80000000, 10000200}},
         {{-1, 0}, {0, 3600000}, {3600000, 7200000}, {7200000, 7200003}},
         std::nullopt,
         {
          {0, 100, 102, 0, 7, 3, 120000000, 10000000, 10000300, 9999600, 9999600, T},
          {0, 103, 103, 7, 7, 1, 240000000, 10000400, 10000400, 10000400, 10000400, T},
          {0, 104, 105, 11, 3599999, 2, 100000000, 10000800, 10000900, 10000800, 10000900, T},
          {2, 106, 107, 7200000, 7200002, 2, 140000000, 10000700, 10000700, 10000200, 10000200, T},
         }},
        {"quiet-hole",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800},
          {105, 3599999, 20000000, 10000900}, {106, 7200000, 60000000, 10000700}, {107, 7200002, 80000000, 10000200}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600088}, {3600089, 7200000}, {7200000, 7200003}},
         std::nullopt,
         {
          {0, 100, 102, 0, 7, 3, 120000000, 10000000, 10000300, 9999600, 9999600, T},
          {0, 103, 103, 7, 7, 1, 240000000, 10000400, 10000400, 10000400, 10000400, T},
          {0, 104, 105, 11, 3599999, 2, 100000000, 10000800, 10000900, 10000800, 10000900, T},
         }},
        {"live-prefix",
         {{99, -1, 1000000, 9999999}, {100, 0, 30000000, 10000000}, {101, 9, 40000000, 10000300},
          {102, 7, 50000000, 9999600}, {103, 7, 240000000, 10000400}, {104, 11, 80000000, 10000800},
          {105, 3599999, 20000000, 10000900}, {106, 3600000, 60000000, 10000700}},
         {{-1, 0}, {0, 3600000}, {3600000, 3600001}},
         uint64_t{106},
         {
          {0, 100, 102, 0, 7, 3, 120000000, 10000000, 10000300, 9999600, 9999600, T},
          {0, 103, 103, 7, 7, 1, 240000000, 10000400, 10000400, 10000400, 10000400, T},
          {0, 104, 105, 11, 3599999, 2, 100000000, 10000800, 10000900, 10000800, 10000900, T},
          {1, 106, 106, 3600000, 3600000, 1, 60000000, 10000700, 10000700, 10000700, 10000700, F},
         }},
    };
    return all;
}

const Case& named(const std::string& name) {
    for (const auto& c : cases())
        if (name == c.name) return c;
    ADD_FAILURE() << "no case " << name;
    return cases().front();
}

ExecutionFill fill(const Row& r) { return fill(r.id, Origin + r.ms, r.sats, r.cents); }
Time absolute(Time relative) { return {Origin + relative.from, Origin + relative.to}; }

std::vector<VolumeGroup> wanted(const Case& c) {
    std::vector<VolumeGroup> out;
    for (const auto& w : c.want) {
        const auto hour = Origin + w.hour * Hour;
        const uint32_t index = out.empty() || out.back().hourMs != hour ? 0 : out.back().index + 1;
        out.push_back({hour, index, w.fills, w.first, w.last, Origin + w.firstMs, Origin + w.lastMs,
                       w.open, w.high, w.low, w.close, w.sats, w.state});
    }
    return out;
}

enum class Delivery { OneByOne, OneBatch, Reversed };

std::vector<VolumeGroup> deliver(const Case& c, Delivery how) {
    Rig rig;
    const auto where = std::string(c.name) + " delivery " + std::to_string(int(how));
    auto rows = c.rows;
    if (how == Delivery::OneBatch) {
        for (const auto& r : rows) rig.put(fill(r));
        rig.flush();
        rig.check(where + " rows");
        for (const auto r : c.coverage) rig.cover(absolute(r));
    } else {
        // Evidence before, between and after the fills.
        if (how == Delivery::Reversed) std::reverse(rows.begin(), rows.end());
        size_t next = 0;
        for (size_t i = 0; i < rows.size(); ++i) {
            if (how == Delivery::Reversed && i % 3 == 0 && next < c.coverage.size())
                rig.cover(absolute(c.coverage[next++]));
            if (how == Delivery::OneByOne && i == 0)
                for (; next < c.coverage.size(); ++next) rig.cover(absolute(c.coverage[next]));
            rig.put(fill(rows[i]));
            rig.flush();
            rig.check(where + " row " + std::to_string(i));
        }
        for (; next < c.coverage.size(); ++next) rig.cover(absolute(c.coverage[next]));
    }
    rig.live(c.live);
    rig.flush();
    return rig.check(where).groups;
}

TEST(ExecutionVolumeGroups, WorkedCasesInEveryDeliveryOrder) {
    ASSERT_EQ(cases().size(), 18u);
    size_t groups = 0;
    for (const auto& c : cases()) {
        groups += c.want.size();
        for (const auto how : {Delivery::OneByOne, Delivery::OneBatch, Delivery::Reversed}) {
            SCOPED_TRACE(c.name);
            same(deliver(c, how), wanted(c), "worked group");
        }
    }
    EXPECT_EQ(groups, 49u);
}

// One more fact turns each broken case into its repaired twin, and taking it
// away again restores the unpriced answer.
TEST(ExecutionVolumeGroups, LateRepairAndRetractionMoveBetweenWorkedCases) {
    struct Step {
        const char* from;
        std::optional<Row> row;
        std::optional<Time> cover;
        const char* to;
    };
    const Step steps[]{
        {"late-missing-middle", Row{102, 7, 50'000'000, 9'999'600}, {}, "midnight"},
        {"late-missing-after-close", Row{104, 11, 80'000'000, 10'000'800}, {}, "midnight"},
        {"guard-removed", Row{105, 3'599'999, 20'000'000, 10'000'900}, {}, "midnight"},
        {"opening-guard-missing", Row{99, -1, 1'000'000, 9'999'999}, {}, "midnight"},
        {"opening-coverage-hole", {}, Time{0, 1}, "midnight"},
        {"excluded-right-edge", {}, Time{3'600'000, 3'600'003}, "hour-short"},
        {"quiet-hole", {}, Time{3'600'088, 3'600'089}, "quiet-hour"},
    };
    for (const auto& step : steps) {
        SCOPED_TRACE(step.from);
        const auto& c = named(step.from);
        Rig rig;
        for (const auto r : c.coverage) rig.cover(absolute(r));
        for (const auto& r : c.rows) rig.put(fill(r));
        rig.flush();
        same(rig.check("before").groups, wanted(c), "before");
        if (step.row) rig.put(fill(*step.row));
        if (step.cover) rig.cover(absolute(*step.cover));
        rig.flush();
        same(rig.check("repaired").groups, wanted(named(step.to)), "repaired");
        if (!step.cover) continue;
        rig.uncover(absolute(*step.cover));
        rig.flush();
        same(rig.check("retracted").groups, wanted(c), "retracted");
    }
}

Rig midnight() {
    Rig rig;
    const auto& c = named("midnight");
    for (const auto r : c.coverage) rig.cover(absolute(r));
    for (const auto& r : c.rows) rig.put(fill(r));
    rig.flush();
    same(rig.check("midnight").groups, wanted(c), "midnight");
    return rig;
}

// ------------------------------------------------------------------- coverage

TEST(ExecutionVolumeGroups, CoverageMergesKeepsHolesAndRetracts) {
    Rig rig;
    const auto has = [&](int64_t from, int64_t to) { return rig.core.covered(Lease, {from, to}); };
    rig.cover({10, 20});
    rig.cover({20, 30}); // abutting
    rig.cover({25, 40}); // overlapping
    rig.cover({50, 60});
    rig.cover({41, 50}); // one millisecond short of the first span
    rig.flush();
    EXPECT_EQ(rig.core.coverageSpans(), 2u);
    EXPECT_TRUE(has(10, 40));
    EXPECT_TRUE(has(41, 60));
    EXPECT_FALSE(has(10, 41));
    EXPECT_FALSE(has(40, 41));
    EXPECT_FALSE(has(9, 11));
    EXPECT_FALSE(has(59, 61)); // the end is exclusive
    EXPECT_FALSE(has(30, 30));

    rig.cover({40, 41});
    rig.flush();
    EXPECT_EQ(rig.core.coverageSpans(), 1u);
    EXPECT_TRUE(has(10, 60));

    rig.uncover({30, 31}); // split with a one-millisecond interior hole
    rig.uncover({0, 12});
    rig.uncover({58, 100});
    rig.cover({100, 110}); // retraction comes first within one update
    rig.flush();
    EXPECT_EQ(rig.core.coverageSpans(), 3u);
    EXPECT_TRUE(has(12, 30));
    EXPECT_TRUE(has(31, 58));
    EXPECT_TRUE(has(100, 110));
    EXPECT_FALSE(has(12, 31));
    EXPECT_FALSE(has(11, 13));
    EXPECT_FALSE(has(57, 59));
    for (int64_t ms = 0; ms < 120; ++ms) EXPECT_EQ(has(ms, ms + 1), rig.model.covers(ms, ms + 1)) << ms;
    EXPECT_FALSE(rig.core.covered({Lease.epoch, Lease.generation - 1}, {12, 30}));
}

TEST(ExecutionVolumeGroups, CoverageIsBoundedAndDropsTheOldestProof) {
    Rig rig;
    rig.put(fill(1, Origin - 1));
    rig.put(fill(2, Origin));
    rig.cover({Origin - 1, Origin + 1});
    rig.flush();
    EXPECT_EQ(rig.check("proved").groups.size(), 1u);

    std::vector<Time> later;
    for (int64_t i = 0; i < int64_t(Core::MaxCoverageSpans); ++i)
        later.push_back({Origin + Hour + 2 * i, Origin + Hour + 2 * i + 1});
    const auto update = rig.core.update(rig.store, Lease, {.covered = later});
    EXPECT_EQ(update.result, Core::Result::Applied);
    EXPECT_TRUE(update.coverageTrimmed);
    EXPECT_EQ(rig.core.coverageSpans(), Core::MaxCoverageSpans);
    EXPECT_FALSE(rig.core.covered(Lease, {Origin - 1, Origin + 1}));
    EXPECT_EQ(rig.core.groupCount(), 0u); // the proof went with its span
    EXPECT_EQ(rig.core.hourAtOrAfter(Lease, Origin)->state, HS::Unproved);

    later.push_back({0, 1});
    EXPECT_EQ(rig.core.update(rig.store, Lease, {.covered = later}).result, Core::Result::Invalid);
}

// ---------------------------------------------------------------- whole fills

TEST(ExecutionVolumeGroups, WholeFillsCloseAtTheFullSumAndRestartFromZero) {
    Rig rig;
    rig.cover(Always);
    rig.put(fill(9, Origin - 5));
    rig.put(fill(10, Origin, 240'000'000));     // alone: one 2.4 BTC group
    rig.put(fill(11, Origin + 1, BTC - 1));     // one satoshi short
    rig.put(fill(12, Origin + 1, 1));           // exactly 1 BTC
    rig.put(fill(13, Origin + 2, BTC - 1));
    rig.put(fill(14, Origin + 2, 5 * BTC));     // the crossing fill stays whole
    rig.put(fill(15, Origin + 3, BTC - 1));     // no carry: still open
    rig.live(15);
    rig.flush();
    const auto got = rig.check("whole").groups;
    ASSERT_EQ(got.size(), 4u);
    EXPECT_EQ(got[0].satoshis, 240'000'000);
    EXPECT_EQ(got[0].fills, 1u);
    EXPECT_EQ(got[1].satoshis, BTC);
    EXPECT_EQ(got[1].state, GS::Threshold);
    EXPECT_EQ(got[2].satoshis, 6 * BTC - 1);
    EXPECT_EQ((std::pair{got[2].firstId, got[2].lastId}), (std::pair<uint64_t, uint64_t>{13, 14}));
    EXPECT_EQ(got[3].satoshis, BTC - 1);
    EXPECT_EQ(got[3].state, GS::Forming);
}

// ------------------------------------------------------------------ inversion

TEST(ExecutionVolumeGroups, LateCrossHourInversionWithdrawsBothHoursAndTheirCloses) {
    auto rig = midnight();
    ASSERT_EQ(rig.core.groupCount(), 4u);

    // 108 is stamped in hour zero, above 106 and 107 of hour one.
    rig.put(fill(108, Origin + 3'599'000, 3 * BTC));
    rig.flush();
    auto got = rig.check("inverted");
    EXPECT_TRUE(got.groups.empty());
    EXPECT_EQ(rig.core.hourAtOrAfter(Lease, Origin)->state, HS::Withdrawn);
    EXPECT_EQ(rig.core.hourAtOrAfter(Lease, Origin + Hour)->state, HS::Withdrawn);
    EXPECT_FALSE(rig.core.find(Lease, 103));

    // A clean pair after both ambiguous hours starts on its own.
    rig.put(fill(109, Origin + 2 * Hour + 4, 2 * BTC));
    rig.cover({Origin + Hour, Origin + 2 * Hour + 5});
    rig.flush();
    got = rig.check("fresh origin");
    ASSERT_EQ(got.groups.size(), 1u);
    EXPECT_EQ(got.groups[0].hourMs, Origin + 2 * Hour);

    // More of the same inversion changes nothing. Ties and reversals inside
    // one hour were already part of the midnight rows.
    rig.put(fill(110, Origin + 2 * Hour + 4));
    rig.put(fill(111, Origin + 2 * Hour + 1));
    rig.flush();
    EXPECT_EQ(rig.check("ties").groups.size(), 3u);

    // The inverting copy turns out to be contradicted: it is unknown again.
    EXPECT_EQ(rig.put(fill(108, Origin + 3'599'000, 3 * BTC, 1)), Store::Result::Conflict);
    rig.flush();
    got = rig.check("contradicted");
    same(got.groups, wanted(named("midnight")), "restored");
    EXPECT_EQ(rig.core.hourAtOrAfter(Lease, Origin + 2 * Hour)->state, HS::Unproved);
}

// ------------------------------------------------------- conflicts and guards

TEST(ExecutionVolumeGroups, ConflictOnAGuardOrMemberWithdrawsWhatDependsOnIt) {
    auto rig = midnight();
    EXPECT_EQ(rig.put(fill(named("midnight").rows[3])), Store::Result::Duplicate);
    EXPECT_TRUE(rig.inserted.empty());
    rig.flush();
    EXPECT_TRUE(rig.last.changed.empty());
    EXPECT_EQ(rig.check("duplicate").groups.size(), 4u);

    // 105 closes the last group of hour zero and guards hour one.
    EXPECT_EQ(rig.put(fill(105, Origin + 3'599'999, 20'000'000, 1)), Store::Result::Conflict);
    rig.flush();
    auto got = rig.check("guard conflict");
    ASSERT_EQ(got.groups.size(), 2u);
    EXPECT_EQ(got.groups[1].lastId, 103u);
    EXPECT_EQ(got.hours[1].state, HS::Broken);
    EXPECT_EQ(got.hours[1].verifiedThrough, 104u);
    EXPECT_EQ(got.hours[2].state, HS::Unproved);
    EXPECT_FALSE(got.hours[2].guardMs);

    // An agreeing third copy never repairs it.
    EXPECT_EQ(rig.put(fill(named("midnight").rows[6])), Store::Result::Quarantined);
    rig.flush();
    EXPECT_EQ(rig.check("third copy").groups.size(), 2u);

    // The guard of hour zero itself.
    EXPECT_EQ(rig.put(fill(99, Origin - 1, 1'000'000, 1)), Store::Result::Conflict);
    rig.flush();
    EXPECT_TRUE(rig.check("first guard").groups.empty());
}

TEST(ExecutionVolumeGroups, EvictionOfAGuardWithdrawsItsHourAndLaterOriginsStillProve) {
    Rig rig;
    rig.cover(Always);
    rig.put(fill(999, Origin - 1)); // block 0: only the guard of hour zero
    for (uint64_t id = 1000; id < 1005; ++id) rig.put(fill(id, Origin + int64_t(id)));
    for (uint64_t id = 1005; id < 1008; ++id) rig.put(fill(id, Origin + Hour + int64_t(id)));
    rig.flush();
    EXPECT_EQ(rig.check("two hours").groups.size(), 8u);

    // One far block per fill until the store has to let block 0 go.
    uint64_t id = 10'000;
    for (;; id += 1000) {
        rig.put(fill(id, Origin + 5 * Hour + int64_t(id)));
        if (!rig.evicted.empty()) break;
        rig.flush();
    }
    ASSERT_EQ(rig.evicted, (std::vector<Range>{{0, 999}}));
    rig.flush();
    auto got = rig.check("guard evicted");
    ASSERT_EQ(got.groups.size(), 3u); // only hour one, guarded by 1004
    EXPECT_EQ(got.groups[0].hourMs, Origin + Hour);
    EXPECT_EQ(rig.core.hourAtOrAfter(Lease, 0)->hourMs, Origin); // the guard's own hour is gone
    EXPECT_EQ(rig.core.hourAtOrAfter(Lease, Origin)->state, HS::Unproved);
    EXPECT_FALSE(rig.core.find(Lease, 1002));

    rig.put(fill(id + 1000, Origin + 5 * Hour));
    ASSERT_EQ(rig.evicted, (std::vector<Range>{{1000, 1999}}));
    rig.flush();
    EXPECT_TRUE(rig.check("both evicted").groups.empty());

    // Nothing above remembers a phase. A new adjacent pair proves on its own.
    rig.put(fill(900'000, Origin + 6 * Hour + 9));
    rig.put(fill(900'001, Origin + 7 * Hour, 3 * BTC));
    rig.flush();
    got = rig.check("recovered");
    ASSERT_EQ(got.groups.size(), 1u);
    EXPECT_EQ(got.groups[0].firstId, 900'001u);
    EXPECT_LE(rig.store.retained(), Store::MaxRecords);
}

TEST(ExecutionVolumeGroups, EvictionAboveAPinnedBlockShortensTheHourFromTheTop) {
    Rig rig;
    rig.cover(Always);
    ASSERT_TRUE(rig.store.pin(Lease, Range{1000, 1999}));
    rig.put(fill(1994, Origin - 1));
    for (uint64_t id = 1995; id < 2005; ++id) rig.put(fill(id, Origin + int64_t(id)));
    rig.flush();
    EXPECT_EQ(rig.check("across the block edge").groups.size(), 10u);

    for (uint64_t id = 10'000; rig.evicted.empty(); id += 1000) rig.put(fill(id, Origin + 5 * Hour));
    ASSERT_EQ(rig.evicted, (std::vector<Range>{{2000, 2999}}));
    rig.flush();
    const auto got = rig.check("top evicted");
    ASSERT_EQ(got.groups.size(), 5u);
    EXPECT_EQ(got.hours[1].lastId, 1999u);
    EXPECT_EQ(got.hours[1].state, HS::Broken);
    EXPECT_LE(rig.last.work.lookups, 16u);
}

// ------------------------------------------------------------------ live edge

TEST(ExecutionVolumeGroups, FormingExistsOnlyAtTheConnectedEdgeOfItsOwnHour) {
    Rig rig;
    const auto& c = named("live-prefix");
    for (const auto r : c.coverage) rig.cover(absolute(r));
    for (const auto& r : c.rows) rig.put(fill(r));
    rig.live(106);
    rig.flush();
    same(rig.check("live").groups, wanted(c), "live");
    EXPECT_EQ(rig.core.find(Lease, 106)->state, GS::Forming);

    rig.live({}); // disconnect: the unfinished group is withheld, not closed
    rig.flush();
    auto got = rig.check("disconnected");
    EXPECT_EQ(got.groups.size(), 3u);
    EXPECT_EQ(got.hours.back().state, HS::Broken);
    EXPECT_FALSE(rig.core.find(Lease, 106));

    rig.live(105); // a stale edge is not the newest stored id
    rig.flush();
    EXPECT_EQ(rig.check("stale edge").groups.size(), 3u);

    rig.live(106);
    rig.flush();
    EXPECT_EQ(rig.check("reconnected").groups.size(), 4u);

    // No update can finish the hour from a clock: there is none to give.
    // The next fill arrives live in hour two. Until history covers the
    // boundary, hour two is unproved and the remainder of hour one is hidden.
    rig.put(fill(107, Origin + 2 * Hour + 1, 2 * BTC));
    rig.live(107);
    rig.flush();
    got = rig.check("rollover, live pair only");
    EXPECT_EQ(got.groups.size(), 3u);
    EXPECT_EQ(got.hours[2].state, HS::Broken);
    EXPECT_EQ(got.hours[3].state, HS::Unproved);

    // Covered, the pair certifies both sides: the 0.6 BTC remainder of hour
    // one is short and hour two starts from zero.
    rig.cover({Origin + Hour, Origin + 2 * Hour + 2});
    rig.flush();
    got = rig.check("rollover covered");
    ASSERT_EQ(got.groups.size(), 5u);
    EXPECT_EQ(got.hours[2].state, HS::Complete);
    EXPECT_EQ(got.hours[3].state, HS::Live);
    EXPECT_EQ(got.groups[3].state, GS::Short);
    EXPECT_EQ(got.groups[3].satoshis, 60'000'000);
    EXPECT_EQ(got.groups[4].firstId, 107u);

    // A quarantined newest id is not a live edge either.
    rig.put(fill(108, Origin + 2 * Hour + 2, 1000));
    rig.live(108);
    rig.flush();
    EXPECT_EQ(rig.check("forming again").groups.back().state, GS::Forming);
    EXPECT_EQ(rig.put(fill(108, Origin + 2 * Hour + 2, 1001)), Store::Result::Conflict);
    rig.flush();
    got = rig.check("edge quarantined");
    EXPECT_EQ(got.hours[3].state, HS::Broken);
    EXPECT_EQ(got.groups.size(), 5u);
    rig.live(107); // the newest agreeing id, below a stored id of unknown content
    rig.flush();
    got = rig.check("edge below a quarantined id");
    EXPECT_EQ(got.hours[3].state, HS::Broken);
    EXPECT_EQ(got.hours[3].lastId, 107u);
}

TEST(ExecutionVolumeGroups, ShortNeedsTheVeryNextHourAndExactEndsNeedNoBar) {
    // 0.9 BTC left in hour zero.
    Rig rig;
    rig.cover({Origin - 1, Origin + 1});
    rig.put(fill(1, Origin - 1));
    rig.put(fill(2, Origin, 90'000'000));
    rig.live(2);
    rig.flush();
    EXPECT_EQ(rig.check("forming").groups.at(0).state, GS::Forming);

    auto quiet = rig; // the next fill is two hours later
    rig.put(fill(3, Origin + Hour, 3 * BTC));
    rig.cover({Origin + 1, Origin + Hour + 1});
    rig.flush();
    auto got = rig.check("witnessed");
    ASSERT_EQ(got.groups.size(), 2u);
    EXPECT_EQ(got.groups[0].state, GS::Short);
    EXPECT_EQ(got.hours[1].state, HS::Complete);
    rig.uncover({Origin + Hour, Origin + Hour + 1}); // without the first fill's own millisecond
    rig.flush();
    EXPECT_TRUE(rig.check("witness retracted").groups.empty());

    quiet.put(fill(3, Origin + 2 * Hour, 3 * BTC));
    quiet.cover({Origin + 1, Origin + 2 * Hour + 1});
    quiet.flush();
    got = quiet.check("quiet hour between");
    ASSERT_EQ(got.groups.size(), 1u);
    EXPECT_EQ(got.groups[0].firstId, 3u);
    EXPECT_EQ(got.hours[1].state, HS::Broken);

    // An exact end before a quiet hour is complete and adds nothing.
    Rig exact;
    exact.cover({Origin - 1, Origin + 2 * Hour + 1});
    exact.feed({fill(1, Origin - 1), fill(2, Origin, BTC), fill(3, Origin + 2 * Hour, BTC)});
    got = exact.check("exact");
    ASSERT_EQ(got.groups.size(), 2u);
    EXPECT_EQ(got.hours[1].state, HS::Complete);
    EXPECT_EQ(got.hours[2].state, HS::Broken); // its own end is not witnessed
}

// ------------------------------------------------------------------- sessions

TEST(ExecutionVolumeGroups, StaleResetInvalidatedAndReplacedSessionsLeakNothing) {
    auto rig = midnight();
    const auto before = rig.read();
    const Session older{Lease.epoch, Lease.generation - 1}, newer{Lease.epoch + 1, 0};
    const Fills extra{fill(108, Origin + Hour + 3)};

    // A late batch of an older token changes nothing and reads nothing.
    EXPECT_EQ(rig.core.update(rig.store, older, {.inserted = extra}).result, Core::Result::Stale);
    EXPECT_EQ(rig.core.update(rig.store, newer, {.inserted = extra}).result, Core::Result::Stale);
    EXPECT_EQ(rig.read(), before);
    EXPECT_FALSE(rig.core.hourAtOrAfter(older, 0));
    EXPECT_FALSE(rig.core.hourAtOrBefore(newer, MaxMs));
    EXPECT_FALSE(rig.core.find(older, 103));
    std::vector<VolumeGroup> buffer(4);
    EXPECT_EQ(rig.core.groups(older, Origin, 0, buffer), 0u);
    EXPECT_FALSE(rig.core.reset(older));
    EXPECT_FALSE(rig.core.reset(Lease));
    EXPECT_FALSE(rig.core.invalidate(newer));
    EXPECT_EQ(rig.read(), before);

    // Malformed evidence is refused whole.
    const Fills bad{fill(108, Origin + Hour + 3), fill(109, -1)};
    const std::vector<Range> backwards{{5, 4}};
    const std::vector<Time> empty{{9, 9}};
    const std::vector<uint64_t> many(Core::MaxEvidence + 1, 1);
    for (const Core::Evidence& e : {Core::Evidence{.inserted = bad}, Core::Evidence{.evicted = backwards},
                                    Core::Evidence{.covered = empty}, Core::Evidence{.uncovered = empty},
                                    Core::Evidence{.withdrawn = many}})
        EXPECT_EQ(rig.core.update(rig.store, Lease, e).result, Core::Result::Invalid);
    EXPECT_EQ(rig.read(), before);

    // A replacement lease starts empty: no group, extent, coverage or edge.
    ASSERT_TRUE(rig.store.reset(newer));
    ASSERT_TRUE(rig.core.reset(newer));
    rig.session = newer;
    rig.model = {};
    rig.mirror.clear();
    EXPECT_EQ(rig.core.hourCount() + rig.core.groupCount() + rig.core.coverageSpans(), 0u);
    EXPECT_FALSE(rig.core.covered(newer, absolute({0, 1})));
    EXPECT_FALSE(rig.core.hourAtOrAfter(Lease, 0));
    rig.put(fill(100, Origin, 3 * BTC)); // the same id without its old guard
    rig.put(fill(101, Origin + Hour, 3 * BTC));
    rig.flush();
    EXPECT_TRUE(rig.check("replacement, uncovered").groups.empty());
    rig.cover(Always);
    rig.flush();
    const auto got = rig.check("replacement");
    ASSERT_EQ(got.groups.size(), 1u);
    EXPECT_EQ(got.groups[0].firstId, 101u);

    ASSERT_TRUE(rig.core.invalidate(newer));
    EXPECT_EQ(rig.core.hourCount() + rig.core.groupCount() + rig.core.coverageSpans(), 0u);
    EXPECT_EQ(rig.core.update(rig.store, newer, {}).result, Core::Result::Stale);
    EXPECT_FALSE(rig.core.hourAtOrAfter(newer, 0));
    EXPECT_FALSE(rig.core.reset(newer));
}

TEST(ExecutionVolumeGroups, AStoreOnAnotherSessionOrBehindTheEvidenceDropsEverything) {
    auto rig = midnight();
    ASSERT_TRUE(rig.store.reset({Lease.epoch, Lease.generation + 1}));
    auto update = rig.core.update(rig.store, Lease, {});
    EXPECT_EQ(update.result, Core::Result::Inconsistent);
    EXPECT_TRUE(update.changed.empty());
    EXPECT_EQ(rig.core.hourCount() + rig.core.groupCount() + rig.core.coverageSpans(), 0u);
    EXPECT_EQ(rig.core.update(rig.store, Lease, {}).result, Core::Result::Stale);

    // Claimed fills that the store never held cannot outnumber what it retains.
    Rig other;
    other.cover(Always);
    other.feed({fill(1, Origin - 1), fill(2, Origin)});
    const Fills claimed{fill(3, Origin + 1), fill(4, Origin + 2)};
    update = other.core.update(other.store, Lease, {.inserted = claimed});
    EXPECT_EQ(update.result, Core::Result::Inconsistent);
    EXPECT_EQ(other.core.groupCount(), 0u);

    // One id reported in two hours.
    Rig twice;
    twice.put(fill(5, Origin));
    twice.flush();
    const Fills again{fill(5, Origin + Hour)};
    EXPECT_EQ(twice.core.update(twice.store, Lease, {.inserted = again}).result, Core::Result::Inconsistent);
}

// ----------------------------------------------------------------- arithmetic

TEST(ExecutionVolumeGroups, SumsIdsAndTimesAreCheckedAtTheirExtremes) {
    {
        // 0.5 BTC ends block 0, a fill near int64 max starts block 1. The
        // store takes both, the group sum does not fit.
        const Fills rows{fill(997, Origin - 1), fill(998, Origin, BTC), fill(999, Origin + 1, BTC / 2),
                         fill(1000, Origin + 2, MaxMs - 10), fill(1001, Origin + 3, 5), fill(1002, Origin + 4, 4)};
        Rig rig, single;
        rig.cover(Always);
        single.cover(Always);
        for (const auto& f : rows) {
            EXPECT_EQ(rig.put(f), Store::Result::Inserted);
            single.put(f);
            single.live(f.id); // appended one by one it stops at the same fill
            single.flush();
            single.check("single " + std::to_string(f.id));
        }
        rig.live(1002);
        rig.flush();
        auto got = rig.check("sum across blocks");
        EXPECT_EQ(single.read(), got);
        ASSERT_EQ(got.groups.size(), 1u);
        EXPECT_EQ(got.hours[1].state, HS::Broken);
        EXPECT_EQ(got.hours[1].verifiedThrough, 999u);
        EXPECT_EQ(got.hours[1].lastId, 1002u);

        Rig alone; // the largest size starting a group is one whole group
        alone.cover(Always);
        alone.feed({fill(999, Origin - 1), fill(1000, Origin, MaxMs)});
        got = alone.check("largest fill");
        ASSERT_EQ(got.groups.size(), 1u);
        EXPECT_EQ(got.groups[0].satoshis, MaxMs);
        EXPECT_EQ(got.groups[0].fills, 1u);
    }
    {
        // Id zero has no predecessor. The last id has no successor.
        Rig rig;
        rig.cover(Always);
        rig.put(fill(0, Origin, 2 * BTC));
        rig.put(fill(1, Origin + 1, 2 * BTC));
        rig.put(fill(MaxId - 1, Origin + Hour - 1, 2 * BTC));
        rig.put(fill(MaxId, Origin + Hour, 2 * BTC));
        rig.live(MaxId);
        rig.flush();
        const auto got = rig.check("id extremes");
        ASSERT_EQ(got.groups.size(), 1u);
        EXPECT_EQ(got.groups[0].firstId, MaxId);
        EXPECT_EQ(got.hours[0].state, HS::Unproved);
        EXPECT_EQ(got.hours[1].state, HS::Live);
        EXPECT_EQ(rig.core.find(Lease, MaxId)->lastId, MaxId);
        EXPECT_FALSE(rig.core.find(Lease, 0));
        EXPECT_LE(rig.total.lookups, 16u);
    }
    {
        // The first fill's millisecond cannot be included when it is the last one.
        Rig rig;
        rig.cover({0, MaxMs});
        rig.feed({fill(1, MaxMs - Hour), fill(2, MaxMs, 2 * BTC), fill(3, MaxMs - 1, 2 * BTC)});
        const auto got = rig.check("time extreme");
        EXPECT_TRUE(got.groups.empty());
        EXPECT_EQ(got.hours.back().state, HS::Unproved);
    }
}

TEST(ExecutionVolumeGroups, SparseIdsCostTheirRowsNotTheirDistance) {
    Rig rig;
    rig.cover(Always);
    const uint64_t far[]{5, uint64_t{1} << 33, uint64_t{1} << 52, (uint64_t{1} << 62) + 3, MaxId - 5};
    rig.put(fill(4, Origin - 1));
    for (const auto id : far) rig.put(fill(id, Origin + int64_t(id % 1000), 2 * BTC));
    rig.put(fill(far[2] + 1, Origin + Hour, 2 * BTC)); // an inversion in the middle of nowhere
    rig.put(fill(far[3] + 1, Origin + 2 * Hour, 2 * BTC));
    rig.flush();
    auto got = rig.check("sparse");
    EXPECT_TRUE(got.groups.empty());
    EXPECT_EQ(got.hours[1].state, HS::Withdrawn);

    // Withdraw the lowest and the highest id of hour zero, then the inverting one.
    rig.put(fill(5, Origin, BTC, 1));
    rig.put(fill(MaxId - 5, Origin, BTC, 1));
    rig.flush();
    got = rig.check("extent withdrawn");
    EXPECT_EQ((std::pair{got.hours[1].firstId, got.hours[1].lastId}), (std::pair{far[1], far[3]}));
    rig.put(fill(far[3], Origin, BTC, 1));
    rig.flush();
    got = rig.check("inversion withdrawn");
    EXPECT_EQ(got.hours[1].lastId, far[2]);
    ASSERT_EQ(got.groups.size(), 1u); // hour one, guarded by far[2]
    EXPECT_EQ(got.groups[0].firstId, far[2] + 1);
    EXPECT_LE(rig.total.lookups, 400u); // a few per doubling of the distance, never per id
}

// ---------------------------------------------------------------- work bounds

// One hour of n one-BTC fills behind a guard, loaded in pages of 500.
Rig busyHour(uint64_t n, std::optional<uint64_t> hole = {}) {
    Rig rig;
    rig.cover(Always);
    rig.put(fill(1'000, Origin - 1));
    for (uint64_t i = 1; i <= n; ++i) {
        if (hole != 1'000 + i) rig.put(fill(1'000 + i, Origin + int64_t(i % 977), BTC, 9'000'000 + int64_t(i % 89)));
        if (i % 500 == 0) rig.flush();
    }
    rig.flush();
    return rig;
}

TEST(ExecutionVolumeGroups, AppendsRepairsAndWithdrawalsStayLocalBeyond48kGroups) {
    constexpr uint64_t Small = 1'000, Large = 50'000;
    Core::Work append[2]{};
    for (const auto n : {Small, Large}) {
        auto rig = busyHour(n);
        EXPECT_EQ(rig.check("loaded", n == Small).groups.size(), n);
        auto& worst = append[n == Large];
        for (uint64_t id = 1'001 + n; id < 1'201 + n; ++id) {
            rig.put(fill(id, Origin + 1'000 + int64_t(id % 7), BTC / 2)); // a new group every other fill
            rig.live(id);
            const auto update = rig.flush();
            worst.lookups = std::max(worst.lookups, update.work.lookups);
            worst.hours = std::max(worst.hours, update.work.hours);
            worst.folds = std::max(worst.folds, update.work.folds);
            ASSERT_EQ(update.changed, (std::vector<Core::HourChange>{{Origin, uint32_t(n + (id - 1'001 - n) / 2)}}));
        }
        EXPECT_EQ(rig.check("appended", n == Small).groups.size(), n + 100);
    }
    // The same small cost with fifty times the history.
    EXPECT_EQ(append[0].lookups, append[1].lookups);
    EXPECT_EQ(append[0].hours, append[1].hours);
    EXPECT_LE(append[1].lookups, 2u);
    EXPECT_EQ(append[1].hours, 1u);
    EXPECT_EQ(append[1].folds, 1u);

    // A hole ten ids from the end: only the suffix is read back.
    auto rig = busyHour(Large, 1'000 + Large - 9);
    EXPECT_EQ(rig.check("hole", false).groups.size(), Large - 10);
    std::vector<VolumeGroup> window(8);
    EXPECT_EQ(rig.core.groups(Lease, Origin, uint32_t(Large - 12), window), 2u); // a bounded tail read
    rig.put(fill(1'000 + Large - 9, Origin + 5, BTC));
    auto update = rig.flush();
    EXPECT_EQ(rig.check("hole repaired", false).groups.size(), Large);
    EXPECT_LE(update.work.lookups, 16u);
    EXPECT_EQ(update.work.folds, 10u);
    EXPECT_EQ(update.changed, (std::vector<Core::HourChange>{{Origin, uint32_t(Large - 10)}}));

    // A conflict near the start keeps the closed groups before it.
    EXPECT_EQ(rig.put(fill(1'006, Origin, BTC, 1)), Store::Result::Conflict);
    update = rig.flush();
    EXPECT_EQ(rig.check("early conflict").groups.size(), 5u);
    EXPECT_LE(update.work.lookups, 8u);
    EXPECT_EQ(update.work.folds, 0u);
    EXPECT_EQ(update.changed, (std::vector<Core::HourChange>{{Origin, 5}}));
}

TEST(ExecutionVolumeGroups, TheStoreLimitBoundsTheGroupsAndNewerHoursKeepTheirOrigins) {
    // Three and a half hours of 100,000 one-BTC fills each: every fill is a
    // group, the worst case for retained groups.
    Rig rig;
    rig.cover(Always);
    constexpr uint64_t PerHour = 100'000, Total = 360'000;
    rig.put(fill(0, Origin - 1));
    size_t most = 0;
    for (uint64_t id = 1; id <= Total; ++id) {
        const auto hour = int64_t((id - 1) / PerHour);
        rig.put(fill(id, Origin + hour * Hour + int64_t(id % 1000)));
        if (id % 1000 && id != Total) continue;
        rig.live(id);
        rig.flush();
        most = std::max(most, rig.core.groupCount());
        ASSERT_LE(rig.core.groupCount(), rig.store.retained());
        ASSERT_LE(rig.store.retained(), Store::MaxRecords);
        if (id == 249'000) { // 250 blocks, nothing evicted yet
            const auto got = rig.check("full store", false);
            EXPECT_EQ(got.groups.size(), 249'000u);
            EXPECT_EQ(rig.store.retained(), 249'001u);
        }
        if (id == 250'000) {
            // The first block and the guard are gone: hour zero is unproved,
            // hours one and two still stand on their own pairs.
            const auto got = rig.check("first eviction", false);
            EXPECT_EQ(got.hours[0].state, HS::Unproved);
            EXPECT_EQ(got.hours[0].firstId, 1'000u);
            EXPECT_EQ(got.groups.size(), 150'000u);
            EXPECT_LE(rig.last.work.lookups, 16u);
        }
    }
    EXPECT_EQ(most, 249'000u);
    const auto got = rig.check("end", false);
    ASSERT_EQ(got.hours.size(), 3u); // hour zero left the store entirely
    EXPECT_EQ(got.hours[0].state, HS::Unproved);
    EXPECT_EQ(got.hours[1].state, HS::Complete);
    EXPECT_EQ(got.hours[2].state, HS::Live);
    EXPECT_EQ(got.groups.size(), 160'000u);
    EXPECT_EQ(rig.core.find(Lease, Total)->index, 59'999u);
    // Each fill was folded once on arrival. Nothing was rescanned.
    EXPECT_EQ(rig.total.folds, Total);
    EXPECT_LE(rig.total.lookups, Total / 50);
}

// ----------------------------------------------------------- delivery orders

// One seed's fixed truth: a guard, then five busy hours around a quiet one,
// with ties, reversals inside an hour and fills on both edges of an hour.
struct World {
    static constexpr uint64_t Base = 1'800; // straddles two store blocks
    static constexpr size_t PerHour = 80;
    Fills truth;
    std::vector<int64_t> edges;

    explicit World(uint32_t seed, bool invert = false, size_t n = 401) {
        std::mt19937 rng(seed);
        static constexpr int hours[]{0, 1, 2, 4, 5, 6, 7, 8};
        truth.push_back(fill(Base, Origin - 1 - int64_t(rng() % 1000), 1 + rng() % BTC));
        for (size_t i = 1; i < n; ++i) {
            const auto slot = (i - 1) / PerHour, at = (i - 1) % PerHour;
            int64_t hour = hours[slot % std::size(hours)] + int64_t(8 * (slot / std::size(hours)));
            int64_t offset = at == 0 && rng() % 2 ? 0 : at == PerHour - 1 && rng() % 2 ? Hour - 1
                : int64_t(rng() % 5 ? rng() % Hour : rng() % 3);
            if (invert && rng() % 150 == 0) hour += rng() % 2 ? 1 : -1;
            const int64_t sats = rng() % 9 == 0 ? BTC + rng() % (2 * BTC) : 1 + rng() % (BTC / 3);
            truth.push_back(fill(Base + i, Origin + hour * Hour + offset, sats, 9'000'000 + rng() % 200'000));
        }
        for (int64_t h = -1; h <= 9; ++h)
            for (const int64_t d : {-1, 0, 1}) edges.push_back(Origin + h * Hour + d);
    }
    Time anyRange(std::mt19937& rng) const {
        const auto pick = [&] {
            return rng() % 3 ? truth[rng() % truth.size()].exchangeMs + int64_t(rng() % 4) - 1
                             : edges[rng() % edges.size()];
        };
        auto a = pick(), b = pick();
        if (a > b) std::swap(a, b);
        return {a, b == a ? a + 1 : b};
    }
};

TEST(ExecutionVolumeGroups, OrderedPermutedOverlappingAndReconnectedDeliveriesAgree) {
    World world(20261230);
    auto rows = world.truth;
    rows.erase(rows.begin() + 130);                           // never delivered
    const auto contradicted = rows[250];
    auto other = contradicted;
    ++other.price;
    const uint64_t newest = rows.back().id;
    const std::vector<Time> whole{{Origin - 2 * Hour, Origin + 9 * Hour}};
    std::vector<Time> hourly, ragged;
    for (int64_t h = -2; h < 9; ++h) hourly.push_back({Origin + h * Hour, Origin + (h + 1) * Hour});
    for (int64_t from = Origin - 2 * Hour; from < Origin + 9 * Hour; from += 1'234'567)
        ragged.push_back({from, from + 1'300'000}); // overlapping pieces

    std::vector<Projection> finals;
    const auto finish = [&](Rig& rig, const char* name) {
        rig.put(contradicted);
        rig.put(other);
        rig.live(newest);
        rig.flush();
        finals.push_back(rig.check(name));
        EXPECT_GT(finals.back().groups.size(), 30u) << name;
    };
    {
        Rig rig; // in id order, one fill per update, covered first
        for (const auto r : whole) rig.cover(r);
        for (const auto& f : rows) {
            rig.put(f);
            rig.flush();
        }
        rig.check("ordered");
        finish(rig, "ordered");
    }
    {
        Rig rig; // one batch, covered afterwards hour by hour
        rig.feed(rows);
        for (const auto r : hourly) {
            rig.cover(r);
            rig.flush();
            rig.check("batch cover");
        }
        finish(rig, "batch");
    }
    {
        Rig rig; // newest first, in pages
        auto reversed = rows;
        std::reverse(reversed.begin(), reversed.end());
        for (size_t i = 0; i < reversed.size(); i += 37) {
            for (size_t j = i; j < std::min(i + 37, reversed.size()); ++j) rig.put(reversed[j]);
            rig.cover(ragged[(i / 37) % ragged.size()]);
            rig.flush();
            rig.check("reversed page");
        }
        for (const auto r : ragged) rig.cover(r);
        finish(rig, "reversed");
    }
    {
        Rig rig; // shuffled singles with the evidence scattered between
        auto shuffled = rows;
        std::mt19937 rng(5);
        std::shuffle(shuffled.begin(), shuffled.end(), rng);
        for (size_t i = 0; i < shuffled.size(); ++i) {
            rig.put(shuffled[i]);
            if (i % 40 == 0) rig.cover(hourly[(i / 40) % hourly.size()]);
            rig.flush();
            if (i % 5 == 0) rig.check("shuffled");
        }
        for (const auto r : hourly) rig.cover(r);
        finish(rig, "shuffled");
    }
    {
        Rig rig; // pages that overlap by twenty rows: duplicates admit nothing
        for (const auto r : whole) rig.cover(r);
        for (size_t i = 0; i < rows.size(); i += 30) {
            for (size_t j = i; j < std::min(i + 50, rows.size()); ++j) rig.put(rows[j]);
            rig.flush();
            rig.check("overlapping page");
        }
        finish(rig, "overlapping");
    }
    {
        Rig rig; // live, a disconnect, the tail live again, then history joins
        const size_t cut = rows.size() / 2;
        for (size_t i = cut; i < cut + 60; ++i) {
            rig.put(rows[i]);
            rig.live(rows[i].id);
            rig.flush();
        }
        rig.check("live only");
        EXPECT_EQ(rig.core.groupCount(), 0u); // a live pair proves no origin
        rig.live({});
        rig.flush();
        for (size_t i = rows.size() - 40; i < rows.size(); ++i) rig.put(rows[i]);
        rig.live(newest);
        rig.flush();
        rig.check("reconnected");
        for (const auto r : ragged) rig.cover(r);
        rig.feed(Fills(rows.begin(), rows.begin() + cut + 60)); // overlaps the first live run
        rig.check("history joined");
        rig.feed(Fills(rows.begin() + cut, rows.end()));
        finish(rig, "reconnected");
    }
    ASSERT_EQ(finals.size(), 6u);
    for (size_t i = 1; i < finals.size(); ++i) {
        same(finals[i].hours, finals[0].hours, "delivery hour");
        same(finals[i].groups, finals[0].groups, "delivery group");
    }
}

TEST(ExecutionVolumeGroups, RandomRevisionsMatchTheReferenceAfterEveryUpdate) {
    size_t priced = 0, withdrawn = 0, evictions = 0, live = 0, shorts = 0;
    for (uint32_t seed = 1; seed <= 48; ++seed) {
        SCOPED_TRACE("seed " + std::to_string(seed));
        std::mt19937 rng(seed * 7919);
        const World world(seed, seed % 3 == 0);
        Rig rig;
        const bool evicting = seed % 2 == 0;
        if (evicting) {
            // 247 far blocks: the two blocks of the world are the next victims.
            if (seed % 4 == 0) ASSERT_TRUE(rig.store.pin(Lease, Range{1'000, 1'999}));
            for (uint64_t k = 0; k < 247; ++k) rig.put(fill(5'000'000 + k * 1000, Origin + 20 * Hour + int64_t(k)));
            rig.flush();
        }
        uint64_t farther = 9'000'000;
        for (int step = 0; step < 420; ++step) {
            if (evicting && step >= 250 && rng() % 8 == 0) rig.put(fill(farther += 1000, Origin + 30 * Hour));
            const auto op = rng() % 100;
            if (op < 50) {
                auto f = world.truth[rng() % world.truth.size()];
                if (rng() % 25 == 0) ++f.price; // a contradicting copy, first or second
                rig.put(f);
            } else if (op < 60) {
                const size_t first = rng() % world.truth.size(), n = 5 + rng() % 40;
                for (auto i = first; i < std::min(first + n, world.truth.size()); ++i) rig.put(world.truth[i]);
            } else if (op < 76) {
                rig.cover(world.anyRange(rng));
            } else if (op < 79) {
                rig.cover({Origin - Hour, Origin + 9 * Hour});
            } else if (op < 85) {
                rig.uncover(world.anyRange(rng));
            } else if (op < 92) {
                rig.live(rig.store.latestId(Lease));
            } else if (op < 95) {
                rig.live({});
            }
            if (rng() % 5 < 2) continue; // several facts in one update
            evictions += rig.evicted.size();
            rig.flush();
            const auto got = rig.check("step " + std::to_string(step));
            if (testing::Test::HasFailure()) return;
            priced += got.groups.size();
            for (const auto& h : got.hours) {
                withdrawn += h.state == HS::Withdrawn;
                live += h.state == HS::Live;
            }
            for (const auto& g : got.groups) shorts += g.state == GS::Short;
        }
    }
    // The walk really visited each kind of answer.
    RecordProperty("priced", int(priced));
    RecordProperty("withdrawn", int(withdrawn));
    RecordProperty("evictions", int(evictions));
    RecordProperty("live", int(live));
    RecordProperty("shorts", int(shorts));
    std::cout << "random walk: priced " << priced << " withdrawn " << withdrawn << " evictions " << evictions
              << " live " << live << " shorts " << shorts << '\n';
    EXPECT_GT(priced, 10'000u);
    EXPECT_GT(withdrawn, 100u);
    EXPECT_GT(evictions, 100u);
    EXPECT_GT(live, 100u);
    EXPECT_GT(shorts, 100u);
}
} // namespace
