// Offline trade-ID gap audit. RAWL2/HMC2 are read-only; nothing is written
// except the JSON report, which must lie outside every source root.
// Usage: flow_idgap_audit <raw-root> <hmc-root> <out.json> <from YYYY-MM-DD>
//            [--through-hour <epoch ms>] [--symbols A,B] [--protect <root>]... [--threads N]
// Membership is flow's own: every hour goes through FlowChunkStore::buildHour,
// so a gap is an id jump in what flow ACCEPTED, across hours and midnight. A
// second, continuous JournalFeed pass then says which gap ids the journal ever
// delivered (late after seal, or otherwise not accepted) and which it never did.
// Limits: ids the feed's 16K trade window deduplicates never reach a callback,
// so an id reused with different fields inside that window is not seen here.
// Time inversions compare id-adjacent accepted trades only (numeric id order vs
// exchange time), counted when the later id has the earlier exchange time.
#include "servermodel/FlowChunkStore.hpp"
#include "flow/FlowChunkCodec.hpp"
#include "roller/JournalFeed.hpp"
#include <QCoreApplication>
#include <QDate>
#include <QTimeZone>
#include <atomic>
#include <charconv>
#include <deque>
#include <fcntl.h>
#include <unistd.h>
#include <iostream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <thread>
#include <unordered_map>
#if defined(__APPLE__)
#include <pthread.h>
#include <sys/qos.h>
#endif

namespace fs = std::filesystem;
namespace flow = sentinel::flow;
namespace c = flow::chunks;
namespace roller = sentinel::roller;
using nlohmann::json;
constexpr int64_t Minute = 60000, Hour = 60 * Minute, Day = 24 * Hour;
// Plan section 1: an accepted id more than this far below the accepted maximum is a reset.
constexpr uint64_t ResetDistance = 100'000;
constexpr size_t ExampleCap = 20, RecentCap = 1'000'000;

namespace {
int64_t msOf(const ::Trade &t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(t.timestamp.time_since_epoch()).count();
}
std::optional<uint64_t> numeric(const std::string &id) {
    uint64_t v = 0;
    const auto r = std::from_chars(id.data(), id.data() + id.size(), v);
    if (id.empty() || r.ec != std::errc() || r.ptr != id.data() + id.size()) return {};
    return v;
}
struct Lite {
    uint64_t id = 0; int64_t ms = 0; double price = 0, size = 0; flow::Side side = flow::Side::Unknown;
    bool sameFields(const Lite &o) const { return ms == o.ms && price == o.price && size == o.size && side == o.side; }
};
const char *sideName(flow::Side s) { return s == flow::Side::Buy ? "buy" : s == flow::Side::Sell ? "sell" : "unknown"; }
json toJson(const Lite &t) {
    return {{"id", std::to_string(t.id)}, {"ms", t.ms}, {"price", t.price}, {"size", t.size}, {"aggressor", sideName(t.side)}};
}
std::string iso(int64_t ms) {
    return QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC).toString(Qt::ISODateWithMs).toStdString();
}
// Bounded recent-occurrence memory for field comparison of reused ids.
struct Recent {
    std::unordered_map<uint64_t, Lite> map;
    std::deque<uint64_t> order;
    const Lite *find(uint64_t id) const { auto it = map.find(id); return it == map.end() ? nullptr : &it->second; }
    void add(const Lite &t) {
        if (!map.emplace(t.id, t).second) return;
        order.push_back(t.id);
        if (order.size() > RecentCap) { map.erase(order.front()); order.pop_front(); }
    }
};
struct Interval { uint64_t last; Lite prev, next; };
struct Event { int64_t ms; std::string kind; };
struct HourInfo { std::array<uint8_t, 60> status{}; bool built = false; uint32_t late = 0, rejected = 0, regressions = 0; };

struct ProductAudit {
    std::string symbol;
    int64_t from = 0, through = 0;
    json out = json::object();
    std::map<uint64_t, Interval> gaps; // open intervals of ids flow never accepted
    std::map<int64_t, HourInfo> hours;
    std::set<uint64_t> excluded;       // late after seal, per buildHour evidence
    std::map<uint64_t, int64_t> delivered; // gap ids the continuous feed delivered -> receive - exchange ms
    std::vector<Event> events;
    bool anchored = false;
    Lite last;
    uint64_t accepted = 0, belowAnchor = 0, crossHourDuplicates = 0, crossHourConflicts = 0, nonNumeric = 0;
    uint64_t sameMs = 0, inversions = 0, inversionsSubSecond = 0, inversionsMinuteEdge = 0, inversionsHourEdge = 0; int64_t maxInversionMs = 0;
    json inversionExamples = json::array(), conflictExamples = json::array(), resetExamples = json::array(),
         deliveredConflictExamples = json::array(), hourErrors = json::array();
    uint64_t deliveredConflicts = 0, deliveredDuplicates = 0, resets = 0, largeForwardJumps = 0;
    Recent recentAccepted;

