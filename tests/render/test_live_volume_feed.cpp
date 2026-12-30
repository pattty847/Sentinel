// Synthetic exchange rows only. The fake source emits on the GUI thread and the
// feed's real worker and queued return are used throughout. Both clocks are
// controlled. Every update is applied to a separate consumer and compared with
// an independent reduction of the evidence the test itself supplied.
#include "datasources/LiveExecutionFeed.hpp"
#include "datasources/IGridDataSource.hpp"
#include <gtest/gtest.h>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>
#include <algorithm>
#include <map>
#include <set>
#include <sstream>

struct LiveExecutionFeedTest {
    static void tick(LiveExecutionFeed& feed) { feed.onClock(); }
    static void hour(LiveExecutionFeed& feed) { feed.onHour(); }
    static auto probe(const LiveExecutionFeed& feed) { return feed.probe(); }
};

namespace {
using Feed = LiveExecutionFeed;
using History = Feed::History;
using Problem = Feed::Problem;
using Stream = Feed::Stream;
using Range = Feed::IdRange;
using Window = Feed::Window;
using Group = Feed::VolumeGroup;
using GroupState = sentinel::marketdata::VolumeGroupState;
using HourState = sentinel::marketdata::VolumeHourState;
using Page = protocol::tradewire::Page;
using Row = protocol::tradewire::Row;
constexpr int64_t Hour = 3'600'000;
constexpr int64_t Btc = 100'000'000;
// 2020-01-02T00:00:00Z, the origin of the worked examples. Hour 0 starts at
// UTC midnight, so the hour before it is the previous day.
constexpr int64_t Origin = 1'577'923'200'000;
constexpr auto OneBtc = Feed::Selection::oneBtc();
constexpr std::string_view TooMany = "trade history exceeds 100000 trades";

constexpr int64_t hourOf(int64_t ms) { return ms - ms % Hour; }
constexpr Window W(int64_t from, int64_t to) { return {Origin + from, Origin + to}; }

bool until(auto predicate) {
    QElapsedTimer hang;
    hang.start();
    while (!predicate() && hang.elapsed() < 15'000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    return predicate();
}

struct Fill {
    uint64_t id;
    int64_t ms, satoshis, cents;
    bool operator==(const Fill&) const = default;
};
constexpr Fill at(uint64_t id, int64_t ms, int64_t satoshis, int64_t cents = 10'000'000) {
    return {id, Origin + ms, satoshis, cents};
}
Row wire(const Fill& f) {
    return {std::to_string(f.id), f.ms, double(f.cents) / 100, double(f.satoshis) / 100'000'000,
            AggressorSide::Buy, 1};
}
Trade trade(const Fill& f) {
    const auto r = wire(f);
    return {std::chrono::system_clock::time_point{std::chrono::milliseconds(r.exchangeMs)},
            "BTC-USD", r.id, r.side, r.price, r.size};
}

// ---- The independent reference. It shares no code with the product. ----
struct Evidence {
    std::map<uint64_t, Fill> rows; // agreeing identities the worker's store should hold
    std::set<uint64_t> disputed;   // identities withdrawn by a disagreeing copy
    std::vector<Window> cover;     // every interval an eligible reply attested, as sent
    std::optional<uint64_t> liveTop;
    void admit(const Fill& f) {
        if (disputed.contains(f.id)) return;
        const auto [it, fresh] = rows.try_emplace(f.id, f);
        if (fresh || it->second == f) return;
        rows.erase(it);
        disputed.insert(f.id);
    }
    void evict(uint64_t first, uint64_t last) {
        rows.erase(rows.lower_bound(first), rows.upper_bound(last));
        disputed.erase(disputed.lower_bound(first), disputed.upper_bound(last));
    }
};
struct Expected {
    HourState state = HourState::Unproved;
    uint64_t firstId = 0, lastId = 0;
    std::vector<Group> groups;
};

std::map<int64_t, Expected> reduce(const Evidence& e, int64_t clockHour) {
    auto spans = e.cover;
    std::sort(spans.begin(), spans.end(), [](Window a, Window b) { return a.from < b.from; });
    std::vector<Window> merged;
    for (const auto s : spans) {
        if (!merged.empty() && s.from <= merged.back().to) merged.back().to = std::max(merged.back().to, s.to);
        else merged.push_back(s);
    }
    const auto attested = [&](int64_t from, int64_t to) {
        return std::any_of(merged.begin(), merged.end(), [&](Window s) { return s.from <= from && to <= s.to; });
    };
    struct Extent {
        uint64_t min, max;
        bool implicated = false, active = false;
    };
    std::map<int64_t, Extent> hours;
    for (const auto& [id, f] : e.rows) {
        const auto [it, fresh] = hours.try_emplace(hourOf(f.ms), Extent{id, id});
        it->second.max = id; // ascending ids
    }
    for (auto a = hours.begin(); a != hours.end(); ++a)
        for (auto b = std::next(a); b != hours.end(); ++b)
            if (b->second.min < a->second.max) a->second.implicated = b->second.implicated = true;
    for (auto& [hour, x] : hours) {
        const auto guard = x.min ? e.rows.find(x.min - 1) : e.rows.end();
        x.active = !x.implicated && guard != e.rows.end() && hourOf(guard->second.ms) < hour &&
            attested(guard->second.ms, e.rows.at(x.min).ms + 1);
    }
    uint64_t latest = e.rows.empty() ? 0 : e.rows.rbegin()->first;
    if (!e.disputed.empty()) latest = std::max(latest, *e.disputed.rbegin());

    std::map<int64_t, Expected> out;
    for (const auto& [hour, x] : hours) {
        auto& result = out[hour];
        result.firstId = x.min;
        result.lastId = x.max;
        result.state = x.implicated ? HourState::Withdrawn : HourState::Unproved;
        if (!x.active) continue;
        Group open{};
        uint64_t verified = 0;
        for (auto id = x.min;; ++id) {
            const auto it = e.rows.find(id);
            if (it == e.rows.end() || hourOf(it->second.ms) != hour) break;
            const auto& f = it->second;
            if (!open.fills) open = {hour, uint32_t(result.groups.size()), 0, id, id, f.ms, f.ms,
                                     f.cents, f.cents, f.cents, f.cents, 0, GroupState::Threshold};
            ++open.fills;
            open.lastId = id;
            open.lastMs = f.ms;
            open.high = std::max(open.high, f.cents);
            open.low = std::min(open.low, f.cents);
            open.close = f.cents;
            open.satoshis += f.satoshis;
            verified = id;
            if (open.satoshis >= Btc) {
                result.groups.push_back(open);
                open = {};
            }
        }
        result.state = HourState::Broken;
        if (verified != x.max) continue;
        const auto next = std::find_if(hours.begin(), hours.end(),
                                       [&](const auto& h) { return h.second.min == x.max + 1; });
        if (next == hours.end()) {
            if (e.liveTop == x.max && latest == x.max && hour == clockHour) result.state = HourState::Live;
        } else if (next->second.active && (!open.fills || next->first - hour == Hour)) {
            result.state = HourState::Complete;
        }
        if (open.fills && result.state != HourState::Broken) {
            open.state = result.state == HourState::Complete ? GroupState::Short : GroupState::Forming;
            result.groups.push_back(open);
        }
    }
    return out;
}

struct Request {
    quint64 id;
    Window window;
    Page page(std::string status = "complete", std::string reason = {}) const {
        Page p;
        p.req = id;
        p.symbol = "BTC-USD";
        p.status = std::move(status);
        p.reason = std::move(reason);
        p.startMs = p.coveredFromMs = window.from;
        p.endMs = window.to;
        p.coveredToMs = p.status == "refused" ? window.from : window.to;
        return p;
    }
};

struct Source : IGridDataSource {
    std::vector<Request> requests;
    std::set<quint64> ids;
    void subscribe(const QString&) override { ADD_FAILURE() << "unexpected subscription"; }
    void unsubscribe(const QString&) override { ADD_FAILURE() << "unexpected unsubscribe"; }
    void setCandleHistoryViewport(const QString&, int64_t, qint64, qint64) override { ADD_FAILURE(); }
    void sendTradeCommand(const trading::TradeCommand&) override { ADD_FAILURE(); }
    void sendAlgoCommand(const std::string&, const std::string&, const std::string&,
                         const trading::AlgoParams&, const std::string&) override { ADD_FAILURE(); }
    const LiveOrderBook& getDirectLiveOrderBook(const std::string&) const override {
        static const LiveOrderBook book;
        return book;
    }
    void requestTradeHistory(const QString& product, int64_t start, int64_t end, quint64 id) override {
        EXPECT_EQ(QThread::currentThread(), thread());
        EXPECT_TRUE(connectionState().value_or(false));
        EXPECT_EQ(product, QStringLiteral("BTC-USD"));
        EXPECT_GT(id, 0u);
        EXPECT_TRUE(ids.insert(id).second);
        EXPECT_GE(start, 0);
        EXPECT_GT(end, start);
        EXPECT_LE(end - start, Hour);
        requests.push_back({id, {start, end}});
    }
    void respond(Page page) {
        QMetaObject::invokeMethod(this, [this, p = std::make_shared<const Page>(std::move(page))] {
            emit tradeHistoryReceived(p);
        }, Qt::QueuedConnection);
    }
};

struct LiveVolume : testing::Test {
    struct View {
        Feed::VolumeHour meta;
        uint32_t first = 0;
        std::vector<Group> groups;
    };
    int64_t utc = Origin + 3'599'999, steady = 0, clockHour = 0;
    Feed::Clock clock{[this] { return utc; }, [this] { return steady; }};
    std::unique_ptr<Source> source = std::make_unique<Source>();
    std::unique_ptr<Feed> feed = std::make_unique<Feed>(source.get(), nullptr, clock);
    Evidence ev;
    std::map<uint64_t, Fill> sent; // the first copy of every identity this test ever emitted
    std::map<int64_t, View> view;
    std::vector<Feed::VolumePublication> log;
    Feed::VolumePublication last;
    Feed::Publication ticks;
    size_t tickUpdates = 0, answered = 0, removals = 0;

    void SetUp() override {
        QObject::connect(feed.get(), &Feed::changed, feed.get(), [this](Feed::Publication update) {
            ticks = std::move(update);
            ++tickUpdates;
        });
        QObject::connect(feed.get(), &Feed::volumeChanged, feed.get(),
                         [this](Feed::VolumePublication update) { consume(std::move(update)); });
    }

    // No group may hold anything but real, consecutive, whole fills.
    void real(const Group& g) {
        ASSERT_GE(g.lastId, g.firstId);
        EXPECT_EQ(g.fills, g.lastId - g.firstId + 1);
        int64_t sum = 0, high = 0, low = 0, lastSize = 0;
        for (auto id = g.firstId; id <= g.lastId; ++id) {
            const auto it = sent.find(id);
            ASSERT_NE(it, sent.end()) << "group holds an id that was never supplied: " << id;
            const auto& f = it->second;
            EXPECT_EQ(hourOf(f.ms), g.hourMs);
            if (id == g.firstId) {
                EXPECT_EQ(g.firstMs, f.ms);
                EXPECT_EQ(g.open, f.cents);
                high = low = f.cents;
            }
            if (id == g.lastId) {
                EXPECT_EQ(g.lastMs, f.ms);
                EXPECT_EQ(g.close, f.cents);
            }
            high = std::max(high, f.cents);
            low = std::min(low, f.cents);
            sum += lastSize = f.satoshis;
        }
        EXPECT_EQ(g.satoshis, sum);
        EXPECT_EQ(g.high, high);
        EXPECT_EQ(g.low, low);
        EXPECT_LT(sum - lastSize, Btc) << "a group continued past its crossing fill";
        EXPECT_EQ(g.state == GroupState::Threshold, sum >= Btc);
    }

    void consume(Feed::VolumePublication update) {
        EXPECT_EQ(QThread::currentThread(), QCoreApplication::instance()->thread());
        if (last) {
            EXPECT_GT(update->revision, last->revision);
            EXPECT_GE(update->generation, last->generation);
            if (update->generation != last->generation) EXPECT_TRUE(update->reset);
        }
        EXPECT_EQ(update->satoshis, Feed::OneBtc);
        EXPECT_EQ(update->work.tickKeys, 0u) << "a volume batch computed a tick position";
        EXPECT_FALSE(update->status.loadingBefore);
        EXPECT_FALSE(update->status.loadingAfter);
        EXPECT_LE(update->status.retained, 250'000u);
        EXPECT_LE(update->status.requests, Feed::MaxRequests);
        if (update->reset) view.clear();
        std::optional<int64_t> prior;
        size_t payload = 0;
        for (const auto& change : update->hours) {
            const auto key = change.hour.hourMs;
            if (prior) EXPECT_GT(key, *prior);
            prior = key;
            EXPECT_EQ(key % Hour, 0);
            if (change.removed) {
                EXPECT_TRUE(change.groups.empty());
                EXPECT_EQ(view.erase(key), 1u);
                ++removals;
                continue;
            }
            auto& hour = view[key];
            ASSERT_GE(change.fromIndex, change.firstIndex);
            const auto end = hour.first + uint32_t(hour.groups.size());
            if (change.firstIndex < hour.first || change.firstIndex >= end) {
                // Nothing delivered earlier can be kept across this move.
                EXPECT_EQ(change.fromIndex, change.firstIndex);
                hour.groups.clear();
            } else {
                hour.groups.erase(hour.groups.begin(), hour.groups.begin() + (change.firstIndex - hour.first));
            }
            hour.first = change.firstIndex;
            const size_t keep = change.fromIndex - change.firstIndex;
            ASSERT_LE(keep, hour.groups.size()) << "told to keep groups that were never delivered";
            hour.groups.resize(keep);
            for (const auto& g : change.groups) {
                EXPECT_EQ(g.hourMs, key);
                EXPECT_EQ(g.index, hour.first + hour.groups.size());
                ASSERT_NO_FATAL_FAILURE(real(g));
                hour.groups.push_back(g);
            }
            hour.meta = change.hour;
            EXPECT_LE(hour.first + hour.groups.size(), change.hour.groups);
            payload += change.groups.size();
        }
        EXPECT_EQ(update->work.copied, payload);
        EXPECT_LE(payload, Feed::MaxVolumeGroups);
        size_t delivered = 0, total = 0;
        bool cropped = false;
        for (const auto& [key, hour] : view) {
            delivered += hour.groups.size();
            total += hour.meta.groups;
            cropped |= hour.first > 0 || hour.first + hour.groups.size() < hour.meta.groups;
        }
        EXPECT_EQ(update->volume.delivered, delivered);
        EXPECT_EQ(update->volume.groups, total);
        EXPECT_EQ(update->volume.hours, view.size());
        EXPECT_EQ(update->volume.cropped, cropped);
        EXPECT_LE(delivered, Feed::MaxVolumeGroups);
        const auto& cover = update->volume.coverage;
        EXPECT_LE(cover.size(), 1024u);
        for (size_t i = 0; i < cover.size(); ++i) {
            EXPECT_LT(cover[i].from, cover[i].to);
            if (i) EXPECT_LT(cover[i - 1].to, cover[i].from);
        }
        last = update;
        log.push_back(std::move(update));
    }

    // Membership, state, prices and quantities against a fresh reduction.
    std::string diff() const { return diff(reduce(ev, clockHour)); }
    std::string diff(const std::map<int64_t, Expected>& expected) const {
        std::ostringstream out;
        for (const auto& [key, want] : expected) {
            const auto it = view.find(key);
            if (it == view.end()) {
                out << "hour " << (key - Origin) << " missing; ";
                continue;
            }
            const auto& have = it->second;
            if (have.meta.state != want.state)
                out << "hour " << (key - Origin) << " state " << int(have.meta.state) << " want "
                    << int(want.state) << "; ";
            if (have.meta.firstId != want.firstId || have.meta.lastId != want.lastId)
                out << "hour " << (key - Origin) << " extent " << have.meta.firstId << "-" << have.meta.lastId << "; ";
            if (have.meta.groups != want.groups.size()) {
                out << "hour " << (key - Origin) << " has " << have.meta.groups << " groups, want "
                    << want.groups.size() << "; ";
                continue;
            }
            for (size_t i = 0; i < have.groups.size(); ++i)
                if (!(have.groups[i] == want.groups[have.first + i])) {
                    out << "hour " << (key - Origin) << " group " << have.first + i << " differs; ";
                    break;
                }
        }
        for (const auto& [key, have] : view)
            if (!expected.contains(key)) out << "hour " << (key - Origin) << " should be gone; ";
        return out.str();
    }
    // The evidence cannot change while waiting, so it is reduced once.
    bool settles() {
        const auto expected = reduce(ev, clockHour);
        return until([&] { return last && diff(expected).empty(); });
    }
    // Every requested id sits inside a group the consumer actually holds.
    bool holds(Range ids) const {
        for (auto id = ids.first; id <= ids.last; ++id) {
            bool found = false;
            for (const auto& [key, hour] : view) {
                const auto g = std::partition_point(hour.groups.begin(), hour.groups.end(),
                                                    [id](const Group& x) { return x.lastId < id; });
                if (g != hour.groups.end() && g->firstId <= id) found = true;
            }
            if (!found) return false;
        }
        return true;
    }

    size_t groupsAt(int64_t hour) const {
        const auto it = view.find(Origin + hour);
        return it == view.end() ? 0 : it->second.groups.size();
    }
    HourState stateAt(int64_t hour) const { return view.at(Origin + hour).meta.state; }

    void clockTo(int64_t ms) {
        utc = Origin + ms;
        clockHour = std::max(clockHour, hourOf(utc));
    }
    void hourWake() {
        LiveExecutionFeedTest::hour(*feed);
        QCoreApplication::processEvents();
    }
    void advance(int64_t ms) {
        steady += ms;
        LiveExecutionFeedTest::tick(*feed);
        QCoreApplication::processEvents();
    }
    bool requested(size_t n) {
        return until([&] { return source->requests.size() >= n; }) && source->requests.size() == n;
    }
    bool history(History state) {
        return until([&] { return last && last->status.history == state; });
    }
    void open(quint64 generation = 1) {
        clockHour = std::max(clockHour, hourOf(utc));
        emit source->connectionStatusChanged(true);
        ASSERT_TRUE(feed->confirmBtcLease(generation, OneBtc));
    }
    void reselect(quint64 generation) {
        ev.cover.clear(); // proof belongs to one generation
        ASSERT_TRUE(feed->retune(generation, OneBtc));
    }
    void live(const Fill& f) {
        sent.try_emplace(f.id, f);
        ev.admit(f);
        ev.liveTop = std::max(ev.liveTop.value_or(0), f.id);
        emit source->tradeReceived(trade(f));
    }
    void answer(const Request& request, std::vector<Fill> rows = {}, std::string status = "complete",
                std::optional<Window> covered = {}) {
        auto page = request.page(status);
        if (covered) {
            page.coveredFromMs = covered->from;
            page.coveredToMs = covered->to;
        }
        std::stable_sort(rows.begin(), rows.end(), [](const Fill& a, const Fill& b) { return a.ms < b.ms; });
        for (const auto& f : rows) {
            page.rows.push_back(wire(f));
            sent.try_emplace(f.id, f);
            ev.admit(f);
        }
        if ((status == "complete" || status == "partial") && page.coveredFromMs < page.coveredToMs)
            ev.cover.push_back({page.coveredFromMs, page.coveredToMs});
        source->respond(std::move(page));
    }
    // The next request must be exactly this window. Then answer it.
    void reply(Window expected, std::vector<Fill> rows = {}, std::string status = "complete",
               std::optional<Window> covered = {}) {
        ASSERT_TRUE(requested(answered + 1)) << "requests: " << source->requests.size();
        EXPECT_EQ(source->requests.back().window, expected)
            << (source->requests.back().window.from - Origin) << ".." << (source->requests.back().window.to - Origin);
        answer(source->requests.back(), std::move(rows), std::move(status), covered);
        ++answered;
    }
    bool idle() {
        return until([&] { return LiveExecutionFeedTest::probe(*feed).idle; });
    }
    // Nothing is issued, queued or waiting once the worker has drained.
    void quiet(int64_t ms = Feed::TimeoutMs) {
        const auto count = source->requests.size();
        ASSERT_TRUE(idle());
        advance(ms);
        ASSERT_TRUE(idle());
        QCoreApplication::processEvents();
        EXPECT_EQ(source->requests.size(), count) << "an unexpected request was issued";
        EXPECT_FALSE(LiveExecutionFeedTest::probe(*feed).requestWakeMs) << "a request is still queued";
    }

    // The worked examples' first state: a closed 1.15 BTC group on 500 and 501
    // and a forming 0.2 BTC tail on 502, five milliseconds before the hour.
    static constexpr Fill F499 = at(499, -8, 2'000'000, 9'999'900), F500 = at(500, 0, 60'000'000, 10'000'000),
        F501 = at(501, 2, 55'000'000, 10'000'150), F502 = at(502, 3'599'995, 20'000'000, 9'999'800),
        F503 = at(503, 3'600'002, 130'000'000, 10'000'200), F504 = at(504, 3'599'999, 40'000'000, 10'000'300),
        F505 = at(505, 3'603'100, 20'000'000, 9'999'980), F506 = at(506, 7'200'001, 120'000'000, 10'000'090);
    void before() {
        open();
        live(F502);
        ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'996), {F500, F501, F502}));
        ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {F499}));
        ASSERT_NO_FATAL_FAILURE(reply(W(-2 * Hour, -Hour)));
        ASSERT_NO_FATAL_FAILURE(reply(W(-3 * Hour, -2 * Hour)));
        ASSERT_TRUE(history(History::Ready));
        ASSERT_TRUE(settles()) << diff();
        ASSERT_EQ(groupsAt(0), 2u);
    }
    // ... then the new hour's first fill, proved by a bridge in two parts.
    void revealed() {
        ASSERT_NO_FATAL_FAILURE(before());
        clockTo(3'600'004);
        hourWake();
        live(F503);
        ASSERT_TRUE(settles()) << diff();
        advance(250);
        ASSERT_NO_FATAL_FAILURE(reply(W(3'599'996, 3'600'003), {F503}, "partial", W(3'599'996, 3'600'002)));
        ASSERT_TRUE(until([&] { return last->status.pageStatus == "partial"; }));
        advance(250);
        ASSERT_NO_FATAL_FAILURE(reply(W(3'600'002, 3'600'003), {F503}));
        ASSERT_TRUE(settles()) << diff();
        ASSERT_EQ(groupsAt(Hour), 1u);
    }
};

TEST_F(LiveVolume, TypedSelectionUsesTheSameTapAndStartsAtTheExchangeHour) {
    EXPECT_FALSE(feed->confirmBtcLease(1, OneBtc));
    emit source->connectionStatusChanged(true);
    emit source->subscriptionAcknowledged("BTC-USD");
    emit source->tradeReceived(trade(at(7, 3'599'990, 1'000))); // before confirmation: never admitted
    for (const auto bad : {Feed::Selection{Feed::Mode::Volume, 0, Btc / 2}, Feed::Selection{Feed::Mode::Volume, 0, 0},
                           Feed::Selection{Feed::Mode::Volume, 10, Btc}, Feed::Selection{Feed::Mode::Ticks, 0, 0},
                           Feed::Selection{Feed::Mode::Ticks, 10, Btc}, Feed::Selection{Feed::Mode(7), 0, Btc}})
        EXPECT_FALSE(feed->confirmBtcLease(1, bad));
    EXPECT_FALSE(LiveExecutionFeedTest::probe(*feed).hourWakeMs);
    advance(Feed::TimeoutMs);
    EXPECT_TRUE(source->requests.empty());
    clockHour = hourOf(utc);
    ASSERT_TRUE(feed->confirmBtcLease(1, OneBtc));
    EXPECT_EQ(LiveExecutionFeedTest::probe(*feed).hourWakeMs, 1);
    live(F502); // the tap is already installed, ahead of the first request
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'996), {F500, F501, F502}));
    ASSERT_TRUE(until([&] { return last && last->status.stream == Stream::Live; }));
    EXPECT_EQ(last->status.retained, 3u);
    EXPECT_EQ(last->generation, 1u);
    EXPECT_EQ(last->volume.hourMs, Origin);
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(0), HourState::Unproved); // rows and a green status are not an origin
    EXPECT_EQ(last->volume.groups, 0u);
    EXPECT_EQ(last->volume.coverage, (std::vector<Window>{W(0, 3'599'996)}));
    EXPECT_FALSE(feed->retune(1, OneBtc));
    EXPECT_FALSE(feed->retune(2, Feed::Selection{Feed::Mode::Volume, 0, 2 * Btc}));
    EXPECT_EQ(tickUpdates, 0u);
}

TEST_F(LiveVolume, QuietChangeOfHourWithdrawsTheTailAndOnlyEvidenceCloses) {
    ASSERT_NO_FATAL_FAILURE(before());
    EXPECT_EQ(source->requests.size(), 4u);
    EXPECT_EQ(view.at(Origin).groups[0].satoshis, 115'000'000);
    EXPECT_EQ(view.at(Origin).groups[1].state, GroupState::Forming);
    EXPECT_EQ(last->volume.liveEdge, 502u);
    EXPECT_EQ(stateAt(-Hour), HourState::Unproved);
    // No request is outstanding. The production path armed the wake itself.
    auto probe = LiveExecutionFeedTest::probe(*feed);
    EXPECT_FALSE(probe.requestWakeMs);
    ASSERT_EQ(probe.hourWakeMs, 1);
    const auto kept = last;
    const auto copy = *last;

    // Into the hour with no row and no reply.
    const auto publications = log.size();
    clockTo(3'600'000);
    hourWake();
    ASSERT_TRUE(settles()) << diff();
    ASSERT_EQ(log.size(), publications + 1);
    EXPECT_EQ(groupsAt(0), 1u);
    EXPECT_EQ(stateAt(0), HourState::Broken);
    EXPECT_EQ(view.at(Origin).meta.verifiedThrough, 502u); // the tail waits for a witness, nothing is missing
    ASSERT_EQ(last->hours.size(), 1u);
    EXPECT_TRUE(last->hours[0].groups.empty()); // evidence only: no price travels
    EXPECT_EQ(last->hours[0].fromIndex, 1u);
    EXPECT_FALSE(last->volume.liveEdge);
    EXPECT_EQ(last->volume.hourMs, Origin + Hour);
    EXPECT_EQ(last->status.retained, 4u);
    EXPECT_EQ(LiveExecutionFeedTest::probe(*feed).hourWakeMs, Hour);
    // Repeated and delayed wakes, a clock that jumps back, and the request
    // clock change nothing and request nothing.
    for (int i = 0; i < 3; ++i) hourWake();
    utc = Origin + 3'599'999;
    hourWake();
    ASSERT_TRUE(idle());
    live(F502); // the same row again, with the clock back in its hour
    ASSERT_TRUE(idle());
    utc = Origin + 3'600'000;
    hourWake();
    quiet();
    EXPECT_EQ(log.size(), publications + 1);
    EXPECT_EQ(groupsAt(0), 1u);

    // The new hour's first fill, live only. No price until both sides are attested.
    clockTo(3'600'004);
    live(F503);
    ASSERT_TRUE(until([&] { return last->status.retained == 5; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(Hour), HourState::Unproved);
    EXPECT_EQ(view.at(Origin + Hour).meta.guardMs, F502.ms);
    EXPECT_EQ(last->volume.groups, 1u);
    EXPECT_EQ(source->requests.size(), 4u);
    advance(249);
    EXPECT_EQ(source->requests.size(), 4u);
    advance(1);
    // Coverage that ends at the fill's millisecond excludes it.
    ASSERT_NO_FATAL_FAILURE(reply(W(3'599'996, 3'600'003), {F503}, "partial", W(3'599'996, 3'600'002)));
    ASSERT_TRUE(until([&] { return last->status.pageStatus == "partial"; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 1u);
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(3'600'002, 3'600'003), {F503}));
    ASSERT_TRUE(settles()) << diff();
    ASSERT_EQ(groupsAt(0), 2u);
    EXPECT_EQ(view.at(Origin).groups[1].state, GroupState::Short);
    EXPECT_EQ(view.at(Origin).groups[1].satoshis, 20'000'000);
    EXPECT_EQ(stateAt(0), HourState::Complete);
    ASSERT_EQ(groupsAt(Hour), 1u);
    EXPECT_EQ(view.at(Origin + Hour).groups[0].satoshis, 130'000'000);
    EXPECT_EQ(stateAt(Hour), HourState::Live);

    // A late fill of the earlier hour above the later hour's first id.
    live(F504);
    ASSERT_TRUE(until([&] { return last->volume.groups == 0; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(0), HourState::Withdrawn);
    EXPECT_EQ(stateAt(Hour), HourState::Withdrawn);
    EXPECT_FALSE(last->volume.liveEdge);

    // An independent later boundary recovers on its own.
    clockTo(7'200'002);
    hourWake();
    live(F505);
    live(F506);
    ASSERT_TRUE(until([&] { return last->status.retained == 8; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 0u);
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(3'603'100, 7'200'002), {F505, F506}));
    ASSERT_TRUE(settles()) << diff();
    ASSERT_EQ(groupsAt(2 * Hour), 1u);
    EXPECT_EQ(view.at(Origin + 2 * Hour).groups[0].satoshis, 120'000'000);
    EXPECT_EQ(stateAt(0), HourState::Withdrawn);
    EXPECT_EQ(stateAt(Hour), HourState::Withdrawn);
    quiet();
    EXPECT_EQ(source->requests.size(), 7u);
    EXPECT_EQ(*kept, copy); // an update a consumer kept is never touched
    EXPECT_EQ(tickUpdates, 0u);
}

TEST_F(LiveVolume, TheArmedWakeFiresOnItsOwn) {
    utc = Origin + 3'599'960;
    open();
    const auto tail = at(502, 3'599'950, 20'000'000);
    live(tail);
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'951), {F500, F501, tail}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {F499}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-2 * Hour, -Hour)));
    ASSERT_NO_FATAL_FAILURE(reply(W(-3 * Hour, -2 * Hour)));
    ASSERT_TRUE(history(History::Ready));
    ASSERT_TRUE(settles()) << diff();
    ASSERT_EQ(groupsAt(0), 2u);
    // Every reply has been applied and nothing is in flight, so no batch that
    // is already on its way can carry the new hour.
    ASSERT_TRUE(idle());
    QCoreApplication::processEvents();
    ASSERT_TRUE(idle());
    EXPECT_EQ(LiveExecutionFeedTest::probe(*feed).hourWakeMs, 40);
    const auto publications = log.size();
    clockTo(3'600'000); // nothing else: the feed's own timer delivers it
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(log.size(), publications + 1);
    EXPECT_EQ(groupsAt(0), 1u);
    EXPECT_EQ(source->requests.size(), 4u);
}

TEST_F(LiveVolume, OnlyAnEligibleIntervalIsProofAndABridgeCanPriceWithoutARow) {
    open();
    live(F502);
    ASSERT_TRUE(requested(1));
    // Correct rows, building status: observations without any proof.
    answer(source->requests.back(), {F500, F501, F502}, "building");
    ++answered;
    ASSERT_TRUE(history(History::Building));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->status.stream, Stream::Live);
    EXPECT_TRUE(last->volume.coverage.empty());
    EXPECT_EQ(last->status.coverage, W(0, 3'599'996)); // the last-page diagnostic is not the proof
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'996), {F500, F501, F502}));
    // The guard arrives to the left of the interval the reply attests.
    ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {F499}, "partial", W(-2, 0)));
    ASSERT_TRUE(until([&] { return last->status.retained == 4; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 0u);
    EXPECT_EQ(view.at(Origin).meta.guardMs, F499.ms);
    advance(250);
    // Two eligible intervals around one uncovered millisecond.
    ASSERT_NO_FATAL_FAILURE(reply(W(-8, -2), {F499}, "partial", W(-8, -3)));
    ASSERT_TRUE(until([&] { return last->volume.coverage.size() == 2; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.coverage, (std::vector<Window>{W(-8, -3), W(-2, 3'599'996)}));
    EXPECT_EQ(last->volume.groups, 0u);
    advance(250);
    ASSERT_TRUE(requested(5));
    const auto hole = source->requests.back();
    EXPECT_EQ(hole.window, W(-3, -2));
    const auto retained = last->status.retained;

    // None of these supplies the missing millisecond.
    live(F502);
    source->respond(Request{hole.id + 1'000'000, hole.window}.page()); // another request's reply
    source->respond(hole.page("refused", "busy"));
    ASSERT_TRUE(history(History::Busy));
    advance(250);
    ASSERT_TRUE(requested(6));
    auto malformed = source->requests.back().page();
    malformed.rows.push_back(wire(at(498, -3, 1'000)));
    malformed.rows.back().id = "0498";
    source->respond(std::move(malformed));
    ASSERT_TRUE(until([&] { return last->status.rejected == 1; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 0u);
    EXPECT_EQ(last->volume.coverage.size(), 2u);
    advance(999);
    EXPECT_EQ(source->requests.size(), 6u);
    advance(1);
    answered = 6;
    // An empty reply with a real interval: coverage only, no row changes.
    ASSERT_NO_FATAL_FAILURE(reply(W(-3, -2)));
    ASSERT_TRUE(until([&] { return last->volume.groups == 2; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->status.retained, retained);
    ASSERT_EQ(groupsAt(0), 2u);
    EXPECT_EQ(view.at(Origin).groups[1].state, GroupState::Forming);
    ASSERT_NO_FATAL_FAILURE(reply(W(-8 - Hour, -8)));
    ASSERT_NO_FATAL_FAILURE(reply(W(-8 - 2 * Hour, -8 - Hour)));
    ASSERT_TRUE(history(History::Partial));
    quiet();
    EXPECT_EQ(source->requests.size(), 9u);
}

TEST_F(LiveVolume, AHoleStopsThePrefixAndItsRepairRestoresBothGroupsAtOnce) {
    open();
    live(F502);
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'996), {F500, F502}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {F499}));
    ASSERT_TRUE(until([&] { return last->status.retained == 3; }));
    ASSERT_TRUE(settles()) << diff();
    // 500 is proved, 501 is absent: no guessed threshold and no tail.
    EXPECT_EQ(stateAt(0), HourState::Broken);
    EXPECT_EQ(view.at(Origin).meta.verifiedThrough, 500u);
    EXPECT_EQ(last->volume.groups, 0u);
    ASSERT_NO_FATAL_FAILURE(reply(W(-2 * Hour, -Hour)));
    ASSERT_NO_FATAL_FAILURE(reply(W(-3 * Hour, -2 * Hour)));
    ASSERT_TRUE(until([&] { return last->status.requests == 4; }));
    // An append above the hole changes nothing that is shown.
    const auto more = at(503, 3'599'997, 10'000'000, 10'000'400);
    live(more);
    ASSERT_TRUE(until([&] { return last->status.retained == 4; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 0u);
    advance(250);
    const auto publications = log.size();
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'996), {F500, F501, F502}));
    ASSERT_TRUE(until([&] { return log.size() > publications; }));
    // One update: the threshold group and the forming tail together.
    const auto& repaired = *log[publications];
    ASSERT_EQ(repaired.hours.size(), 1u);
    EXPECT_EQ(repaired.hours[0].groups.size(), 2u);
    EXPECT_EQ(repaired.hours[0].hour.state, HourState::Live);
    ASSERT_TRUE(settles()) << diff();
    ASSERT_EQ(groupsAt(0), 2u);
    EXPECT_EQ(view.at(Origin).groups[1].satoshis, 30'000'000);
    EXPECT_EQ(view.at(Origin).groups[1].lastId, 503u);
    quiet();
    EXPECT_EQ(source->requests.size(), 5u);
}

TEST_F(LiveVolume, BothSidesOfUtcMidnightAndAnEqualTimeSeam) {
    utc = Origin + 600'000;
    const auto g300 = at(300, -Hour - 5'000, 1'000'000), g301 = at(301, -3'000'000, 70'000'000, 9'990'000),
        g302 = at(302, -2'400'000, 60'000'000, 9'995'000), g303 = at(303, -1, 20'000'000, 9'998'000),
        g304 = at(304, 0, 100'000'000, 10'001'000), g305 = at(305, 300'000, 30'000'000, 10'002'000);
    open();
    live(g305);
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 300'001), {g304, g305}));
    // The guard and the first fill sit on either side of the page seam, one
    // millisecond apart, on different days.
    ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {g301, g302, g303}));
    ASSERT_TRUE(until([&] { return last->volume.groups == 2; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(-Hour), HourState::Unproved);
    ASSERT_NO_FATAL_FAILURE(reply(W(-2 * Hour, -Hour), {g300}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-3 * Hour, -2 * Hour)));
    ASSERT_NO_FATAL_FAILURE(reply(W(-4 * Hour, -3 * Hour)));
    ASSERT_TRUE(history(History::Ready));
    ASSERT_TRUE(settles()) << diff();
    ASSERT_EQ(groupsAt(-Hour), 2u);
    EXPECT_EQ(stateAt(-Hour), HourState::Complete);
    EXPECT_EQ(view.at(Origin - Hour).groups[0].satoshis, 130'000'000);
    EXPECT_EQ(view.at(Origin - Hour).groups[1].state, GroupState::Short);
    ASSERT_EQ(groupsAt(0), 2u);
    EXPECT_EQ(view.at(Origin).groups[0].satoshis, Btc); // exactly the threshold: closed, no short bar
    EXPECT_EQ(view.at(Origin).groups[1].state, GroupState::Forming);
    EXPECT_EQ(stateAt(0), HourState::Live);
}

TEST_F(LiveVolume, AQuietCrossingNeedsAdjacentIdsAndContinuousCover) {
    utc = Origin + 2 * Hour + 120'000;
    const auto guard = at(700, 1'200'000, 40'000'000), first = at(701, 2 * Hour + 60'000, 50'000'000);
    open();
    live(first);
    ASSERT_NO_FATAL_FAILURE(reply(W(2 * Hour, 2 * Hour + 60'001), {first}));
    // An empty hour with a real interval is followed towards the exact guard.
    ASSERT_NO_FATAL_FAILURE(reply(W(Hour, 2 * Hour)));
    ASSERT_TRUE(until([&] { return last->status.requests == 3; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 0u);
    ASSERT_NO_FATAL_FAILURE(reply(W(0, Hour), {guard}));
    ASSERT_TRUE(until([&] { return last->volume.groups == 1; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(2 * Hour), HourState::Live);
    EXPECT_EQ(view.at(Origin + 2 * Hour).meta.guardMs, guard.ms);
    EXPECT_FALSE(view.contains(Origin + Hour)); // the quiet hour is missing, not an empty candle
    EXPECT_EQ(stateAt(0), HourState::Unproved);
    ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0)));
    ASSERT_NO_FATAL_FAILURE(reply(W(-2 * Hour, -Hour)));
    ASSERT_TRUE(history(History::Ready));
    quiet();
}

TEST_F(LiveVolume, AnEmptyResultIsNotCoverageAndALaterBoundaryRecovers) {
    utc = Origin + 2 * Hour + 120'000;
    const auto first = at(701, 2 * Hour + 60'000, 50'000'000);
    open();
    live(first);
    ASSERT_NO_FATAL_FAILURE(reply(W(2 * Hour, 2 * Hour + 60'001), {first}));
    // The same quiet hour, but the reply attests no interval at all.
    ASSERT_NO_FATAL_FAILURE(reply(W(Hour, 2 * Hour), {}, "partial", W(Hour, Hour)));
    ASSERT_TRUE(history(History::Partial));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.coverage, (std::vector<Window>{W(2 * Hour, 2 * Hour + 60'001)}));
    EXPECT_EQ(last->volume.groups, 0u);
    EXPECT_EQ(stateAt(2 * Hour), HourState::Unproved);
    quiet(10 * Feed::TimeoutMs); // an absent range is not asked for again and again
    EXPECT_EQ(source->requests.size(), 2u);

    // The next hour is witnessed on its own and is priced. The earlier hour stays unpriced.
    clockTo(3 * Hour + 2'000);
    hourWake();
    const auto next = at(702, 3 * Hour + 1'000, 30'000'000);
    live(next);
    ASSERT_TRUE(until([&] { return last->status.retained == 2; }));
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(2 * Hour + 60'001, 3 * Hour + 1'001), {next}));
    ASSERT_TRUE(until([&] { return last->volume.groups == 1; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(3 * Hour), HourState::Live);
    EXPECT_EQ(stateAt(2 * Hour), HourState::Unproved);
    quiet();
    EXPECT_EQ(source->requests.size(), 3u);
}

TEST_F(LiveVolume, TheGuardIsPricedAsSoonAsItsHalfArrives) {
    open();
    live(F502);
    ASSERT_TRUE(requested(1));
    source->respond(source->requests.back().page("refused", "busy"));
    ASSERT_TRUE(history(History::Busy));
    advance(249);
    EXPECT_EQ(source->requests.size(), 1u);
    advance(1);
    ASSERT_TRUE(requested(2));
    EXPECT_EQ(source->requests.back().window, W(0, 3'599'996));
    source->respond(source->requests.back().page("refused", std::string(TooMany)));
    answered = 2;
    // Newest half first: it joins the live row and attests its own interval only.
    ASSERT_NO_FATAL_FAILURE(reply(W(1'799'998, 3'599'996), {F502}));
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 1'799'998), {F500, F501}));
    ASSERT_TRUE(requested(5));
    EXPECT_EQ(source->requests.back().window, W(-Hour, 0));
    source->respond(source->requests.back().page("refused", std::string(TooMany)));
    answered = 5;
    ASSERT_NO_FATAL_FAILURE(reply(W(-Hour / 2, 0), {F499}));
    // Priced while the older half is still outstanding.
    ASSERT_TRUE(until([&] { return last->volume.groups == 2; }));
    ASSERT_TRUE(settles()) << diff();
    ASSERT_TRUE(requested(7));
    EXPECT_EQ(source->requests.back().window, W(-Hour, -Hour / 2));
    EXPECT_EQ(last->status.history, History::Loading);
    // The demand ends at a refusal and never polls.
    source->respond(source->requests.back().page("refused", "not today"));
    ASSERT_TRUE(history(History::Refused));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(groupsAt(0), 2u);
    quiet(10 * Feed::TimeoutMs);
    clockTo(3'600'000);
    hourWake();
    quiet(10 * Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 7u);
}

TEST_F(LiveVolume, BranchingRefusalsHaveOneBudgetAndAnExhaustedDemandStaysQuiet) {
    open();
    for (unsigned n = 1; n <= Feed::MaxRequests; ++n) {
        ASSERT_TRUE(requested(n));
        const auto next = source->requests.back();
        if (next.window.to - next.window.from > 1) source->respond(next.page("refused", std::string(TooMany)));
        else answer(next);
    }
    ASSERT_TRUE(history(History::Exhausted));
    EXPECT_EQ(last->status.requests, Feed::MaxRequests);
    EXPECT_EQ(last->volume.groups, 0u);
    quiet(10 * Feed::TimeoutMs);
    for (int hours = 1; hours <= 3; ++hours) {
        clockTo(3'599'999 + hours * Hour);
        hourWake();
        quiet(Feed::TimeoutMs);
    }
    EXPECT_EQ(source->requests.size(), Feed::MaxRequests);
    EXPECT_EQ(last->status.stream, Stream::Syncing);
}

TEST_F(LiveVolume, ASilentRequestKeepsItsDeadlineAcrossTheHourAndBudgetsSurviveClockJumps) {
    open();
    live(F502);
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'996), {F500, F501, F502}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {F499}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-2 * Hour, -Hour)));
    ASSERT_TRUE(requested(4)); // never answered
    const auto silent = source->requests.back();
    ASSERT_TRUE(settles()) << diff();
    ASSERT_EQ(groupsAt(0), 2u);
    EXPECT_EQ(LiveExecutionFeedTest::probe(*feed).requestWakeMs, Feed::TimeoutMs);

    clockTo(3'600'000);
    hourWake();
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(groupsAt(0), 1u);
    EXPECT_EQ(last->status.history, History::Loading);
    // Five hours of wall clock are not fifteen seconds of request time.
    advance(Feed::TimeoutMs - 1);
    clockTo(5 * Hour + 10);
    hourWake();
    LiveExecutionFeedTest::tick(*feed);
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    EXPECT_EQ(last->status.history, History::Loading);
    EXPECT_EQ(source->requests.size(), 4u);
    advance(1);
    ASSERT_TRUE(history(History::TimedOut));
    source->respond(silent.page()); // too late
    quiet();

    // The demand has ended. A boundary seen live still gets its own bounded one.
    live(F503);
    ASSERT_TRUE(until([&] { return last->status.retained == 5; }));
    ASSERT_TRUE(settles()) << diff();
    advance(250);
    ASSERT_TRUE(requested(5));
    EXPECT_EQ(source->requests.back().window, W(3'599'996, 3'600'003));
    answer(source->requests.back(), {}, "partial", W(3'599'996, 3'599'996)); // attests nothing
    ASSERT_TRUE(until([&] { return last->status.pageStatus == "partial"; }));
    advance(999);
    EXPECT_EQ(source->requests.size(), 5u);
    advance(1);
    ASSERT_TRUE(requested(6));
    EXPECT_EQ(source->requests.back().window, W(3'599'996, 3'600'003));
    answer(source->requests.back(), {F503}, "building");
    ASSERT_TRUE(history(History::Building));
    advance(250);
    ASSERT_TRUE(requested(7));
    answer(source->requests.back(), {F503}, "partial", W(3'599'996, 3'599'996));
    ASSERT_TRUE(history(History::Partial));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(Hour), HourState::Unproved);
    EXPECT_EQ(last->volume.groups, 1u);
    // Two spent attempts. Neither time, nor clock jumps, nor the same rows
    // again, nor a new selection buys a third.
    quiet(10 * Feed::TimeoutMs);
    for (int hours = 6; hours <= 8; ++hours) {
        clockTo(hours * Hour + 10);
        hourWake();
        live(F503);
        quiet(Feed::TimeoutMs);
    }
    EXPECT_EQ(source->requests.size(), 7u);
    ASSERT_NO_FATAL_FAILURE(reselect(2));
    answered = 7;
    ASSERT_NO_FATAL_FAILURE(reply(W(8 * Hour, 8 * Hour + 10)));
    ASSERT_NO_FATAL_FAILURE(reply(W(7 * Hour, 8 * Hour)));
    ASSERT_TRUE(until([&] { return last->generation == 2 && last->status.history == History::Partial; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 0u);
    quiet(10 * Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 9u);
}

TEST_F(LiveVolume, EveryLiveBoundaryIsItsOwnBoundedDemandInALongSession) {
    ASSERT_NO_FATAL_FAILURE(before());
    auto previous = F502;
    for (int k = 1; k <= 40; ++k) {
        clockTo(k * Hour + 10);
        hourWake();
        const auto first = at(502 + k, k * Hour + 5, 30'000'000, 10'000'000 + k);
        live(first);
        ASSERT_TRUE(until([&] { return last->status.retained == size_t(4 + k); }));
        advance(250);
        ASSERT_NO_FATAL_FAILURE(reply({previous.ms + 1, first.ms + 1}, {first}));
        ASSERT_TRUE(until([&] { return view.contains(first.ms - 5) && stateAt(k * Hour) == HourState::Live; }));
        ASSERT_TRUE(settles()) << diff();
        EXPECT_EQ(stateAt((k - 1) * Hour), HourState::Complete);
        EXPECT_EQ(view.at(Origin + (k - 1) * Hour).groups.back().state, GroupState::Short);
        EXPECT_EQ(last->status.history, History::Ready);
        EXPECT_LE(last->status.requests, 1u);
        previous = first;
    }
    EXPECT_EQ(source->requests.size(), 44u);
    EXPECT_EQ(last->volume.coverage.size(), 1u); // adjacent proof merges: it does not grow by the hour
    EXPECT_EQ(last->volume.hours, 42u);
    quiet();
}

TEST_F(LiveVolume, RolloverWhileTheWorkerIsBusy) {
    ASSERT_NO_FATAL_FAILURE(before());
    bool caught = false;
    for (uint64_t id = 503; id < 703 && !caught; ++id) {
        live(at(id, 3'599'996, 10'000));
        QCoreApplication::processEvents();
        if (!LiveExecutionFeedTest::probe(*feed).busy) continue;
        clockTo(3'600'000);
        LiveExecutionFeedTest::hour(*feed); // no event is processed in between
        caught = true;
    }
    ASSERT_TRUE(caught) << "the worker was never observed in flight";
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(groupsAt(0), 1u);
    EXPECT_EQ(stateAt(0), HourState::Broken);
    EXPECT_EQ(source->requests.size(), 4u);
}

TEST_F(LiveVolume, RetunesThroughTicksKeepOneSlotAndRebuildProof) {
    ASSERT_NO_FATAL_FAILURE(before());
    const auto kept = last;
    const auto copy = *last;
    const auto volumeUpdates = log.size();

    ASSERT_TRUE(feed->retune(2, 10));
    ASSERT_TRUE(until([&] { return ticks && ticks->generation == 2; }));
    EXPECT_TRUE(ticks->reset);
    EXPECT_EQ(ticks->ticks, 10u);
    EXPECT_EQ(ticks->changed.size(), 2u); // ids 499 and 500..502 on the 10T grid
    EXPECT_EQ(ticks->status.retained, 4u);
    EXPECT_FALSE(LiveExecutionFeedTest::probe(*feed).hourWakeMs);
    // The hour passes in tick mode: nothing volume-shaped happens.
    clockTo(3'600'000);
    hourWake();
    ASSERT_TRUE(requested(5));
    answer(source->requests.back());
    ASSERT_TRUE(requested(6));
    answer(source->requests.back());
    ASSERT_TRUE(until([&] { return ticks->status.history == History::Partial; })); // 10T wants ids below 499
    EXPECT_EQ(log.size(), volumeUpdates);

    // Back to volume: rows are read once, proof starts from nothing.
    ASSERT_NO_FATAL_FAILURE(reselect(3));
    ASSERT_TRUE(until([&] { return last->generation == 3; }));
    const auto& fresh = *log[volumeUpdates];
    EXPECT_TRUE(fresh.reset);
    EXPECT_EQ(fresh.work.seeded, 4u);
    EXPECT_TRUE(fresh.volume.coverage.empty());
    EXPECT_EQ(fresh.volume.groups, 0u);
    EXPECT_EQ(fresh.hours.size(), 2u);
    EXPECT_FALSE(fresh.status.coverage);
    answered = 6;
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'600'000), {F500, F501, F502}));
    // The retained guard is known, so only its unattested interval is asked for.
    ASSERT_TRUE(until([&] { return last->volume.coverage.size() == 1; }));
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(-8, 0), {F499}));
    ASSERT_TRUE(until([&] { return last->volume.groups == 1; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(0), HourState::Broken); // the clock passed the hour: no forming tail comes back
    ASSERT_NO_FATAL_FAILURE(reply(W(-8 - Hour, -8)));
    ASSERT_TRUE(requested(10));
    const auto pending = source->requests.back(); // left unanswered

    // Rapid retunes while that request drains. One slot, one id, no new request.
    const auto tickUpdatesBefore = tickUpdates;
    ASSERT_TRUE(feed->retune(4, 100));
    ASSERT_TRUE(feed->retune(5, 1000));
    ASSERT_NO_FATAL_FAILURE(reselect(6));
    ASSERT_TRUE(until([&] { return last->generation == 6; }));
    EXPECT_TRUE(last->reset);
    EXPECT_EQ(last->volume.groups, 0u);
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    EXPECT_EQ(source->requests.size(), 10u);
    EXPECT_LE(tickUpdates - tickUpdatesBefore, 2u);
    // Its late reply, full of plausible rows and cover, reaches nobody.
    auto stale = pending.page();
    stale.rows.push_back(wire(at(400, -Hour - 1'000, 90'000'000)));
    source->respond(std::move(stale));
    ASSERT_TRUE(requested(11));
    EXPECT_NE(source->requests.back().id, pending.id);
    EXPECT_EQ(last->status.retained, 4u);
    EXPECT_TRUE(last->volume.coverage.empty());
    answered = 10;
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'600'000), {F500, F501, F502}));
    ASSERT_TRUE(until([&] { return last->volume.coverage.size() == 1; }));
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(-8, 0), {F499}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-8 - Hour, -8)));
    ASSERT_NO_FATAL_FAILURE(reply(W(-8 - 2 * Hour, -8 - Hour)));
    ASSERT_TRUE(until([&] { return last->status.history == History::Ready; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(groupsAt(0), 1u);
    EXPECT_LE(last->volume.coverage.size(), 1u); // proof does not pile up across selections
    EXPECT_EQ(*kept, copy);
    quiet();
}

TEST_F(LiveVolume, ATimeoutAnHourAndARetuneAtOnce) {
    open();
    live(F502);
    ASSERT_TRUE(requested(1));
    const auto first = source->requests.back(); // silent
    ASSERT_TRUE(until([&] { return last && last->status.history == History::Loading; }));
    const auto volumeUpdates = log.size();
    // All three become due together. The retune is seen first.
    steady += Feed::TimeoutMs;
    clockTo(3'600'000);
    ASSERT_TRUE(feed->retune(2, 10));
    LiveExecutionFeedTest::hour(*feed);
    LiveExecutionFeedTest::tick(*feed);
    ASSERT_TRUE(until([&] { return ticks && ticks->generation == 2; }));
    ASSERT_TRUE(requested(2));
    EXPECT_NE(source->requests.back().id, first.id);
    EXPECT_EQ(source->requests.back().window, W(3'599'996 - 180'000, 3'599'996)); // the tick demand's own window
    EXPECT_EQ(log.size(), volumeUpdates); // the retired volume selection published nothing more
    EXPECT_FALSE(LiveExecutionFeedTest::probe(*feed).hourWakeMs);
    source->respond(first.page());

    // And the other order: both wakes are delivered, then the retune.
    const auto second = source->requests.back(); // silent as well
    steady += Feed::TimeoutMs;
    clockTo(7'200'000);
    LiveExecutionFeedTest::hour(*feed);
    LiveExecutionFeedTest::tick(*feed);
    ASSERT_NO_FATAL_FAILURE(reselect(3));
    ASSERT_TRUE(until([&] { return last->generation == 3; }));
    EXPECT_TRUE(last->reset);
    ASSERT_TRUE(requested(3));
    EXPECT_NE(source->requests.back().id, second.id);
    EXPECT_EQ(LiveExecutionFeedTest::probe(*feed).hourWakeMs, Hour);
    EXPECT_EQ(LiveExecutionFeedTest::probe(*feed).requestWakeMs, Feed::TimeoutMs);
    EXPECT_EQ(last->volume.hourMs, Origin + 2 * Hour);
    EXPECT_EQ(last->volume.groups, 0u);
}

TEST_F(LiveVolume, RestartNeedsNewProofAndEveryRetirementIsVisible) {
    ASSERT_NO_FATAL_FAILURE(before());
    const auto old = source->requests.front();
    feed->stop();
    EXPECT_EQ(last->status.stream, Stream::Stopped);
    EXPECT_TRUE(last->reset);
    EXPECT_TRUE(view.empty());
    EXPECT_FALSE(LiveExecutionFeedTest::probe(*feed).hourWakeMs);
    // Acknowledgements and a socket coming up reselect nothing.
    emit source->subscriptionAcknowledged("BTC-USD");
    emit source->connectionStatusChanged(true);
    emit source->tradeReceived(trade(F502));
    clockTo(3'600'000);
    hourWake();
    quiet();
    EXPECT_FALSE(feed->retune(2, OneBtc));
    utc = Origin + 3'599'999;
    clockHour = Origin;

    ev = {};
    ASSERT_TRUE(feed->confirmBtcLease(2, OneBtc));
    live(F502);
    ASSERT_TRUE(requested(5));
    ASSERT_EQ(source->requests.back().window, old.window);
    // The previous lease's reply for the very same window proves nothing here.
    auto replay = old.page();
    for (const auto& f : {F500, F501, F502}) replay.rows.push_back(wire(f));
    source->respond(std::move(replay));
    emit source->tradeHistoryFailed(old.id, "late");
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    EXPECT_EQ(last->status.retained, 0u);
    EXPECT_TRUE(view.empty());
    // New rows alone are not proof either.
    answer(source->requests.back(), {F500, F501, F502}, "building");
    ASSERT_TRUE(history(History::Building));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 0u);
    advance(250);
    answered = 5;
    ASSERT_NO_FATAL_FAILURE(reply(old.window, {F500, F501, F502}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {F499}));
    ASSERT_TRUE(until([&] { return last->volume.groups == 2; }));
    ASSERT_TRUE(settles()) << diff();

    emit source->connectionStatusChanged(false);
    EXPECT_EQ(last->status.stream, Stream::Disconnected);
    EXPECT_TRUE(last->reset);
    EXPECT_TRUE(view.empty());
    EXPECT_FALSE(feed->confirmBtcLease(3, OneBtc));
    emit source->connectionStatusChanged(true);
    ASSERT_TRUE(feed->confirmBtcLease(3, OneBtc));
    feed->revokeLease();
    EXPECT_EQ(last->status.stream, Stream::Revoked);
    ASSERT_TRUE(feed->confirmBtcLease(4, OneBtc));
    emit source->subscriptionRefused("BTC-USD", 1, "limit");
    EXPECT_EQ(last->status.stream, Stream::Revoked);
    EXPECT_EQ(last->generation, 4u);
    ASSERT_TRUE(feed->confirmBtcLease(5, OneBtc));
    feed->sequenceDiscontinuity();
    EXPECT_EQ(last->status.problem, Problem::Discontinuity);
    EXPECT_EQ(last->status.stream, Stream::Unavailable);
    ASSERT_TRUE(feed->confirmBtcLease(6, OneBtc));
    for (size_t i = 0; i <= Feed::MaxBatch; ++i) emit source->tradeReceived(trade(at(1'000 + i, 3'599'990, 1'000)));
    EXPECT_EQ(last->status.problem, Problem::Pressure);
    EXPECT_EQ(last->generation, 6u);
    EXPECT_TRUE(last->reset);
    ASSERT_TRUE(feed->confirmBtcLease(7, OneBtc));
    source.reset();
    EXPECT_EQ(last->status.problem, Problem::SourceLost);
    EXPECT_EQ(last->generation, 7u);
    EXPECT_FALSE(feed->retune(8, OneBtc));
    EXPECT_EQ(tickUpdates, 0u);
}

TEST_F(LiveVolume, MismatchedOverlapsRetireTheSelectionWithoutAnEdge) {
    open();
    live(F502);
    auto disagreeing = F502;
    disagreeing.cents += 1;
    ASSERT_TRUE(requested(1));
    auto page = source->requests.back().page();
    for (const auto& f : {F500, F501, disagreeing}) page.rows.push_back(wire(f));
    source->respond(std::move(page));
    ASSERT_TRUE(until([&] { return last && last->status.problem == Problem::ConflictingOverlap; }));
    EXPECT_EQ(last->status.stream, Stream::Unavailable);
    EXPECT_FALSE(last->volume.liveEdge);
    EXPECT_EQ(last->volume.groups, 0u);
    EXPECT_FALSE(feed->retune(2, OneBtc));
    quiet();

    // A live row that no history page ever confirms is never spliced in.
    ASSERT_TRUE(feed->confirmBtcLease(3, OneBtc));
    ev = {};
    emit source->tradeReceived(trade(F502));
    ASSERT_TRUE(requested(2));
    answer(source->requests.back(), {F500, F501});
    for (const int delay : {250, 1000}) {
        ASSERT_TRUE(until([&] { return last->generation == 3 && last->status.requests == (delay == 250 ? 2u : 3u); }));
        advance(delay);
        ASSERT_TRUE(requested(delay == 250 ? 3 : 4));
        EXPECT_EQ(source->requests.back().window, W(3'599'995, 3'599'996));
        answer(source->requests.back());
    }
    ASSERT_TRUE(until([&] { return last->status.problem == Problem::NoOverlap; }));
    EXPECT_EQ(last->status.stream, Stream::Unavailable);
    EXPECT_EQ(last->status.retained, 2u);
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 0u);
    quiet();
}

TEST_F(LiveVolume, ADisputedGuardWithdrawsItsHourAndLeavesTheNext) {
    ASSERT_NO_FATAL_FAILURE(revealed());
    ASSERT_EQ(groupsAt(0), 2u);
    auto other = F499;
    other.satoshis = 1'000'000;
    live(other); // a second, disagreeing copy
    ASSERT_TRUE(until([&] { return last->volume.groups == 1; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(0), HourState::Unproved);
    EXPECT_FALSE(view.at(Origin).meta.guardMs);
    EXPECT_FALSE(view.contains(Origin - Hour)); // its only fill is disputed: the hour is gone
    EXPECT_GE(removals, 1u);
    EXPECT_EQ(stateAt(Hour), HourState::Live);
    EXPECT_EQ(last->status.retained, 5u);
    EXPECT_TRUE(last->status.uncertain);
    quiet();
}

TEST_F(LiveVolume, LostProofLeavesVisibleRowsUnpricedUntilItIsRebuilt) {
    ASSERT_NO_FATAL_FAILURE(revealed());
    const auto requests = source->requests.size();
    ASSERT_NO_FATAL_FAILURE(reselect(2));
    ASSERT_TRUE(until([&] { return last->generation == 2; }));
    ASSERT_TRUE(settles()) << diff();
    // Every row is still held and the stream is live. Nothing is priced.
    EXPECT_EQ(last->status.retained, 5u);
    EXPECT_EQ(last->volume.groups, 0u);
    EXPECT_EQ(stateAt(0), HourState::Unproved);
    EXPECT_EQ(stateAt(Hour), HourState::Unproved);
    answered = requests;
    ASSERT_NO_FATAL_FAILURE(reply(W(3'600'000, 3'600'004), {F503}));
    ASSERT_TRUE(until([&] { return last->volume.coverage.size() == 1; }));
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(3'599'995, 3'600'000), {F502}));
    ASSERT_TRUE(until([&] { return last->volume.groups == 1; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(Hour), HourState::Live);
    EXPECT_EQ(stateAt(0), HourState::Unproved);
    // The earlier origin's interval is refused. Its rows stay visible and unpriced.
    advance(250);
    ASSERT_TRUE(requested(requests + 3));
    EXPECT_EQ(source->requests.back().window, W(-8, 1));
    source->respond(source->requests.back().page("refused", "unavailable"));
    ASSERT_TRUE(history(History::Refused));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 1u);
    EXPECT_EQ(view.at(Origin).meta.guardMs, F499.ms);
    quiet(10 * Feed::TimeoutMs);
}

struct Shifted : LiveVolume {
    // The same fills 500 ids higher, so that the guard has a block of its own.
    static constexpr Fill S999 = at(999, -8, 2'000'000, 9'999'900), S1000 = at(1000, 0, 60'000'000),
        S1001 = at(1001, 2, 55'000'000, 10'000'150), S1002 = at(1002, 3'599'995, 20'000'000, 9'999'800),
        S1003 = at(1003, 3'600'002, 130'000'000, 10'000'200);
    void prepare() {
        open();
        live(S1002);
        ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'996), {S1000, S1001, S1002}));
        ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {S999}));
        ASSERT_NO_FATAL_FAILURE(reply(W(-2 * Hour, -Hour)));
        ASSERT_NO_FATAL_FAILURE(reply(W(-3 * Hour, -2 * Hour)));
        clockTo(3'600'004);
        hourWake();
        live(S1003);
        ASSERT_TRUE(until([&] { return last->status.retained == 5; }));
        advance(250);
        ASSERT_NO_FATAL_FAILURE(reply(W(3'599'996, 3'600'003), {S1003}));
        ASSERT_TRUE(settles()) << diff();
        ASSERT_EQ(groupsAt(0), 2u);
        ASSERT_EQ(groupsAt(Hour), 1u);
    }
    // One row in each of 249 later blocks: the 251st block evicts the oldest unpinned one.
    void sparse() {
        for (uint64_t block = 2; block <= 250; ++block) live(at(block * 1000, 3'600'003 + int64_t(block), 1'000'000));
    }
};

TEST_F(Shifted, RealEvictionOfTheGuardWithdrawsItsHourOnly) {
    ASSERT_NO_FATAL_FAILURE(prepare());
    sparse();
    ev.evict(0, 999);
    ASSERT_TRUE(until([&] { return last->status.extent && last->status.extent->first == 1000; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->status.retained, 253u);
    EXPECT_FALSE(view.contains(Origin - Hour));
    EXPECT_EQ(removals, 1u);
    EXPECT_EQ(stateAt(0), HourState::Unproved); // 1000..1002 are held, their guard is not
    EXPECT_EQ(groupsAt(0), 0u);
    EXPECT_EQ(stateAt(Hour), HourState::Broken); // 1002 still guards 1003
    ASSERT_EQ(groupsAt(Hour), 1u);
    EXPECT_EQ(view.at(Origin + Hour).groups[0].lastId, 1003u);
    // Sparse ids cost by what is stored, not by their distance.
    uint64_t lookups = 0;
    for (const auto& update : log) lookups += update->work.lookups;
    EXPECT_LT(lookups, 20'000u);
    // The holes get the usual two bounded attempts and no more.
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(3'600'002, 3'600'254)));
    ASSERT_TRUE(until([&] { return last->status.coverage == W(3'600'002, 3'600'254); }));
    advance(1000);
    ASSERT_NO_FATAL_FAILURE(reply(W(3'600'002, 3'600'254)));
    ASSERT_TRUE(history(History::Partial));
    quiet(10 * Feed::TimeoutMs);
    ASSERT_TRUE(settles()) << diff();
}

TEST_F(Shifted, APinnedViewportKeepsItsEvidence) {
    ASSERT_NO_FATAL_FAILURE(prepare());
    ASSERT_TRUE(feed->setViewport(1, Range{999, 1003}));
    EXPECT_FALSE(feed->setViewport(2, Range{999, 1003}));
    ASSERT_TRUE(until([&] { return last->status.detached == Range{999, 1003}; }));
    ASSERT_NO_FATAL_FAILURE(reply(W(-4 * Hour, -3 * Hour)));
    ASSERT_NO_FATAL_FAILURE(reply(W(-5 * Hour + 4, -4 * Hour))); // the new demand's six-hour floor
    ASSERT_TRUE(until([&] { return last->status.requests == 2 && last->status.history != History::Loading; }));
    sparse();
    ev.evict(2000, 2999); // the oldest block outside the pin
    ASSERT_TRUE(until([&] { return last->status.retained == 253; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->status.extent->first, 999u);
    EXPECT_EQ(groupsAt(0), 2u);
    EXPECT_EQ(stateAt(0), HourState::Complete);
    EXPECT_EQ(removals, 0u);
}

TEST_F(LiveVolume, OrdinaryAppendsTouchOneGroupAndASparseJumpIsCheap) {
    ASSERT_NO_FATAL_FAILURE(before());
    int64_t open = 20'000'000;
    size_t groups = 2;
    for (uint64_t id = 503; id < 563; ++id) {
        const auto f = at(id, 3'599'996, 7'000'000, 10'000'000 + int64_t(id));
        const auto publications = log.size();
        live(f);
        ASSERT_TRUE(until([&] { return log.size() > publications; }));
        ASSERT_EQ(log.size(), publications + 1);
        const auto& update = *last;
        EXPECT_EQ(update.work.folds, 1u);
        EXPECT_LE(update.work.lookups, 4u);
        EXPECT_LE(update.work.hours, 2u);
        EXPECT_EQ(update.work.seeded, 0u);
        ASSERT_EQ(update.hours.size(), 1u);
        const bool crossed = open + f.satoshis >= Btc;
        open = crossed ? 0 : open + f.satoshis;
        // The open group, or the group that just closed. Never the history.
        EXPECT_EQ(update.hours[0].groups.size(), 1u);
        EXPECT_EQ(update.hours[0].fromIndex, groups - 1);
        if (crossed) ++groups;
        ASSERT_TRUE(settles()) << diff();
    }
    EXPECT_EQ(last->volume.groups, groups - (open ? 0 : 1));
    EXPECT_GE(groups, 5u);

    // Five billion ids ahead: the prefix stops, the tail is withheld, no scan.
    const auto far = at(5'000'000'000, 3'599'997, 1'000'000);
    const auto publications = log.size();
    live(far);
    ASSERT_TRUE(until([&] { return last->status.retained == 65; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(0), HourState::Broken);
    uint64_t lookups = 0;
    for (size_t i = publications; i < log.size(); ++i) lookups += log[i]->work.lookups;
    EXPECT_LT(lookups, 200u);
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(3'599'996, 3'599'998)));
    ASSERT_TRUE(until([&] { return last->status.coverage == W(3'599'996, 3'599'998); }));
    advance(1000);
    ASSERT_NO_FATAL_FAILURE(reply(W(3'599'996, 3'599'998)));
    ASSERT_TRUE(history(History::Partial));
    quiet(10 * Feed::TimeoutMs);
    ASSERT_TRUE(settles()) << diff();
}

TEST_F(LiveVolume, TheDeliveredWindowIsBoundedAndSaysWhatItLeavesOut) {
    constexpr uint32_t Count = 40'000;
    utc = Origin + 3'000'000;
    open();
    std::vector<Fill> rows;
    for (uint32_t i = 0; i < Count; ++i) rows.push_back(at(1000 + i, 50 * int64_t(i), Btc, 10'000'000 + i % 977));
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'000'000), rows));
    ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {at(999, -8, 1'000'000)}));
    ASSERT_TRUE(until([&] { return last->volume.groups == Count; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_TRUE(last->volume.cropped);
    EXPECT_EQ(last->volume.delivered, Feed::MaxVolumeGroups);
    EXPECT_EQ(view.at(Origin).first, Count - Feed::MaxVolumeGroups);
    EXPECT_EQ(view.at(Origin).meta.groups, Count); // what is withheld is still counted
    EXPECT_EQ(source->requests.size(), 2u);

    // Join, then one more group: one fold, one group out, one in.
    const auto next = at(1000 + Count, 2'999'999, Btc);
    live(next);
    ASSERT_TRUE(until([&] { return last->status.history == History::Loading; }));
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(2'999'999, 3'000'000), {next}));
    ASSERT_TRUE(until([&] { return last->volume.groups == Count + 1; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(view.at(Origin).first, Count + 1 - Feed::MaxVolumeGroups);
    const auto another = at(1001 + Count, 2'999'999, Btc);
    const auto publications = log.size();
    live(another);
    ASSERT_TRUE(until([&] { return log.size() > publications; }));
    EXPECT_EQ(last->work.folds, 1u);
    EXPECT_EQ(last->work.copied, 1u);
    ASSERT_EQ(last->hours.size(), 1u);
    EXPECT_EQ(last->hours[0].firstIndex, Count + 2 - Feed::MaxVolumeGroups);
    EXPECT_EQ(last->hours[0].fromIndex, Count + 1);
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.delivered, Feed::MaxVolumeGroups);

    // A pinned old range moves the window to it; releasing it moves back.
    ASSERT_TRUE(feed->setViewport(1, Range{1000, 1500}));
    ASSERT_TRUE(until([&] { return last->status.detached && view.at(Origin).first == 0; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(view.at(Origin).groups.size(), Feed::MaxVolumeGroups);
    EXPECT_TRUE(last->volume.cropped);
    EXPECT_EQ(view.at(Origin).groups.front().firstId, 1000u);
    ASSERT_TRUE(feed->setViewport(1, std::nullopt));
    ASSERT_TRUE(until([&] { return !last->status.detached && view.at(Origin).first != 0; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(view.at(Origin).groups.back().lastId, 1001u + Count);
    EXPECT_EQ(last->status.retained, Count + 3u);
}

// ---- First correction: detached slices, independent repair and rolling floors ----

TEST_F(LiveVolume, ADetachedSliceHoldsTheRequestedGroups) {
    // Two priced hours of 35,000 two-fill groups each. Ordinal n is ids 1000 + 2n and 1001 + 2n.
    constexpr uint32_t PerHour = 35'000;
    utc = Origin + 2 * Hour + 3'000'000;
    open();
    std::vector<Fill> early, late;
    for (uint32_t i = 0; i < 2 * PerHour; ++i) {
        early.push_back(at(1000 + i, Hour + 40 * int64_t(i), Btc / 2, 10'000'000 + i % 911));
        late.push_back(at(1000 + 2 * PerHour + i, 2 * Hour + 40 * int64_t(i), Btc / 2, 10'000'000 + i % 613));
    }
    ASSERT_NO_FATAL_FAILURE(reply(W(2 * Hour, 2 * Hour + 3'000'000), late));
    ASSERT_NO_FATAL_FAILURE(reply(W(Hour, 2 * Hour), early));
    ASSERT_TRUE(until([&] { return last->volume.groups == PerHour; }));
    // The first pin, below everything held, also brings the earlier hour's guard.
    ASSERT_TRUE(feed->setViewport(1, Range{999, 1010}));
    ASSERT_NO_FATAL_FAILURE(reply(W(0, Hour), {at(999, Hour - 8, 1'000'000)}));
    ASSERT_TRUE(until([&] { return last->volume.groups == 2 * PerHour && last->status.history != History::Loading; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(source->requests.size(), 3u);
    EXPECT_EQ(view.at(Origin + Hour).first, 0u);
    EXPECT_EQ(view.at(Origin + Hour).groups.size(), Feed::MaxVolumeGroups);
    EXPECT_TRUE(view.at(Origin + 2 * Hour).groups.empty());
    EXPECT_TRUE(holds({1000, 1010}));
    const auto ids = [](uint32_t firstOrdinal, uint32_t lastOrdinal) {
        return Range{1001 + 2 * uint64_t(firstOrdinal), 1000 + 2 * uint64_t(lastOrdinal)};
    };

    // A middle range that neither the first nor the newest 32,768 groups reach.
    // It starts on the second fill of a group and crosses the hour.
    const auto middle = ids(34'000, 36'500);
    ASSERT_TRUE(feed->setViewport(1, middle));
    ASSERT_TRUE(until([&] { return last->status.detached == middle; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_TRUE(holds(middle));
    EXPECT_TRUE(holds({middle.first - 1, middle.first - 1})); // the first fill of that same group
    EXPECT_EQ(last->volume.delivered, Feed::MaxVolumeGroups);
    EXPECT_TRUE(last->volume.cropped);
    EXPECT_GT(view.at(Origin + Hour).first, 0u);
    EXPECT_LT(view.at(Origin + 2 * Hour).groups.size(), PerHour);
    EXPECT_EQ(view.at(Origin + 2 * Hour).first, 0u);
    EXPECT_EQ(view.at(Origin + Hour).meta.groups, PerHour); // the rest is counted, not hidden
    EXPECT_FALSE(holds({1000, 1000}));
    EXPECT_FALSE(holds({1000 + 4 * PerHour - 1, 1000 + 4 * PerHour - 1}));

    // A nearby pin moves the slice by its difference, not by a fresh snapshot.
    const auto nearby = ids(34'100, 36'600);
    ASSERT_TRUE(feed->setViewport(1, nearby));
    ASSERT_TRUE(until([&] { return last->status.detached == nearby; }));
    EXPECT_EQ(last->work.copied, 100u);
    ASSERT_TRUE(settles()) << diff();
    EXPECT_TRUE(holds(nearby));

    // A late range, then back to following the newest edge.
    const auto tail = ids(69'000, 69'050);
    ASSERT_TRUE(feed->setViewport(1, tail));
    ASSERT_TRUE(until([&] { return last->status.detached == tail; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_TRUE(holds(tail));
    EXPECT_EQ(last->volume.delivered, Feed::MaxVolumeGroups);
    ASSERT_TRUE(feed->setViewport(1, std::nullopt));
    ASSERT_TRUE(until([&] { return !last->status.detached; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(view.at(Origin + 2 * Hour).groups.back().lastId, 999u + 4 * PerHour);
    EXPECT_EQ(view.at(Origin + 2 * Hour).first + view.at(Origin + 2 * Hour).groups.size(), PerHour);
    EXPECT_EQ(last->volume.delivered, Feed::MaxVolumeGroups);
    EXPECT_EQ(last->status.retained, 4u * PerHour + 1);
    quiet();
    EXPECT_EQ(source->requests.size(), 3u);
}

TEST_F(LiveVolume, AnExhaustedHoleDoesNotSpendTheNextGuardsRepair) {
    open();
    live(F502);
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'996), {F500, F502}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {F499}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-2 * Hour, -Hour)));
    ASSERT_NO_FATAL_FAILURE(reply(W(-3 * Hour, -2 * Hour)));
    ASSERT_TRUE(until([&] { return last->status.coverage == W(-3 * Hour, -2 * Hour); }));
    // 501 stays absent on the first repair. The second one is never answered.
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'996), {F500, F502}));
    ASSERT_TRUE(until([&] { return last->status.coverage == W(0, 3'599'996); }));
    advance(1000);
    ASSERT_TRUE(requested(6));
    EXPECT_EQ(source->requests.back().window, W(0, 3'599'996));
    advance(Feed::TimeoutMs);
    ASSERT_TRUE(history(History::TimedOut));
    quiet();

    // The next hour arrives live with its own exact predecessor missing.
    const auto guard = at(503, 3'599'998, 10'000'000, 9'999'700), first = at(504, 3'600'005, 30'000'000, 10'000'500);
    clockTo(3'600'010);
    hourWake();
    live(first);
    ASSERT_TRUE(until([&] { return last->status.retained == 4; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 0u);
    advance(249);
    EXPECT_EQ(source->requests.size(), 6u);
    advance(1);
    answered = 6;
    // Its first attempt is its own: one window around 503, nowhere near 501.
    ASSERT_NO_FATAL_FAILURE(reply(W(3'599'995, 3'600'006), {F502, guard, first}));
    ASSERT_TRUE(until([&] { return last->volume.groups == 1; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(Hour), HourState::Live);
    EXPECT_EQ(view.at(Origin + Hour).meta.guardMs, guard.ms);
    EXPECT_EQ(stateAt(0), HourState::Broken);
    EXPECT_EQ(view.at(Origin).meta.verifiedThrough, 500u);
    quiet(10 * Feed::TimeoutMs); // and no third request for 501
    EXPECT_EQ(source->requests.size(), 7u);

    // A new selection rebuilds proof. It does not reopen the spent hole.
    ASSERT_NO_FATAL_FAILURE(reselect(2));
    ASSERT_NO_FATAL_FAILURE(reply(W(3'600'000, 3'600'010), {first}));
    ASSERT_TRUE(until([&] { return last->generation == 2 && last->volume.coverage.size() == 1; }));
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(3'599'998, 3'600'000), {guard}));
    ASSERT_TRUE(until([&] { return last->volume.groups == 1; }));
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(-8, 1), {F499, F500}));
    ASSERT_NO_FATAL_FAILURE(reply(W(3'599'998 - Hour, 3'599'998), {F500, F502}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-8 - Hour, -8)));
    ASSERT_NO_FATAL_FAILURE(reply(W(-8 - 2 * Hour, -8 - Hour)));
    ASSERT_TRUE(history(History::Partial));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(0), HourState::Broken);
    quiet(10 * Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 13u);
}

TEST_F(LiveVolume, ARollingDemandReachesExactlySixHoursBack) {
    ASSERT_NO_FATAL_FAILURE(before()); // attested through 3'599'995, the guard's own millisecond
    const int64_t T = 3'599'995 + 6 * Hour;
    const auto first = at(503, T, 30'000'000, 10'000'700);
    clockTo(T + 2); // still inside the fill's own hour
    hourWake();
    quiet(); // passive time alone asks for nothing
    live(first);
    ASSERT_TRUE(until([&] { return last->status.retained == 5; }));
    // The demand ends, exclusively, one millisecond after its fill. Six hours
    // before that is the first unattested millisecond: inside, inclusively.
    for (int k = 0; k < 6; ++k) {
        advance(250);
        const auto window = W(T + 1 - (k + 1) * Hour, T + 1 - k * Hour);
        ASSERT_NO_FATAL_FAILURE(reply(window, k ? std::vector<Fill>{} : std::vector{first}));
        ASSERT_TRUE(until([&] { return last->status.coverage == window; }));
        EXPECT_LE(last->status.requests, 6u);
    }
    ASSERT_TRUE(until([&] { return last->volume.liveEdge == 503u; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(hourOf(T)), HourState::Live);
    EXPECT_EQ(groupsAt(hourOf(T)), 1u);
    quiet();
    EXPECT_EQ(source->requests.size(), 10u);
}

TEST_F(LiveVolume, ARollingDemandDoesNotReachPastSixHours) {
    ASSERT_NO_FATAL_FAILURE(before());
    const int64_t T = 3'599'996 + 6 * Hour; // one millisecond later than the case above
    const auto first = at(503, T, 30'000'000, 10'000'700);
    clockTo(T + 2);
    hourWake();
    live(first);
    ASSERT_TRUE(until([&] { return last->status.retained == 5; }));
    // The missing interval starts below this demand's floor. Nothing is spent
    // on it and no origin is made up from the two adjacent ids.
    quiet(10 * Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 4u);
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(hourOf(T)), HourState::Unproved);
    EXPECT_EQ(view.at(Origin + hourOf(T)).meta.guardMs, F502.ms); // the row is held; its interval is not
    EXPECT_EQ(last->volume.groups, 1u);
    EXPECT_TRUE(last->status.uncertain);
    for (int hours = 1; hours <= 3; ++hours) {
        clockTo(T + 2 + hours * Hour);
        hourWake();
        live(first);
        quiet();
    }
    EXPECT_EQ(source->requests.size(), 4u);
}

TEST_F(LiveVolume, ALongQuietGapBoundsBridgesAndRepairsAndTheNextHourRecovers) {
    open();
    live(F502);
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'996), {F500, F502}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {F499}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-2 * Hour, -Hour)));
    ASSERT_NO_FATAL_FAILURE(reply(W(-3 * Hour, -2 * Hour)));
    ASSERT_TRUE(until([&] { return last->status.coverage == W(-3 * Hour, -2 * Hour); }));
    advance(250);
    ASSERT_TRUE(requested(5)); // the first repair of 501: one attempt spent, one left
    advance(Feed::TimeoutMs);
    ASSERT_TRUE(history(History::TimedOut));

    // Eight hours later the adjacent id arrives. Its guard interval and the
    // old hole's window both lie far below this demand's floor.
    const auto far = at(503, 8 * Hour + 5, 30'000'000, 10'000'800);
    clockTo(8 * Hour + 10);
    hourWake();
    quiet();
    live(far);
    ASSERT_TRUE(until([&] { return last->status.retained == 4; }));
    quiet(10 * Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 5u);
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(8 * Hour), HourState::Unproved);
    EXPECT_EQ(last->volume.groups, 0u);

    // The hour after that is witnessed within its own bound and is priced.
    const auto next = at(504, 9 * Hour + 4, 40'000'000, 10'000'900);
    clockTo(9 * Hour + 10);
    hourWake();
    live(next);
    ASSERT_TRUE(until([&] { return last->status.retained == 5; }));
    advance(250);
    answered = 5;
    ASSERT_NO_FATAL_FAILURE(reply(W(8 * Hour + 5, 9 * Hour + 5), {far, next}));
    ASSERT_TRUE(until([&] { return last->volume.groups == 1; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(9 * Hour), HourState::Live);
    EXPECT_EQ(stateAt(8 * Hour), HourState::Unproved);
    EXPECT_LE(last->status.requests, 1u);
    quiet(10 * Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 6u);
}

TEST_F(LiveVolume, ExpiredGuardCoverageWithdrawsOnlyItsHourInTheSameGeneration) {
    // Hour 0 is proved by the oldest interval, hour 1 by a separate later one.
    open();
    live(F502);
    ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'996), {F500, F501, F502}, "partial", W(0, 1'000)));
    ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {F499}));
    ASSERT_NO_FATAL_FAILURE(reply(W(-2 * Hour, -Hour)));
    ASSERT_NO_FATAL_FAILURE(reply(W(-3 * Hour, -2 * Hour)));
    ASSERT_TRUE(until([&] { return last->status.coverage == W(-3 * Hour, -2 * Hour); }));
    clockTo(3'600'004);
    hourWake();
    live(F503);
    ASSERT_TRUE(until([&] { return last->status.retained == 5; }));
    advance(250);
    ASSERT_NO_FATAL_FAILURE(reply(W(3'599'995, 3'600'003), {F502, F503}));
    ASSERT_TRUE(settles()) << diff();
    ASSERT_EQ(last->volume.coverage, (std::vector<Window>{W(-3 * Hour, 1'000), W(3'599'995, 3'600'003)}));
    ASSERT_EQ(groupsAt(0), 2u);
    ASSERT_EQ(groupsAt(Hour), 1u);

    // A third hour whose guard interval is answered one separate millisecond
    // at a time. Every reply is eligible, none completes the interval, and each
    // adds one more disjoint span. A viewport change is a new demand with its own
    // request budget; it resets no proof.
    const auto third = at(504, 2 * Hour + 5, 30'000'000, 10'000'600);
    clockTo(2 * Hour + 10);
    hourWake();
    live(third);
    ASSERT_TRUE(until([&] { return last->status.retained == 6; }));
    ASSERT_TRUE(settles()) << diff();
    ASSERT_EQ(groupsAt(0), 2u);
    const auto oldest = ev.cover; // exactly what the first two spans were built from
    size_t spans = 2;
    bool pinned = false;
    std::optional<testing::ScopedTrace> stage;
    stage.emplace(__FILE__, __LINE__, "stage: through 1,024 spans, before any trim");
    const auto sliver = [&] {
        advance(250);
        ASSERT_TRUE(requested(answered + 1));
        const auto request = source->requests.back();
        ASSERT_EQ(request.window.to, Origin + 2 * Hour + 6);
        ASSERT_GT(request.window.to - request.window.from, 4);
        answer(request, {}, "partial", Window{request.window.from + 1, request.window.from + 2});
        ++answered;
        ++spans;
    };
    while (spans < 1024) {
        ASSERT_NO_FATAL_FAILURE(sliver());
        ASSERT_TRUE(until([&] { return last->volume.coverage.size() == spans; }));
        if (spans % 28 == 0) {
            pinned = !pinned;
            ASSERT_TRUE(feed->setViewport(1, pinned ? std::optional{Range{500, 504}} : std::nullopt));
            ASSERT_TRUE(until([&] { return last->status.detached.has_value() == pinned; }));
        }
    }
    // At the bound: everything is still priced and nothing has been trimmed.
    ASSERT_TRUE(settles()) << diff();
    ASSERT_EQ(last->volume.coverage.size(), 1024u);
    ASSERT_EQ(groupsAt(0), 2u);
    ASSERT_EQ(groupsAt(Hour), 1u);
    EXPECT_FALSE(last->volume.coverageTrimmed);
    EXPECT_EQ(last->status.history, History::Loading);
    const auto retained = last->status.retained;
    const auto removed = removals;
    const auto publications = log.size();
    stage.reset();

    // One more disjoint span. The oldest interval, hour 0's proof, is dropped.
    SCOPED_TRACE("stage: the 1,025th span, after the trim");
    ASSERT_NO_FATAL_FAILURE(sliver());
    ev.cover.erase(ev.cover.begin(), ev.cover.begin() + 4); // the four replies that built it
    ASSERT_TRUE(until([&] { return last->volume.coverageTrimmed; }));
    // The update that reports the trim is itself the withdrawal: both of hour
    // 0's groups go in that one delta, and no other hour is touched.
    const auto& delta = *log[publications];
    ASSERT_TRUE(delta.volume.coverageTrimmed);
    ASSERT_EQ(delta.hours.size(), 1u) << "the trim was published without the withdrawal of the hour it unproved";
    EXPECT_EQ(delta.hours[0].hour.hourMs, Origin);
    EXPECT_EQ(delta.hours[0].hour.state, HourState::Unproved);
    EXPECT_EQ(delta.hours[0].fromIndex, 0u);
    EXPECT_TRUE(delta.hours[0].groups.empty());
    EXPECT_FALSE(delta.reset);
    EXPECT_EQ(groupsAt(0), 0u);
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.coverage.size(), 1024u);
    EXPECT_EQ(last->volume.coverage.front(), W(3'599'995, 3'600'003));
    EXPECT_EQ(view.at(Origin).meta.guardMs, F499.ms); // the guard row is still held
    ASSERT_EQ(groupsAt(Hour), 1u);
    EXPECT_EQ(view.at(Origin + Hour).groups[0].satoshis, 130'000'000);
    // Nothing else could have caused it.
    EXPECT_EQ(last->status.retained, retained);
    EXPECT_EQ(last->status.extent, (Range{499, 504}));
    EXPECT_EQ(removals, removed);
    EXPECT_EQ(last->generation, 1u);
    EXPECT_EQ(last->status.stream, Stream::Live);
    EXPECT_FALSE(last->volume.inconsistent);
    EXPECT_EQ(last->status.rejected, 0u);
    EXPECT_EQ(oldest.size(), 5u);
    EXPECT_EQ(tickUpdates, 0u);
}

TEST_F(LiveVolume, AwaitedRoundTripsThroughHundredAndThousandTicks) {
    ASSERT_NO_FATAL_FAILURE(before());
    quint64 generation = 1;
    for (const uint32_t width : {100u, 1000u}) {
        const auto volumeUpdates = log.size();
        const auto tickUpdatesBefore = tickUpdates;
        const auto base = source->requests.size();
        ASSERT_TRUE(feed->retune(++generation, width));
        // The worker's own projection of this width, not a coalesced switch.
        ASSERT_TRUE(until([&] { return ticks && ticks->generation == generation; }));
        const auto first = ticks;
        EXPECT_TRUE(first->reset);
        EXPECT_EQ(first->ticks, width);
        EXPECT_EQ(first->status.retained, 4u);
        EXPECT_EQ(first->status.extent, (Range{499, 502}));
        EXPECT_EQ(first->status.stream, Stream::Live);
        std::map<uint64_t, uint32_t> observed;
        for (const auto& slot : first->changed) {
            EXPECT_EQ(slot.expected, width);
            observed[slot.key] = slot.observed;
        }
        if (width == 100) EXPECT_EQ(observed, (std::map<uint64_t, uint32_t>{{4, 1}, {5, 3}}));
        else EXPECT_EQ(observed, (std::map<uint64_t, uint32_t>{{0, 4}}));
        EXPECT_FALSE(LiveExecutionFeedTest::probe(*feed).hourWakeMs);
        ASSERT_TRUE(requested(base + 1));
        answer(source->requests.back());
        ASSERT_TRUE(requested(base + 2));
        answer(source->requests.back());
        ASSERT_TRUE(until([&] { return ticks->status.history == History::Partial; }));
        ASSERT_TRUE(idle());
        EXPECT_GT(tickUpdates, tickUpdatesBefore + 1);
        EXPECT_EQ(log.size(), volumeUpdates); // nothing volume-shaped while on ticks
        EXPECT_FALSE(LiveExecutionFeedTest::probe(*feed).hourWakeMs);

        // Back to 1 BTC: a reset with the rows and no proof, then proof from new replies only.
        ASSERT_NO_FATAL_FAILURE(reselect(++generation));
        ASSERT_TRUE(until([&] { return last->generation == generation; }));
        const auto& fresh = *log[volumeUpdates];
        EXPECT_EQ(fresh.generation, generation);
        EXPECT_TRUE(fresh.reset);
        EXPECT_EQ(fresh.work.seeded, 4u);
        EXPECT_TRUE(fresh.volume.coverage.empty());
        EXPECT_EQ(fresh.volume.groups, 0u);
        EXPECT_EQ(fresh.status.retained, 4u);
        ASSERT_EQ(fresh.hours.size(), 2u);
        EXPECT_EQ(fresh.hours[1].hour.state, HourState::Unproved);
        EXPECT_EQ(LiveExecutionFeedTest::probe(*feed).hourWakeMs, 1);
        answered = base + 2;
        ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'999), {F500, F501, F502}));
        ASSERT_TRUE(until([&] { return last->volume.coverage.size() == 1; }));
        EXPECT_EQ(last->volume.groups, 0u);
        advance(250);
        ASSERT_NO_FATAL_FAILURE(reply(W(-8, 0), {F499}));
        ASSERT_TRUE(until([&] { return last->volume.groups == 2; }));
        ASSERT_NO_FATAL_FAILURE(reply(W(-8 - Hour, -8)));
        ASSERT_NO_FATAL_FAILURE(reply(W(-8 - 2 * Hour, -8 - Hour)));
        ASSERT_TRUE(until([&] { return last->status.history == History::Ready; }));
        ASSERT_TRUE(settles()) << diff();
        EXPECT_EQ(view.at(Origin).groups[1].state, GroupState::Forming);
        EXPECT_EQ(last->volume.liveEdge, 502u);
        EXPECT_EQ(last->status.retained, 4u);
        ASSERT_TRUE(idle());
    }
    quiet();
    EXPECT_EQ(source->requests.size(), 16u);
}

// ---- Second correction: exact pin bounds and repairs interleaved with a new hour ----

TEST_F(LiveVolume, APinFromAnUnpricedGuardDeliversExactlyItsIntersectingGroups) {
    // The 70,000 two-fill groups again: ids 1000..70999 in one hour, 71000..140999 in the next.
    constexpr uint32_t PerHour = 35'000;
    utc = Origin + 2 * Hour + 3'000'000;
    open();
    std::vector<Fill> early, late;
    for (uint32_t i = 0; i < 2 * PerHour; ++i) {
        early.push_back(at(1000 + i, Hour + 40 * int64_t(i), Btc / 2, 10'000'000 + i % 911));
        late.push_back(at(1000 + 2 * PerHour + i, 2 * Hour + 40 * int64_t(i), Btc / 2, 10'000'000 + i % 613));
    }
    ASSERT_NO_FATAL_FAILURE(reply(W(2 * Hour, 2 * Hour + 3'000'000), late));
    ASSERT_NO_FATAL_FAILURE(reply(W(Hour, 2 * Hour), early));
    ASSERT_TRUE(until([&] { return last->volume.groups == PerHour; }));
    ASSERT_TRUE(feed->setViewport(1, Range{999, 1010}));
    ASSERT_NO_FATAL_FAILURE(reply(W(0, Hour), {at(999, Hour - 8, 1'000'000)}));
    ASSERT_TRUE(until([&] { return last->volume.groups == 2 * PerHour && last->status.history != History::Loading; }));
    // Join on the newest agreeing fill, then dispute 70998.
    live(late.back());
    // The store already holds that exact fill, so the overlap is confirmed without a request.
    ASSERT_TRUE(until([&] { return last->status.stream == Stream::Live; }));
    auto disputed = early[69'998];
    ASSERT_EQ(disputed.id, 70'998u);
    disputed.satoshis += 1;
    live(disputed);
    ASSERT_TRUE(until([&] { return last->volume.groups == 2 * PerHour - 1; }));
    // The earlier prefix ends at 70997. 70999 is unpriced and still guards 71000.
    ASSERT_EQ(view.at(Origin + Hour).meta.state, HourState::Broken);
    ASSERT_EQ(view.at(Origin + Hour).meta.verifiedThrough, 70'997u);
    ASSERT_EQ(view.at(Origin + Hour).meta.groups, PerHour - 1);
    ASSERT_EQ(view.at(Origin + Hour).meta.lastId, 70'999u);
    ASSERT_EQ(view.at(Origin + 2 * Hour).meta.guardMs, early.back().ms);
    ASSERT_EQ(view.at(Origin + 2 * Hour).meta.groups, PerHour);
    ASSERT_EQ(view.at(Origin + 2 * Hour).meta.state, HourState::Live);
    ASSERT_TRUE(settles()) << diff();

    // 67 blocks, exactly 32,768 priced groups, all in the later hour: a group
    // intersects when its last id reaches the lower end and its first id is at
    // or below the upper end. The unpriced guard takes no place.
    const auto check = [&](Range pin) {
        SCOPED_TRACE("pin " + std::to_string(pin.first) + ".." + std::to_string(pin.last));
        ASSERT_TRUE(feed->setViewport(1, pin));
        ASSERT_TRUE(until([&] { return last->status.detached == pin; }));
        const auto& later = view.at(Origin + 2 * Hour);
        ASSERT_FALSE(later.groups.empty());
        EXPECT_EQ(later.groups.size(), Feed::MaxVolumeGroups);
        EXPECT_EQ(later.first, 0u);
        EXPECT_EQ(later.groups.front().firstId, 71'000u);
        EXPECT_EQ(later.groups.back().firstId, 136'534u) << "the final requested group is not delivered";
        EXPECT_EQ(later.groups.back().lastId, 136'535u);
        EXPECT_TRUE(holds({71'000, 136'535}));
        EXPECT_TRUE(view.at(Origin + Hour).groups.empty()) << "a slot went to a group outside the request";
        EXPECT_FALSE(holds({70'996, 70'997}));
        EXPECT_EQ(view.at(Origin + Hour).first, PerHour - 1); // all of them counted as withheld before
        EXPECT_EQ(last->volume.delivered, Feed::MaxVolumeGroups);
        ASSERT_TRUE(settles()) << diff();
    };
    ASSERT_NO_FATAL_FAILURE(check({70'999, 136'535}));
    ASSERT_TRUE(feed->setViewport(1, std::nullopt));
    ASSERT_TRUE(until([&] { return !last->status.detached; }));
    EXPECT_EQ(view.at(Origin + 2 * Hour).groups.back().lastId, 140'999u);
    // Both ends inside a two-fill group: the second fill below, the first fill above.
    ASSERT_NO_FATAL_FAILURE(check({71'001, 136'534}));
    // The disputed id itself as the lower end changes nothing either.
    ASSERT_NO_FATAL_FAILURE(check({70'998, 136'535}));

    // One id lower and the request holds 32,769 groups: more than fits. The
    // run is still full, starts at the requested end and says what it leaves out.
    const Range wider{70'997, 136'535};
    ASSERT_TRUE(feed->setViewport(1, wider));
    ASSERT_TRUE(until([&] { return last->status.detached == wider; }));
    EXPECT_TRUE(holds({70'996, 70'997}));
    EXPECT_TRUE(holds({71'000, 136'533}));
    EXPECT_FALSE(holds({136'534, 136'535}));
    EXPECT_EQ(view.at(Origin + 2 * Hour).meta.groups, PerHour);
    EXPECT_EQ(last->volume.delivered, Feed::MaxVolumeGroups);
    ASSERT_TRUE(settles()) << diff();

    // Ranges that hold no priced group at all: only unpriced ids, below
    // everything, above everything. A full run near them, nothing underflows.
    for (const auto empty : {Range{70'998, 70'999}, Range{5, 9}, Range{141'000, 141'050}}) {
        SCOPED_TRACE("pin " + std::to_string(empty.first));
        ASSERT_TRUE(feed->setViewport(1, empty));
        ASSERT_TRUE(until([&] { return last->status.detached == empty; }));
        EXPECT_EQ(last->volume.delivered, Feed::MaxVolumeGroups);
        EXPECT_EQ(last->volume.groups, 2 * PerHour - 1);
        ASSERT_TRUE(settles()) << diff();
    }
    EXPECT_EQ(view.at(Origin + 2 * Hour).groups.back().lastId, 140'999u); // above everything: the newest run
    ASSERT_TRUE(feed->setViewport(1, Range{5, 9}));
    ASSERT_TRUE(until([&] { return last->status.detached == Range{5, 9}; }));
    EXPECT_EQ(view.at(Origin + Hour).first, 0u); // below everything: the oldest run
    EXPECT_EQ(view.at(Origin + Hour).groups.front().firstId, 1000u);
    EXPECT_EQ(last->status.retained, 4u * PerHour + 1);
    // Three requests built the tape. The fourth is the older page for the pin below everything held.
    ASSERT_EQ(source->requests.size(), 4u);
    EXPECT_EQ(source->requests.back().window.to, Origin);
}

struct Interleaved : LiveVolume {
    static constexpr Fill G503 = at(503, 3'599'998, 10'000'000, 9'999'700),
        G504 = at(504, 3'600'005, 30'000'000, 10'000'500);
    // Joined through 502 with 501 absent. Its first repair has timed out: one
    // attempt spent, one left. Then 504 arrives live in the next hour, 503 missing.
    size_t asked(Window window) const {
        return size_t(std::count_if(source->requests.begin(), source->requests.end(),
                                    [&](const Request& r) { return r.window == window; }));
    }
    // Answer whatever else is asked with an empty attested page until nothing is.
    void drain() {
        for (int round = 0; round < 40; ++round) {
            ASSERT_TRUE(idle());
            const auto count = source->requests.size();
            advance(1000);
            ASSERT_TRUE(idle());
            QCoreApplication::processEvents();
            if (source->requests.size() == count && !LiveExecutionFeedTest::probe(*feed).requestWakeMs) return;
            if (source->requests.size() > count) answer(source->requests.back());
        }
        FAIL() << "requests never stopped";
    }
    static constexpr Window Hole501 = W(0, 3'599'996), Hole503 = W(3'599'995, 3'600'006);
    void firstAttemptSpentThenTheNextHour() {
        open();
        live(F502);
        ASSERT_NO_FATAL_FAILURE(reply(W(0, 3'599'996), {F500, F502}));
        ASSERT_NO_FATAL_FAILURE(reply(W(-Hour, 0), {F499}));
        ASSERT_NO_FATAL_FAILURE(reply(W(-2 * Hour, -Hour)));
        ASSERT_NO_FATAL_FAILURE(reply(W(-3 * Hour, -2 * Hour)));
        ASSERT_TRUE(until([&] { return last->status.coverage == W(-3 * Hour, -2 * Hour); }));
        advance(250);
        ASSERT_TRUE(requested(5));
        ASSERT_EQ(source->requests.back().window, W(0, 3'599'996));
        advance(Feed::TimeoutMs);
        ASSERT_TRUE(history(History::TimedOut));
        clockTo(3'600'010);
        hourWake();
        live(G504);
        ASSERT_TRUE(until([&] { return last->status.retained == 4; }));
        ASSERT_TRUE(idle());
        // Nothing is asked for at once, and 501's last attempt comes first, alone:
        // its window and the one around 503 together are six milliseconds over an hour.
        EXPECT_EQ(source->requests.size(), 5u);
        advance(999);
        EXPECT_EQ(source->requests.size(), 5u);
        advance(1);
        ASSERT_TRUE(requested(6));
        ASSERT_EQ(source->requests.back().window, W(0, 3'599'996));
        answered = 6;
        answer(source->requests.back(), {F500, F502}); // 501 stays absent: both of its attempts are spent
        ASSERT_TRUE(until([&] { return last->status.coverage == W(0, 3'599'996); }));
        ASSERT_TRUE(idle());
    }
};

TEST_F(Interleaved, TheNewGuardIsRepairedAfterTheOldHolesLastAttempt) {
    ASSERT_NO_FATAL_FAILURE(firstAttemptSpentThenTheNextHour());
    // 503 has cost nothing yet, so its first repair follows after the first delay.
    EXPECT_EQ(last->status.history, History::Loading) << "no repair was planned for the new hour's missing guard";
    EXPECT_TRUE(LiveExecutionFeedTest::probe(*feed).requestWakeMs) << "no repair is queued for 503";
    advance(249);
    EXPECT_EQ(source->requests.size(), 6u);
    advance(1);
    ASSERT_NO_FATAL_FAILURE(reply(W(3'599'995, 3'600'006), {F502, G503, G504}));
    ASSERT_TRUE(until([&] { return last->volume.groups == 1; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(Hour), HourState::Live);
    EXPECT_EQ(view.at(Origin + Hour).meta.guardMs, G503.ms);
    EXPECT_EQ(view.at(Origin + Hour).groups[0].satoshis, 30'000'000);
    EXPECT_EQ(stateAt(0), HourState::Broken);
    EXPECT_EQ(view.at(Origin).meta.verifiedThrough, 500u);
    quiet(10 * Feed::TimeoutMs); // and no third request for 501
    EXPECT_EQ(source->requests.size(), 7u);
    // A pin and its release are new demands. They may page older history,
    // but neither hole's window is ever asked for again.
    ASSERT_TRUE(feed->setViewport(1, Range{499, 504}));
    ASSERT_TRUE(until([&] { return last->status.detached.has_value(); }));
    ASSERT_NO_FATAL_FAILURE(drain());
    ASSERT_TRUE(feed->setViewport(1, std::nullopt));
    ASSERT_TRUE(until([&] { return !last->status.detached; }));
    ASSERT_NO_FATAL_FAILURE(drain());
    EXPECT_EQ(asked(Hole501), 3u); // the first page and the two repairs
    EXPECT_EQ(asked(Hole503), 1u);
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(Hour), HourState::Live);
}

TEST_F(Interleaved, ABusyRetryOfTheNewGuardsRepairIsItsSecondAttempt) {
    ASSERT_NO_FATAL_FAILURE(firstAttemptSpentThenTheNextHour());
    advance(250);
    ASSERT_TRUE(requested(7));
    ASSERT_EQ(source->requests.back().window, W(3'599'995, 3'600'006));
    source->respond(source->requests.back().page("refused", "busy"));
    ASSERT_TRUE(history(History::Busy));
    advance(250);
    ASSERT_TRUE(requested(8));
    ASSERT_EQ(source->requests.back().window, W(3'599'995, 3'600'006));
    answer(source->requests.back(), {F502, G504}); // 503 stays absent
    ASSERT_TRUE(until([&] { return last->status.coverage == W(3'599'995, 3'600'006); }));
    // The busy retry counted. 503 is spent like 501, and nothing asks again.
    quiet(10 * Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 8u);
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(stateAt(Hour), HourState::Unproved);
    EXPECT_FALSE(view.at(Origin + Hour).meta.guardMs);
    EXPECT_EQ(last->volume.groups, 0u);
    EXPECT_TRUE(last->status.uncertain);
    EXPECT_EQ(asked(Hole501), 3u);
    EXPECT_EQ(asked(Hole503), 2u); // the request and its busy retry
    // A new selection rebuilds proof and buys neither id another attempt.
    ASSERT_NO_FATAL_FAILURE(reselect(2));
    answered = 8;
    ASSERT_NO_FATAL_FAILURE(reply(W(3'600'000, 3'600'010), {G504}));
    ASSERT_NO_FATAL_FAILURE(drain());
    EXPECT_EQ(last->generation, 2u);
    EXPECT_GT(source->requests.size(), 9u);
    EXPECT_EQ(asked(Hole501), 3u);
    EXPECT_EQ(asked(Hole503), 2u);
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 0u);
}

// ---- Third correction: a combined repair never reaches across a gap it skipped ----

TEST_F(Interleaved, ASkippedGapIsNotChargedAndItsOwnRepairRecoversTheHour) {
    // 501, 503 and 506 are missing. The later hour's ids arrive with tied and
    // reversed exchange times. The history side holds everything except 501,
    // and every answer is exactly its rows inside the window actually asked for.
    const auto a499 = at(499, -8, 2'000'000, 9'999'900), a500 = at(500, 2, 60'000'000),
        a502 = at(502, Hour - 5, 10'000'000, 9'999'800), a503 = at(503, Hour + 3, 130'000'000, 10'000'200),
        a504 = at(504, Hour + 5, 20'000'000, 10'000'300), a505 = at(505, Hour + 1, 10'000'000, 10'000'100),
        a506 = at(506, Hour + 1, 10'000'000, 10'000'150), a507 = at(507, Hour + 1, 10'000'000, 10'000'050);
    const std::vector<Fill> held{a499, a500, a502, a503, a504, a505, a506, a507};
    const auto serve = [&](const Request& request) {
        std::vector<Fill> rows;
        for (const auto& f : held)
            if (request.window.from <= f.ms && f.ms < request.window.to) rows.push_back(f);
        answer(request, rows);
        return rows.size();
    };
    utc = Origin + 10;
    open();
    live(a500);
    for (const auto window : {W(0, 3), W(-Hour, 0), W(-2 * Hour, -Hour), W(-3 * Hour, -2 * Hour)}) {
        ASSERT_TRUE(requested(answered + 1));
        ASSERT_EQ(source->requests.back().window, window);
        serve(source->requests.back());
        ++answered;
    }
    ASSERT_TRUE(history(History::Ready));
    ASSERT_TRUE(settles()) << diff();
    ASSERT_EQ(groupsAt(0), 1u);
    ASSERT_TRUE(idle());

    // One live batch in the next hour.
    clockTo(Hour + 10);
    hourWake();
    ASSERT_TRUE(idle());
    for (const auto& f : {a502, a504, a505, a507}) live(f);
    ASSERT_TRUE(until([&] { return last->status.retained == 6; }));
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->volume.groups, 0u);
    EXPECT_EQ(stateAt(Hour), HourState::Unproved);
    EXPECT_EQ(view.at(Origin + Hour).meta.firstId, 504u);
    EXPECT_FALSE(view.at(Origin + Hour).meta.guardMs);

    // The first repair is refused busy and retried. The retry is answered.
    advance(250);
    ASSERT_TRUE(requested(5));
    const auto first = source->requests.back();
    source->respond(first.page("refused", "busy"));
    ASSERT_TRUE(history(History::Busy));
    advance(250);
    ASSERT_TRUE(requested(6));
    const auto retry = source->requests.back();
    ASSERT_EQ(retry.window, first.window);
    const auto delivered = serve(retry);
    ASSERT_TRUE(until([&] { return last->status.coverage == retry.window; }));
    ASSERT_TRUE(idle());
    // Neither window reached H+3, so 503 has been asked for by nobody and has
    // cost nothing. Its own repair must now be planned.
    ASSERT_LT(retry.window.to, a503.ms + 1);
    EXPECT_EQ(last->status.history, History::Loading) << "503 was charged for requests that never covered it";
    EXPECT_TRUE(LiveExecutionFeedTest::probe(*feed).requestWakeMs) << "no repair is queued for the skipped gap";
    EXPECT_EQ(last->volume.groups, 0u);
    advance(250);
    ASSERT_TRUE(requested(7)) << "the skipped 503 gap was never requested";
    const auto skipped = source->requests.back();
    EXPECT_EQ(skipped.window, W(Hour - 5, Hour + 6)); // 502's millisecond through 504's
    const auto publications = log.size();
    EXPECT_EQ(serve(skipped), 6u); // 502 through 507
    ASSERT_TRUE(until([&] { return last->volume.groups == 2; }));

    // 503 is the later hour's first id, guarded by 502, and closes 1.30 BTC on its own.
    const auto priced = std::find_if(log.begin() + publications, log.end(), [](const auto& update) {
        return std::any_of(update->hours.begin(), update->hours.end(), [](const auto& h) { return !h.groups.empty(); });
    });
    ASSERT_NE(priced, log.end());
    ASSERT_EQ((*priced)->hours.size(), 1u);
    const auto& hour = (*priced)->hours[0];
    EXPECT_EQ(hour.hour.hourMs, Origin + Hour);
    EXPECT_EQ(hour.hour.state, HourState::Live);
    EXPECT_EQ(hour.hour.firstId, 503u);
    EXPECT_EQ(hour.hour.guardMs, a502.ms);
    ASSERT_EQ(hour.groups.size(), 2u);
    EXPECT_EQ(hour.groups[0].firstId, 503u);
    EXPECT_EQ(hour.groups[0].lastId, 503u);
    EXPECT_EQ(hour.groups[0].satoshis, 130'000'000);
    EXPECT_EQ(hour.groups[0].open, 10'000'200);
    EXPECT_EQ(hour.groups[0].state, GroupState::Threshold);
    EXPECT_EQ(hour.groups[1].firstId, 504u);
    EXPECT_EQ(hour.groups[1].lastId, 507u);
    EXPECT_EQ(hour.groups[1].satoshis, 50'000'000);
    EXPECT_EQ(hour.groups[1].firstMs, a504.ms); // real endpoint times, reversed as they are
    EXPECT_EQ(hour.groups[1].lastMs, a507.ms);
    EXPECT_EQ(hour.groups[1].state, GroupState::Forming);
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(last->status.retained, 8u);

    // 501 is still missing, both of its attempts are spent, and nothing asks again.
    EXPECT_EQ(stateAt(0), HourState::Broken);
    EXPECT_EQ(view.at(Origin).meta.verifiedThrough, 500u);
    EXPECT_FALSE(sent.contains(501));
    quiet(10 * Feed::TimeoutMs);
    ASSERT_TRUE(feed->setViewport(1, Range{499, 507}));
    ASSERT_TRUE(until([&] { return last->status.detached.has_value(); }));
    ASSERT_NO_FATAL_FAILURE(drain());
    // The older request stopped at the gap it could not take along: it ended
    // at 502's millisecond and delivered nothing from the later hour.
    EXPECT_EQ(first.window, W(2, Hour - 4));
    EXPECT_EQ(delivered, 2u); // 500 and 502
    EXPECT_EQ(asked(W(2, Hour - 4)), 2u); // the request and its busy retry, for 501 only
    EXPECT_EQ(asked(W(Hour - 5, Hour + 6)), 1u);
    for (size_t i = 7; i < source->requests.size(); ++i)
        EXPECT_LE(source->requests[i].window.to, Origin) << "a request after the recovery is not an older page";
    ASSERT_TRUE(settles()) << diff();
    EXPECT_EQ(groupsAt(Hour), 2u);
}

TEST_F(LiveVolume, WorkerAndQueuedCallbacksCannotOutliveTheFeed) {
    open();
    live(F502);
    ASSERT_TRUE(requested(1));
    answer(source->requests.back(), {F500, F501, F502});
    QCoreApplication::processEvents();
    feed.reset();
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    clockTo(3'600'000);
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    SUCCEED();
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
