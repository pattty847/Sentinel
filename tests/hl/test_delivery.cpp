#include "hl/Delivery.hpp"
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <fstream>
#include <future>
#include <stdexcept>

namespace {
using namespace sentinel::hl;
using namespace recording;
namespace fs = std::filesystem;
constexpr int64_t Base = 1'797'120'000'000; // 2026-12-13 00:00 UTC
constexpr int64_t Minute = 60'000, Hour = 60 * Minute, Day = 24 * Hour;
constexpr auto PartialSync = kPartial | kResynced;

Row bid(int size = 1) { return {31, 1, Base - Day, 990, size * 100'000}; }
Row ask(int size = 2) { return {31, 2, Base - Day, 1010, -size * 100'000}; }
// The pipe requires a nonempty frame. An unknown removal yields an empty batch.
Unit delta(int64_t venue, int64_t lag = 0, std::vector<Row> rows = {{1, 999}}) {
    Unit u;
    u.tag = Tag::Frame;
    u.frame = {"order_book", false, 7, 0, Base + venue,
               static_cast<uint64_t>(Base + venue + lag) * 1'000'000,
               true, "contiguous", true, std::move(rows)};
    return u;
}
Unit snapshot(int64_t venue, int64_t lag = 0, int size = 1) {
    auto u = delta(venue, lag, {bid(size), ask()});
    u.frame.snapshot = true;
    return u;
}
Unit badClock(Unit u) {
    u.frame.clockValid = false;
    return u;
}
Unit rejection() {
    Unit u;
    u.tag = Tag::Rejected;
    u.rejection = {"contract", "malformed", {}, "order_book"};
    return u;
}
Unit gap(Unit u = rejection()) {
    u.gaps.push_back({"order_book", u.tag == Tag::Rejected ? "rejected" : "sequence", {}, u.position, {}});
    return u;
}

using Batch = std::vector<std::tuple<bool, double, double>>;
struct Call {
    char kind;
    int64_t venue, local;
    Batch levels;
    std::string reason;
    bool operator==(const Call&) const = default;
};
void PrintTo(const Call& c, std::ostream* out) {
    *out << c.kind << "(" << c.venue << ", " << c.local << ", " << testing::PrintToString(c.levels)
         << ", " << c.reason << ")";
}
Call snap(int64_t t, int64_t lag = 0, double b = 1, double a = 2) {
    return {'S', t, t + lag, {{false, 101, a}, {true, 99, b}}, {}};
}
Call update(int64_t t, int64_t lag = 0, Batch levels = {}) {
    return {'U', t, t + lag, std::move(levels), {}};
}
Call invalid(int64_t local) { return {'I', 0, local, {}, "HL discontinuity"}; }

struct Spy {
    std::unique_ptr<BookRecorder> book;
    std::vector<Call> calls;
    int ticks = 0;
    void capture(char kind, const std::string& symbol, int64_t venue, int64_t local,
                 const std::vector<Level>& levels) {
        EXPECT_EQ(symbol, "HL-BTC");
        Call c{kind, venue - Base, local - Base, {}, {}};
        for (auto l : levels) c.levels.emplace_back(l.isBid, l.price, l.size);
        calls.push_back(std::move(c));
    }
    void onSnapshotAt(const std::string& symbol, int64_t venue, int64_t local, std::vector<Level> levels) {
        capture('S', symbol, venue, local, levels);
        book->onSnapshotAt(symbol, venue, local, std::move(levels));
    }
    void onUpdatesAt(const std::string& symbol, int64_t venue, int64_t local, std::vector<Level> levels) {
        capture('U', symbol, venue, local, levels);
        book->onUpdatesAt(symbol, venue, local, std::move(levels));
    }
    void onInvalid(const std::string& symbol, int64_t local, std::string reason) {
        EXPECT_EQ(symbol, "HL-BTC");
        calls.push_back({'I', 0, local - Base, {}, reason});
        book->onInvalid(symbol, local, std::move(reason));
    }
    void onTick(int64_t local) {
        ++ticks;
        book->onTick(local);
    }
    auto snapshotWait(const std::string& symbol) const { return book->snapshotWait(symbol); }
};

struct Column {
    int64_t start;
    uint32_t observed, flags;
    double bidMean = 1, askMean = 2;
};
void checkColumn(const Hmc2Record& r, const Column& c, bool near) {
    EXPECT_EQ(r.bucketStartMs, Base + c.start);
    EXPECT_EQ(r.observedMs, c.observed);
    EXPECT_EQ(r.flags, c.flags);
    EXPECT_EQ(r.header.tfMs, Minute);
    EXPECT_EQ(r.header.priceScale, 10);
    EXPECT_EQ(r.header.rowTickUnits, near ? 10 : 50);
    EXPECT_EQ(r.header.sizeScale.floor, 1e-5);
    EXPECT_EQ(r.header.sizeScale.codesPerOctave, 819);
    // The midpoint is always 100. Check both inclusive zero-row windows
    // independently of the two nonzero rows and their time-weighted sizes.
    EXPECT_EQ(r.bidRowLo, near ? 95 : 5);
    EXPECT_EQ(r.askRowLo, near ? 95 : 5);
    EXPECT_EQ(r.bidRowHi, near ? 105 : 80);
    EXPECT_EQ(r.askRowHi, near ? 105 : 80);
    ASSERT_EQ(r.entries.size(), 2u);
    EXPECT_FALSE(r.entries[0].isAsk);
    EXPECT_TRUE(r.entries[1].isAsk);
    EXPECT_EQ(r.entries[0].row, near ? 99 : 19);
    EXPECT_EQ(r.entries[1].row, near ? 101 : 20);
    EXPECT_EQ(r.entries[0].twapCode, encodeSize(c.bidMean, {1e-5, 819}));
    EXPECT_EQ(r.entries[1].twapCode, encodeSize(c.askMean, {1e-5, 819}));
}

struct Harness {
    QTemporaryDir dir;
    fs::path root;
    Spy spy;
    Delivery<Spy> delivery{spy};
    std::map<fs::path, std::string> files;
    uint64_t index = 0, seq = 0;
    std::optional<Prior> prior;

    explicit Harness(decltype(RecorderConfig::publisher) publish = {}) {
        if (!dir.isValid()) throw std::runtime_error("no temporary HL root");
        root = dir.path().toStdString();
        auto cfg = recorderConfig(root);
        cfg.publisher = std::move(publish);
        spy.book = std::make_unique<BookRecorder>(std::move(cfg));
    }
    void feed(std::initializer_list<Unit> units) {
        for (auto u : units) {
            if (u.tag == Tag::Frame || u.tag == Tag::Rejected) u.position.index = index++;
            for (auto& g : u.gaps) {
                g.after = prior;
                g.revealedAt = u.position;
            }
            if (u.tag == Tag::Frame) {
                auto& f = u.frame;
                if (!u.gaps.empty()) {
                    f.continuity = "sequence";
                    ++seq;
                }
                f.seq = ++seq;
                prior = Prior{u.position, f.recvNs, f.frameMs};
            }
            delivery.apply(u);
        }
    }
    void cutoff(int64_t through, std::optional<int64_t> last) {
        spy.book->drain();
        for (auto name : {"near", "deep"}) {
            auto w = spy.book->watermarks("HL-BTC", name);
            EXPECT_EQ(w.minuteThroughMs, Base + through);
            EXPECT_EQ(w.lastColumnMs, last ? Base + *last : 0);
            EXPECT_EQ(w.hourThroughMs, 0);
        }
    }
    void finish(std::vector<Call> calls, int64_t through, std::vector<Column> columns) {
        EXPECT_EQ(spy.calls, calls);
        EXPECT_EQ(spy.ticks, 0);
        cutoff(through, columns.back().start);
        const auto stats = spy.book->stats();
        EXPECT_EQ(stats.diskErrors, 0u);
        EXPECT_EQ(stats.backwardSteps, 0u);
        EXPECT_EQ(stats.lateEvents, 0u);
        EXPECT_EQ(stats.columnsWritten, 2 * columns.size());
        spy.book.reset(); // Also check for unwanted tail flushes on destruction.
        for (const auto& entry : fs::recursive_directory_iterator(root)) {
            const auto& p = entry.path();
            if (p.extension() != ".hmc2") continue;
            auto parent = p.parent_path().filename();
            EXPECT_TRUE(parent == "near-60000" || parent == "deep-60000") << p;
            std::ifstream in(p, std::ios::binary);
            ASSERT_TRUE(in);
            files[fs::relative(p, root)] = std::string(std::istreambuf_iterator<char>{in}, {});
        }
        for (std::string name : {"near", "deep"}) {
            SCOPED_TRACE(name);
            auto rows = Hmc2Store::readRange(root, "HL-BTC", name, Minute, Base - Day, Base + 2 * Day);
            ASSERT_EQ(rows.size(), columns.size());
            for (size_t i = 0; i < rows.size(); ++i) {
                SCOPED_TRACE(i);
                checkColumn(rows[i], columns[i], name == "near");
            }
        }
    }
};

TEST(DeliveryTest, NoOpAnchorChangingDelays) {
    Harness r;
    r.feed({snapshot(0, 100), delta(5'000, 300, {bid()}), delta(20'000, 8'000, {{1, 999}}),
            gap(), snapshot(40'000, 200), delta(62'000, 0, {bid()})});
    r.finish({snap(0, 100), update(5'000, 300, {{true, 99, 1}}), update(20'000, 8'000),
              invalid(28'000), snap(40'000, 200), update(62'000, 0, {{true, 99, 1}})},
             Minute, {{0, 40'000, PartialSync}});
}

TEST(DeliveryTest, PartialMinute) {
    Harness r;
    r.feed({snapshot(12'345, 900), delta(62'000)});
    r.finish({snap(12'345, 900), update(62'000)}, Minute, {{0, 47'655, PartialSync}});
}

TEST(DeliveryTest, MissingMinute) {
    Harness r;
    r.feed({snapshot(0), delta(Minute), gap(), snapshot(2 * Minute), delta(182'000)});
    r.finish({snap(0), update(Minute), invalid(Minute), snap(2 * Minute), update(182'000)},
             3 * Minute, {{0, Minute, kResynced}, {2 * Minute, Minute, kResynced}});
}

TEST(DeliveryTest, RecoveryBeforeLateness) {
    Harness r;
    r.feed({snapshot(0), delta(50'000), gap(), snapshot(61'999, 500)});
    r.cutoff(0, {});
    EXPECT_EQ(r.spy.book->stats().columnsWritten, 0u);
    r.feed({delta(62'000, 500)});
    r.cutoff(Minute, 0);
    r.feed({delta(122'000)});
    r.finish({snap(0), update(50'000), invalid(50'000), snap(61'999, 500), update(62'000, 500),
              update(122'000)}, 2 * Minute, {{0, 50'000, PartialSync}, {Minute, 58'001, PartialSync}});
}

TEST(DeliveryTest, OutageWithoutRecovery) {
    Harness r;
    r.feed({snapshot(0), delta(121'999, 4'000), gap(), delta(Hour)});
    r.finish({snap(0), update(121'999, 4'000), invalid(125'999)}, Minute, {{0, Minute, kResynced}});
}

TEST(DeliveryTest, InvalidClockThenWholeBook) {
    Harness r;
    r.feed({snapshot(0, 100), delta(10'000, 900), badClock(delta(20'000, 500, {bid(3)})),
            delta(30'000, 100, {ask(4)}), delta(62'000)});
    r.finish({snap(0, 100), update(10'000, 900), invalid(10'900), snap(30'000, 100, 3, 4),
              update(62'000)}, Minute, {{0, 40'000, PartialSync, 2.5, 3.5}});
}

TEST(DeliveryTest, InvalidClockThenSequenceBreak) {
    Harness r;
    auto y = gap(delta(30'000));
    y.frame.anchored = false;
    r.feed({snapshot(0), delta(10'000, 100), badClock(delta(20'000, 0, {bid(3)})), y,
            delta(35'000), snapshot(40'000), delta(62'000)});
    r.finish({snap(0), update(10'000, 100), invalid(10'100), snap(40'000), update(62'000)},
             Minute, {{0, 30'000, PartialSync}});
}

TEST(DeliveryTest, IgnoredDeltaThenDelayedRecovery) {
    Harness r;
    r.feed({snapshot(0), delta(10'000, 200), gap(), delta(20'000, 57'000)});
    r.cutoff(0, {});
    r.feed({snapshot(71'000, 8'000), delta(122'000)});
    r.finish({snap(0), update(10'000, 200), invalid(10'200), snap(71'000, 8'000), update(122'000)},
             2 * Minute, {{0, 10'000, PartialSync}, {Minute, 49'000, PartialSync}});
}

TEST(DeliveryTest, StaleRecovery) {
    Harness r;
    // Venue time is ahead of the anchor. Only start-ok can reject this snapshot.
    r.feed({snapshot(0), delta(10'000), gap(snapshot(20'000, 2 * Hour, 3))});
    r.cutoff(0, {});
    r.feed({delta(2 * Hour + 25'000, 500), delta(2 * Hour + 62'000)});
    r.finish({snap(0), update(10'000), invalid(10'000), snap(2 * Hour + 25'000, 500, 3),
              update(2 * Hour + 62'000)}, 2 * Hour + Minute,
             {{0, 10'000, PartialSync}, {2 * Hour, 35'000, PartialSync, 3}});
}

TEST(DeliveryTest, StaleFirst) {
    Harness r;
    r.feed({snapshot(0, 2 * Hour), delta(2 * Hour + 5'000), delta(2 * Hour + 62'000)});
    // Like the reducer, bucket by receipt hour even when venue time is stale.
    EXPECT_TRUE(r.delivery.timeCounters().contains({"order_book", 7, Base / Hour + 2}));
    r.finish({snap(2 * Hour + 5'000), update(2 * Hour + 62'000)}, 2 * Hour + Minute,
             {{2 * Hour, 55'000, PartialSync}});
}

TEST(DeliveryTest, ForwardBoundary) {
    Harness r;
    r.feed({snapshot(0), delta(10'000, -5'000), delta(20'000, -5'001, {bid(3)}),
            delta(30'000), delta(62'000)});
    r.finish({snap(0), update(10'000, -5'000), invalid(5'000), snap(30'000, 0, 3), update(62'000)},
             Minute, {{0, 40'000, PartialSync, 2.5}});
}

TEST(DeliveryTest, StartBoundary) {
    Harness r;
    r.feed({snapshot(0, 10'000), delta(10'000, 500), gap(), snapshot(15'000, 10'001),
            delta(20'000, 10'001, {bid(3)}), delta(30'000, 10'000), delta(62'000)});
    ASSERT_TRUE(r.delivery.timeCounters().contains({"order_book", 7, Base / Hour}));
    const auto& counts = r.delivery.timeCounters().at({"order_book", 7, Base / Hour});
    EXPECT_EQ(counts.staleStart, 2u);
    EXPECT_EQ(counts.notTimeOk, 0u);
    r.finish({snap(0, 10'000), update(10'000, 500), invalid(10'500), snap(30'000, 10'000, 3),
              update(62'000)}, Minute, {{0, 40'000, PartialSync, 2.5}});
}

TEST(DeliveryTest, SubmillisecondReceipt) {
    Harness r;
    auto stale = snapshot(0, 10'000);
    ++stale.frame.recvNs;
    auto good = delta(15'000, 1);
    good.frame.recvNs += 999'999;
    r.feed({stale, good, gap(), snapshot(30'000), delta(62'000)});
    r.finish({snap(15'000, 1), invalid(15'001), snap(30'000), update(62'000)},
             Minute, {{0, 30'000, PartialSync}});
}

TEST(DeliveryTest, ContiguousDelayedBurst) {
    Harness r;
    r.feed({snapshot(0), delta(5'000, 57'000, {bid(3)}), delta(10'000, 52'001, {bid()}),
            snapshot(15'000, 47'002), delta(62'000, 500)});
    r.finish({snap(0), update(5'000, 57'000, {{true, 99, 3}}), update(10'000, 52'001, {{true, 99, 1}}),
              snap(15'000, 47'002), update(62'000, 500)}, Minute, {{0, Minute, kResynced, 7. / 6}});
}

TEST(DeliveryTest, MidnightRegression) {
    Harness r;
    r.feed({snapshot(-Minute), delta(-900, 500), snapshot(-2'000, 2'100, 3),
            delta(3'000, 100), delta(62'000)});
    r.finish({snap(-Minute), update(-900, 500), invalid(-400), snap(3'000, 100, 3), update(62'000)},
             Minute, {{-Minute, 59'100, PartialSync}, {0, 57'000, PartialSync, 3}});
}

TEST(DeliveryTest, InvalidFirstClock) {
    Harness r;
    r.feed({badClock(snapshot(0)), delta(20'000), delta(62'000)});
    r.finish({snap(20'000), update(62'000)}, Minute, {{0, 40'000, PartialSync}});
}

TEST(DeliveryTest, RepeatedInvalidClocks) {
    Harness r;
    r.feed({snapshot(0), delta(10'000), badClock(delta(20'000)), badClock(snapshot(30'000, 0, 3)),
            badClock(delta(35'000, 0, {ask(4)})), delta(40'000), delta(62'000)});
    ASSERT_TRUE(r.delivery.timeCounters().contains({"order_book", 7, Base / Hour}));
    const auto& counts = r.delivery.timeCounters().at({"order_book", 7, Base / Hour});
    EXPECT_EQ(counts.notTimeOk, 3u);
    EXPECT_EQ(counts.staleStart, 0u);
    r.finish({snap(0), update(10'000), invalid(10'000), snap(40'000, 0, 3, 4), update(62'000)},
             Minute, {{0, 30'000, PartialSync, 7. / 3, 10. / 3}});
}

TEST(DeliveryTest, DayAhead) {
    Harness r;
    r.feed({snapshot(0), delta(10'000), delta(Day + 15'000, -Day), delta(20'000), delta(62'000)});
    r.finish({snap(0), update(10'000), invalid(10'000), snap(20'000), update(62'000)},
             Minute, {{0, 50'000, PartialSync}});
}

TEST(DeliveryTest, EqualVenueTimes) {
    Harness r;
    r.feed({snapshot(0), delta(20'000), delta(20'000, 500, {bid(3)}), gap(),
            snapshot(20'000, 600, 3), delta(62'000)});
    r.finish({snap(0), update(20'000), update(20'000, 500, {{true, 99, 3}}), invalid(20'500),
              snap(20'000, 600, 3), update(62'000)}, Minute, {{0, Minute, kResynced, 7. / 3}});
}

TEST(DeliveryTest, PrecautionaryWaitThenRefill) {
    // Hold the delayed worker inside its first committed publication. The
    // entire one-sided interval and refill queue behind it. In the fast run
    // the producer sees an actual wait at the same point in the input.
    std::promise<void> entered, release;
    auto released = release.get_future();
    Harness slow([&](auto) {
        if (!released.valid()) return;
        entered.set_value();
        released.get();
    });
    Harness fast;
    const auto first = {snapshot(0), delta(62'000)};
    const auto oneSided = {delta(65'000, 0, {{1, 2}}), delta(96'000)};
    const auto refill = {delta(100'000, 0, {ask()}), delta(122'000)};
    fast.feed(first);
    fast.feed(oneSided);
    fast.spy.book->drain();
    const auto wait = fast.spy.snapshotWait(Product);
    EXPECT_FALSE(wait.upstream);
    EXPECT_EQ(wait.reason, "unobserved suspect");
    fast.feed(refill);
    fast.spy.book->drain();
    EXPECT_TRUE(fast.spy.snapshotWait(Product).reason.empty());

    slow.feed(first);
    EXPECT_EQ(entered.get_future().wait_for(std::chrono::seconds(30)), std::future_status::ready);
    slow.feed(oneSided);
    EXPECT_TRUE(slow.spy.snapshotWait(Product).reason.empty());
    slow.feed(refill);
    release.set_value();

    for (Harness* r : {&fast, &slow})
        r->finish({snap(0), update(62'000), update(65'000, 0, {{false, 101, 0}}), update(96'000),
                   update(100'000, 0, {{false, 101, 2}}), update(122'000)}, 2 * Minute,
                  {{0, Minute, kResynced}, {Minute, 25'000, kPartial}});
    EXPECT_EQ(fast.spy.calls, slow.spy.calls);
    EXPECT_EQ(fast.files.size(), 2u);
    EXPECT_EQ(fast.files, slow.files);
}

TEST(DeliveryTest, SnapshotWithoutMidpoint) {
    Harness r;
    auto single = snapshot(20'000);
    single.frame.rows = {bid()};
    r.feed({snapshot(0), single});
    r.spy.book->drain();
    EXPECT_EQ(r.spy.snapshotWait(Product).reason, "missing two-sided mid");
    // Unlike a one-sided update, this snapshot invalidates the recorder.
    // Delivery continues, but the refill cannot restart observation by itself.
    r.feed({delta(30'000, 0, {ask()}), snapshot(40'000), delta(62'000)});
    r.finish({snap(0), {'S', 20'000, 20'000, {{true, 99, 1}}, {}},
              update(30'000, 0, {{false, 101, 2}}), snap(40'000), update(62'000)},
             Minute, {{0, 40'000, PartialSync}});
}

TEST(DeliveryTest, ZeroTicks) {
    Harness r;
    auto rejected = rejection();
    rejected.rejection.recvNs = (Base + Hour) * 1'000'000ULL;
    auto unanchored = delta(Hour);
    unanchored.frame.anchored = false;
    r.feed({snapshot(0), rejected, unanchored, delta(62'000)});
    r.finish({snap(0), update(62'000)}, Minute, {{0, Minute, kResynced}});
}

TEST(DeliveryTest, MinuteFilesOnly) {
    Harness r;
    r.feed({snapshot(Hour - Minute), delta(Hour + 2'000)});
    r.finish({snap(Hour - Minute), update(Hour + 2'000)}, Hour, {{Hour - Minute, Minute, kResynced}});
    EXPECT_EQ(r.files.size(), 2u);
}

TEST(DeliveryTest, TableLoss) {
    Unit torn, missing, refused, cutover;
    torn.tag = Tag::End;
    torn.status = FileStatus::Torn;
    missing.tag = Tag::Missing;
    refused.tag = Tag::Refused;
    cutover.tag = Tag::Cutover;
    for (auto loss : {torn, missing, refused, cutover, delta(15'000, 0, {bid(0)}), gap()}) {
        SCOPED_TRACE(int(loss.tag));
        Harness r;
        r.feed({snapshot(0), delta(10'000), loss});
        // The regressing snapshot below could otherwise mask a missed invalidation.
        EXPECT_EQ(r.spy.calls, (std::vector<Call>{snap(0), update(10'000), invalid(10'000)}));
        r.feed({delta(18'000), snapshot(9'000, 10'000), snapshot(30'000), delta(62'000)});
        r.finish({snap(0), update(10'000), invalid(10'000), snap(30'000), update(62'000)},
                 Minute, {{0, 40'000, PartialSync}});
    }
}
} // namespace