    void inversion(const Lite &earlier, const Lite &later) {
        sameMs += later.ms == earlier.ms;
        if (later.ms >= earlier.ms) return;
        ++inversions; maxInversionMs = std::max(maxInversionMs, earlier.ms - later.ms);
        inversionsSubSecond += earlier.ms - later.ms < 1000;
        inversionsMinuteEdge += earlier.ms / Minute != later.ms / Minute;
        inversionsHourEdge += earlier.ms / Hour != later.ms / Hour;
        if (inversionExamples.size() < ExampleCap)
            inversionExamples.push_back({{"lower", toJson(earlier)}, {"higher", toJson(later)}});
    }
    void accept(const Lite &t) {
        ++accepted;
        if (!anchored) { anchored = true; last = t; recentAccepted.add(t); return; }
        if (t.id > last.id) {
            largeForwardJumps += t.id - last.id > ResetDistance; // a big gap, not a reset
            if (t.id > last.id + 1) gaps.emplace(last.id + 1, Interval{t.id - 1, last, t});
            inversion(last, t);
            last = t; recentAccepted.add(t); return;
        }
        if (last.id - t.id > ResetDistance) {
            ++resets;
            if (resetExamples.size() < ExampleCap) resetExamples.push_back({{"accepted_max", toJson(last)}, {"trade", toJson(t)}});
        }
        auto it = gaps.upper_bound(t.id);
        if (it != gaps.begin() && (--it)->first <= t.id && t.id <= it->second.last) {
            const auto first = it->first; const auto iv = it->second;
            gaps.erase(it);
            inversion(iv.prev, t); inversion(t, iv.next);
            if (first < t.id) gaps.emplace(first, Interval{t.id - 1, iv.prev, t});
            if (t.id < iv.last) gaps.emplace(t.id + 1, Interval{iv.last, t, iv.next});
            recentAccepted.add(t); return;
        }
        // Accepted in an earlier hour already, or below the first anchor.
        if (const auto *seen = recentAccepted.find(t.id)) {
            ++crossHourDuplicates;
            if (!seen->sameFields(t)) {
                ++crossHourConflicts;
                if (conflictExamples.size() < ExampleCap) conflictExamples.push_back({{"first", toJson(*seen)}, {"again", toJson(t)}});
            }
        } else ++belowAnchor;
    }

    void scanHours(recording::FlowStore &archiveOwner, recording::FlowChunkStore &store) {
        const auto archive = archiveOwner.archive(symbol);
        std::optional<int64_t> gridDay;
        std::optional<recording::FlowStoreGridValues> grid;
        for (int64_t hour = from; hour <= through; hour += Hour) {
            auto &info = hours[hour];
            try {
                if (!gridDay || *gridDay != hour / Day * Day) {
                    gridDay = hour / Day * Day; grid.reset();
                    grid = archiveOwner.gridFor(symbol, *gridDay, *archive.catalog);
                }
                if (!grid) continue; // no grid for this day: hours stay unbuilt
                const auto scan = store.buildHour(symbol, hour, *grid, *archive.catalog, {}, true);
                if (!scan.source) continue;
                info.built = true; info.late = scan.late; info.rejected = scan.rejected; info.regressions = scan.regressions;
                const auto chunk = c::decode(scan.section.payload, Minute, hour, 60, false, uint64_t(1) << scan.section.stepExponent);
                for (const auto &run : chunk.coverage)
                    for (auto s = run.fromSlot; s < run.toSlot && s < 60; ++s) info.status[s] = uint8_t(run.status);
                std::vector<Lite> trades;
                trades.reserve(scan.accepted.size());
                for (const auto &t : scan.accepted) {
                    const auto id = numeric(t.id);
                    if (!id) { ++nonNumeric; continue; }
                    trades.push_back({*id, t.exchangeMs, t.price, t.size, t.side});
                }
                std::sort(trades.begin(), trades.end(), [](const Lite &a, const Lite &b) { return a.id < b.id; });
                for (const auto &t : trades) accept(t);
                for (const auto &t : scan.excluded) if (const auto id = numeric(t.id)) excluded.insert(*id);
            } catch (const std::exception &e) {
                hourErrors.push_back({{"hour", iso(hour)}, {"error", e.what()}});
            }
        }
    }

    // One continuous feed over the whole catalog: which gap ids were ever
    // delivered, journal boundaries and reconnects, and reused ids.
    void scanDeliveries(recording::FlowStore &archiveOwner) {
        const auto archive = archiveOwner.archive(symbol);
        const auto &files = archive.catalog->files();
        if (files.empty()) return;
        roller::JournalReader reader(*archive.catalog, roller::JournalPos{symbol, files[0].run, files[0].firstBlock, 0});
        roller::JournalFeed feed(symbol);
        Recent recent;
        int64_t receive = 0;
        std::string lastRun;
        bool runChanged = false, gapBefore = false;
        feed.onInvalid = [&](int64_t ms, const std::string &reason) {
            std::string kind = reason;
            if (reason == "journal boundary") kind = gapBefore ? "journal_gap" : runChanged ? "new_run" : "connection_change";
            else if (reason == "transport up" || reason == "transport down/stop") kind = "reconnect";
            if (ms >= from - Hour) events.push_back({ms, kind});
        };
        feed.onTrade = [&](const ::Trade &v) {
            const auto id = numeric(v.trade_id);
            if (!id) return;
            const Lite t{*id, msOf(v), v.price, v.size,
                v.side == AggressorSide::Buy ? flow::Side::Buy : v.side == AggressorSide::Sell ? flow::Side::Sell : flow::Side::Unknown};
            if (const auto *seen = recent.find(*id)) {
                ++deliveredDuplicates;
                if (!seen->sameFields(t)) {
                    ++deliveredConflicts;
                    if (deliveredConflictExamples.size() < ExampleCap) deliveredConflictExamples.push_back({{"first", toJson(*seen)}, {"again", toJson(t)}});
                }
            } else recent.add(t);
            auto it = gaps.upper_bound(*id);
            if (it != gaps.begin() && (--it)->first <= *id && *id <= it->second.last && !delivered.contains(*id))
                delivered.emplace(*id, receive - t.ms);
        };
        roller::JournalRecord input;
        try {
            while (reader.next(input)) {
                receive = input.record.time.systemNs / 1'000'000;
                if (receive > through + 7 * Hour) break; // late deliveries arrive within minutes
                runChanged = input.pos.run != lastRun; gapBefore = input.gapBefore; lastRun = input.pos.run;
                feed.apply(input);
            }
        } catch (const std::exception &e) {
            out["delivery_scan_error"] = e.what();
        }
        out["delivery_scan_damaged_regions"] = reader.damaged();
        std::sort(events.begin(), events.end(), [](const Event &a, const Event &b) { return a.ms < b.ms; });
    }

    uint8_t statusAt(int64_t minute) const {
        const auto it = hours.find(minute / Hour * Hour);
        if (it == hours.end() || !it->second.built) return 0;
        return it->second.status[(minute % Hour) / Minute];
    }
    std::string cause(const Interval &iv) const {
        // Outage first: a recording hole explains everything inside it.
        for (int64_t m = iv.prev.ms / Minute * Minute; m <= iv.next.ms / Minute * Minute; m += Minute) {
            const auto s = statusAt(m);
            if (s == uint8_t(c::Status::Unrecorded) || (s == 0 && m >= from && m < through + Hour)) return "outage";
        }
        const auto lo = std::lower_bound(events.begin(), events.end(), iv.prev.ms - 2000, [](const Event &e, int64_t v) { return e.ms < v; });
        std::set<std::string> kinds;
        for (auto it = lo; it != events.end() && it->ms <= iv.next.ms + 30000; ++it) kinds.insert(it->kind);
        for (const char *k : {"journal_gap", "new_run", "reconnect", "connection_change"})
            if (kinds.contains(k)) return k == std::string("journal_gap") || k == std::string("new_run") ? "journal_boundary" : "reconnect_window";
        if (!kinds.empty()) return "sequence_invalid";
        return "none";
    }

    void finish() {
        json gapList = json::array();
        std::map<std::string, std::pair<uint64_t, uint64_t>> byCause;
        std::set<int64_t> v2All, v2Rest;
        uint64_t missing = 0, lateIds = 0, laterIds = 0, neverIds = 0, gapsWithNever = 0, crossHour = 0, crossMidnight = 0;
        std::map<int64_t, json> days;
        auto dayOf = [&](int64_t ms) -> json & {
            auto &d = days[ms / Day * Day];
            if (d.is_null()) d = {{"day", QDateTime::fromMSecsSinceEpoch(ms / Day * Day, QTimeZone::UTC).date().toString("yyyy-MM-dd").toStdString()},
                {"hours_built", 0}, {"hours_partial_today", 0}, {"minutes_partial_today", 0}, {"minutes_unrecorded", 0},
                {"minutes_complete_today", 0}, {"late_trades", 0}, {"rejected_trades", 0}, {"gaps", 0}, {"missing_ids", 0},
                {"never_delivered_ids", 0}, {"v2_partial_minutes", 0}, {"v2_partial_minutes_if_only_never_delivered_open", 0}};
            return d;
        };
        for (const auto &[first, iv] : gaps) {
            const uint64_t count = iv.last - first + 1;
            uint64_t late = 0, later = 0, never = 0;
            int64_t maxDelay = INT64_MIN;
            json neverRanges = json::array();
            std::optional<std::pair<uint64_t, uint64_t>> run;
            auto flush = [&] { if (run) { neverRanges.push_back({std::to_string(run->first), std::to_string(run->second)}); run.reset(); } };
            if (count <= 50'000'000) {
                for (uint64_t id = first; id <= iv.last; ++id) {
                    if (excluded.contains(id)) { ++late; flush(); continue; }
                    if (const auto d = delivered.find(id); d != delivered.end()) { ++later; maxDelay = std::max(maxDelay, d->second); flush(); continue; }
                    ++never;
                    if (run && run->second + 1 == id) run->second = id; else { flush(); run = {id, id}; }
                }
                flush();
            }
            const auto why = cause(iv);
            byCause[why].first += 1; byCause[why].second += count;
            missing += count; lateIds += late; laterIds += later; neverIds += never;
            if (never) ++gapsWithNever;
            const bool hourEdge = iv.prev.ms / Hour != iv.next.ms / Hour, midnight = iv.prev.ms / Day != iv.next.ms / Day;
            crossHour += hourEdge; crossMidnight += midnight;
            uint64_t touched = 0;
            for (int64_t m = iv.prev.ms / Minute * Minute; m <= iv.next.ms / Minute * Minute; m += Minute) {
                if (m < from || m >= through + Hour) continue;
                const auto s = statusAt(m);
                if (s == uint8_t(c::Status::Unrecorded) || s == 0) continue;
                ++touched; v2All.insert(m); if (never) v2Rest.insert(m);
            }
            auto &d = dayOf(iv.next.ms);
            d["gaps"] = d["gaps"].get<uint64_t>() + 1;
            d["missing_ids"] = d["missing_ids"].get<uint64_t>() + count;
            d["never_delivered_ids"] = d["never_delivered_ids"].get<uint64_t>() + never;
            json g = {{"first_id", std::to_string(first)}, {"last_id", std::to_string(iv.last)}, {"count", count},
                {"a", toJson(iv.prev)}, {"b", toJson(iv.next)}, {"a_time", iso(iv.prev.ms)}, {"b_time", iso(iv.next.ms)},
                {"cause", why}, {"crosses_hour", hourEdge}, {"crosses_midnight", midnight}, {"minutes_touched", touched},
                {"late_after_seal", late}, {"delivered_not_accepted", later}, {"never_delivered", never},
                {"never_ranges", neverRanges}};
            if (maxDelay != INT64_MIN) g["max_delivery_delay_ms"] = maxDelay;
            gapList.push_back(std::move(g));
        }
        uint64_t partialHours = 0, partialMinutes = 0, unrecorded = 0, complete = 0, built = 0;
        json unbuilt = json::array();
        for (const auto &[hour, info] : hours) {
            if (!info.built) { unbuilt.push_back(iso(hour)); continue; }
            auto &d = dayOf(hour);
            ++built; d["hours_built"] = d["hours_built"].get<uint64_t>() + 1;
            d["late_trades"] = d["late_trades"].get<uint64_t>() + info.late;
            d["rejected_trades"] = d["rejected_trades"].get<uint64_t>() + info.rejected;
            uint64_t p = 0, u = 0, k = 0;
            for (auto s : info.status) {
                p += s == uint8_t(c::Status::Partial); u += s == uint8_t(c::Status::Unrecorded); k += s == uint8_t(c::Status::Complete);
            }
            partialHours += p != 0; partialMinutes += p; unrecorded += u; complete += k;
            d["hours_partial_today"] = d["hours_partial_today"].get<uint64_t>() + (p != 0);
            d["minutes_partial_today"] = d["minutes_partial_today"].get<uint64_t>() + p;
            d["minutes_unrecorded"] = d["minutes_unrecorded"].get<uint64_t>() + u;
            d["minutes_complete_today"] = d["minutes_complete_today"].get<uint64_t>() + k;
        }
        for (auto m : v2All) { auto &d = dayOf(m); d["v2_partial_minutes"] = d["v2_partial_minutes"].get<uint64_t>() + 1; }
        for (auto m : v2Rest) { auto &d = dayOf(m); d["v2_partial_minutes_if_only_never_delivered_open"] = d["v2_partial_minutes_if_only_never_delivered_open"].get<uint64_t>() + 1; }
        json causes = json::object();
        for (const auto &[k, v] : byCause) causes[k] = {{"gaps", v.first}, {"ids", v.second}};
        json dayList = json::array();
        for (auto &[_, d] : days) dayList.push_back(std::move(d));
        out["symbol"] = symbol;
        out["summary"] = {{"hours_built", built}, {"hours_unbuilt", unbuilt.size()}, {"hour_errors", hourErrors.size()},
            {"accepted_trades", accepted}, {"max_accepted_id", std::to_string(anchored ? last.id : 0)},
            {"gaps", gaps.size()}, {"missing_ids", missing}, {"late_after_seal_ids", lateIds},
            {"delivered_not_accepted_ids", laterIds}, {"never_delivered_ids", neverIds},
            {"gaps_needing_rest", gaps.size()}, {"ids_needing_rest", missing}, {"gaps_with_never_delivered_ids", gapsWithNever}, {"gaps_crossing_hour", crossHour}, {"gaps_crossing_midnight", crossMidnight},
            {"by_cause", causes}, {"partial_hours_today", partialHours}, {"partial_minutes_today", partialMinutes},
            {"unrecorded_minutes", unrecorded}, {"complete_minutes_today", complete},
            {"v2_partial_minutes", v2All.size()}, {"v2_partial_minutes_if_only_never_delivered_open", v2Rest.size()}};
        out["anomalies"] = {{"id_adjacent_same_ms", sameMs}, {"time_inversions", inversions}, {"time_inversions_under_1s", inversionsSubSecond},
            {"time_inversions_1s_or_more", inversions - inversionsSubSecond},
            {"time_inversions_crossing_minute", inversionsMinuteEdge}, {"time_inversions_crossing_hour", inversionsHourEdge},
            {"max_inversion_ms", maxInversionMs},
            {"inversion_examples", inversionExamples}, {"accepted_in_two_hours", crossHourDuplicates},
            {"accepted_in_two_hours_field_conflicts", crossHourConflicts}, {"accepted_conflict_examples", conflictExamples},
            {"delivered_duplicates_beyond_feed_window", deliveredDuplicates},
            {"delivered_duplicate_field_conflicts", deliveredConflicts}, {"delivered_conflict_examples", deliveredConflictExamples},
            {"resets", resets}, {"reset_distance", ResetDistance}, {"large_forward_jumps", largeForwardJumps}, {"reset_examples", resetExamples}, {"non_numeric_ids", nonNumeric},
            {"accepted_below_first_anchor", belowAnchor}};
        out["hours_unbuilt"] = unbuilt;
        out["hour_errors"] = hourErrors;
        out["days"] = dayList;
        out["gap_list"] = gapList;
    }
};
std::vector<std::string> split(const std::string &s) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at <= s.size()) { const auto n = s.find(',', at); out.push_back(s.substr(at, n - at)); if (n == std::string::npos) break; at = n + 1; }
    return out;
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    try {
        if (argc < 5) throw std::invalid_argument("usage: flow_idgap_audit RAW HMC OUT.json FROM-YYYY-MM-DD [--through-hour MS] [--symbols A,B] [--protect ROOT]... [--threads N]");
        const fs::path raw = argv[1], hmc = argv[2], outPath = fs::absolute(argv[3]);
        const auto fromDate = QDate::fromString(argv[4], "yyyy-MM-dd");
        if (!fromDate.isValid()) throw std::invalid_argument("invalid from date");
        const int64_t from = fromDate.startOfDay(QTimeZone::UTC).toMSecsSinceEpoch();
        const int64_t now = QDateTime::currentMSecsSinceEpoch();
        int64_t through = (now - Hour - 2 * 300000) / Hour * Hour;
        std::vector<std::string> symbols;
        std::vector<fs::path> protect;
        unsigned threads = 2;
        for (int a = 5; a < argc; ++a) {
            const std::string_view arg = argv[a];
            if (a + 1 >= argc) throw std::invalid_argument("missing value");
            if (arg == "--through-hour") through = std::stoll(argv[++a]) / Hour * Hour;
            else if (arg == "--symbols") symbols = split(argv[++a]);
            else if (arg == "--protect") protect.emplace_back(argv[++a]);
            else if (arg == "--threads") threads = unsigned(std::stoul(argv[++a]));
            else throw std::invalid_argument("unknown option");
        }
        if (symbols.empty())
            for (const auto &e : fs::directory_iterator(raw)) if (e.is_directory() && e.path().filename().string()[0] != '.') symbols.push_back(e.path().filename().string());
        std::sort(symbols.begin(), symbols.end());
        const auto scratch = outPath.parent_path();
        if (recording::flowRootFor(scratch.string(), hmc, raw, {}, protect).empty())
            throw std::invalid_argument("output overlaps source data");
        recording::FlowStore::Options sources;
        sources.journalRoot = raw; sources.hmc2Root = hmc; sources.root = scratch / "unused-fld";
        sources.symbols = symbols; sources.protectedRoots = protect;
        sources.hourThrough = [](const std::string &) { return INT64_MAX / Day * Day; };
        recording::FlowStore archiveOwner(sources); // never started: builds nothing
        recording::FlowChunkStore::Options options; options.root = scratch / "unused-flc"; options.lowerPriority = false;
        const auto started = std::chrono::steady_clock::now();
        std::vector<ProductAudit> audits(symbols.size());
        std::atomic<size_t> next{0};
        std::mutex logMutex;
        auto worker = [&] {
#if defined(__APPLE__)
            pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
            recording::FlowChunkStore store(archiveOwner, options); // never started: only buildHour is used
            for (size_t i; (i = next++) < symbols.size();) {
                auto &p = audits[i];
                p.symbol = symbols[i]; p.from = from; p.through = through;
                const auto t0 = std::chrono::steady_clock::now();
                try {
                    p.scanHours(archiveOwner, store);
                    const auto t1 = std::chrono::steady_clock::now();
                    p.scanDeliveries(archiveOwner);
                    const auto t2 = std::chrono::steady_clock::now();
                    p.finish();
                    p.out["hour_scan_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
                    p.out["delivery_scan_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count();
                } catch (const std::exception &e) { p.out["symbol"] = p.symbol; p.out["error"] = e.what(); }
                std::lock_guard lock(logMutex);
                std::cerr << "flow_idgap_audit: " << p.symbol << " done in "
                          << std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count() << " s\n";
            }
        };
        std::vector<std::thread> pool;
        for (unsigned t = 0; t < std::max(1u, std::min<unsigned>(threads, symbols.size())); ++t) pool.emplace_back(worker);
        for (auto &t : pool) t.join();
        json report = {{"tool", "flow_idgap_audit"}, {"raw_root", raw.string()}, {"hmc_root", hmc.string()},
            {"from", iso(from)}, {"through_hour", iso(through)}, {"seal_window_ms", options.rules.sealWindowMs},
            {"scan_ms", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()},
            {"products", json::object()}};
        for (auto &p : audits) report["products"][p.symbol] = std::move(p.out);
        const auto tmp = outPath.string() + ".tmp";
        // Exclusive create, never through a link: a planted tmp link cannot redirect the write.
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (fd < 0) throw std::runtime_error("cannot create report temp file (exists or link): " + tmp);
        const auto text = report.dump(1) + '\n';
        for (size_t done = 0; done < text.size();) {
            const auto n = ::write(fd, text.data() + done, text.size() - done);
            if (n <= 0) { ::close(fd); ::unlink(tmp.c_str()); throw std::runtime_error("cannot write report"); }
            done += size_t(n);
        }
        if (::fsync(fd) != 0 || ::close(fd) != 0) { ::unlink(tmp.c_str()); throw std::runtime_error("cannot write report"); }
        fs::rename(tmp, outPath); // replaces a link at outPath itself, never its target
        return 0;
    } catch (const std::exception &e) { std::cerr << "flow_idgap_audit: " << e.what() << '\n'; return 1; }
}
