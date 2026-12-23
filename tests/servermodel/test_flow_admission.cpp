// Synthetic RAWL2 and archive-only trade-fill fixtures. No network or live data.
#include "servermodel/FlowChunkStore.hpp"
#include "flow/TradeFill.hpp"
#include "flow/FlowAdmission.hpp"
#include "roller/fixtures/FlowJournal.hpp"
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <fstream>
#include <utility>

namespace {
using namespace flow_fixture;
namespace fs = std::filesystem;
namespace chunks = sentinel::flow::chunks;
namespace fill = sentinel::flow::fill;
using chunks::Status;
using recording::FlowStore;
using recording::FlowChunkStore;
constexpr int64_t Day = 24 * Hour, W = 5 * Minute;
const std::string Product = "BTC-USD", Id = "coinbase:" + Product;

struct FlowAdmission : testing::Test {
    QTemporaryDir temp;
    fs::path base = temp.path().toStdString(), raw = base / "raw", fills = base / "fills";
    FlowStore::Options src;
    FlowChunkStore::Options opt;
    std::unique_ptr<FlowStore> store;
    std::unique_ptr<FlowChunkStore> worker;
    void SetUp() override {
        ASSERT_TRUE(temp.isValid());
        fs::create_directory(raw);
        fs::create_directory(base / "hmc");
        src.journalRoot = raw; src.hmc2Root = base / "hmc"; src.root = base / "fld";
        src.tradeFillRoot = fills; src.fixtureTradeFillsForTest = true;
        src.symbols = {Product}; src.lowerPriority = false;
        src.nowMs = [] { return Epoch + 3 * Day; };
        src.hourThrough = [](const auto&) { return Epoch + Day; };
        opt.root = base / "flc"; opt.lowerPriority = false;
    }
    void restart() {
        worker.reset();
        store = std::make_unique<FlowStore>(src);
        worker = std::make_unique<FlowChunkStore>(*store, opt);
    }
    void pass() {
        if (!worker) restart();
        ASSERT_EQ(worker->runPass().failed, 0u);
    }
    chunks::ChunkData hour(int64_t at) {
        const auto start = Epoch + at / Hour * Hour;
        const auto data = worker->read(Id, Minute, start);
        if (!data) throw std::runtime_error("missing test hour");
        return chunks::toData(chunks::decode(data->bytes, Minute, start, 60, false, uint64_t(1) << data->stepExponent));
    }
    Status status(int64_t at) {
        const auto slot = (at % Hour) / Minute;
        for (const auto& run : hour(at).coverage)
            if (run.fromSlot <= slot && run.toSlot > slot) return run.status;
        return Status::Building;
    }
    static fill::Execution exec(int64_t t, uint64_t id) {
        return {id, Epoch + t, 100000, 0.1, sentinel::flow::Side::Sell};
    }
    fill::Result fillGap(int64_t left, int64_t middle, int64_t right, std::string time = {}, uint64_t id = 11,
                         std::string endpoint = {}, std::string rightEndpoint = {}) {
        const fill::Gap gap{Product, exec(left, id - 1), exec(right, id + 1)};
        int64_t clock = Epoch + 4 * Day;
        fill::Fixture fixture{
            [&](const fill::Request&) {
                json rows = json::array();
                for (const auto& e : {gap.b, exec(middle, id), gap.a}) {
                    rows.push_back({{"trade_id", e.id}, {"price", "100000"}, {"size", "0.1"}, {"side", "buy"},
                                    {"time", e.id == id && !time.empty() ? time :
                                        e.id == id - 1 && !endpoint.empty() ? iso(left).substr(0, 19) + endpoint :
                                        e.id == id + 1 && !rightEndpoint.empty() ? iso(right).substr(0, 19) + rightEndpoint :
                                        iso(e.ms - Epoch)}});
                }
                return CoinbaseTradePage{200, rows.dump(), std::to_string(id - 1)};
            },
            [&] { return clock; }, [&](auto delay, auto) { clock += delay.count(); }
        };
        return fill::replay(fills, std::span(&gap, 1), fixture).at(0);
    }
    FlowChunkStore::HourResult evidence(int64_t t = 0) {
        const auto archive = store->archive(Product);
        const auto grid = store->gridFor(Product, Epoch + t / Day * Day, *archive.catalog);
        return worker->buildHour(Product, Epoch + t / Hour * Hour, grid, *archive.catalog, {}, true);
    }
    static json print(int64_t t, uint64_t id, double price = 100000) {
        return trade(t, std::to_string(id), price);
    }
};

TEST_F(FlowAdmission, VerifiedEndpointIsEvidenceNotAnAcceptedFill) {
    for (const auto& [ws, expected] : std::array<std::pair<const char*, bool>, 5>{{
        {".100000Z", true}, {".100001Z", false}, {".100002Z", false},
        {".099999Z", false}, {".099998Z", false},
    }}) {
        SCOPED_TRACE(ws);
        worker.reset(); store.reset();
        const auto dir = base / (std::string("bound") + ws);
        fs::create_directory(dir);
        raw = src.journalRoot = dir / "raw";
        fills = src.tradeFillRoot = dir / "fills";
        opt.root = dir / "flc";
        fs::create_directory(raw);
        auto first = print(100, 10);
        first["time"] = iso(0).substr(0, 19) + ws;
        Journal j(raw);
        j.snapshot(0);
        j.trades(100, {first});
        j.trades(2 * Minute, {print(2 * Minute, 12)});
        j.heartbeat(Hour + W); j.close();
        const auto rest = std::string_view(ws) == ".099999Z" ? ".100000Z" : ".100001Z";
        ASSERT_EQ(fillGap(100, Minute, 2 * Minute, {}, 11, rest).filled, 1u);
        pass();
        const auto ev = evidence();
        const bool compatible = expected || std::string_view(ws) == ".100001Z";
        EXPECT_EQ(status(0), Status::Partial); // no left witness
        EXPECT_EQ(status(Minute), compatible ? Status::Complete : Status::Partial);
        EXPECT_EQ(ev.timingDifferences, 0u);
        EXPECT_EQ(ev.endpointTimingDifferences, expected ? 1u : 0u);
        EXPECT_EQ(ev.accepted.size(), 2u);
        EXPECT_EQ(ev.admitted.size(), compatible ? 3u : 2u);
    }
}

TEST_F(FlowAdmission, PepeNextHourRepeatsMustMatchTheFirstWsCopyExactly) {
    // A 22:55:26 snapshot carries a late-only 22:49 execution and an accepted
    // 22:50 endpoint. Both recur in 23:08 and 23:12 reconnect snapshots.
    constexpr int64_t left = 49 * Minute + 4'159, inside = 49 * Minute + 53'725, right = 50 * Minute + 10'505;
    struct Case { bool first, repeated, lateFirst, lateRepeated; };
    int n = 0;
    for (const auto& [first, repeated, lateFirst, lateRepeated] : std::array<Case, 6>{{
             {true, true, true, true}, {false, false, false, false},
             {true, false, true, true}, {false, true, true, true},
             {true, true, true, false}, {true, true, false, true}}}) {
        SCOPED_TRACE(n);
        worker.reset(); store.reset();
        const auto dir = base / std::to_string(n++);
        raw = src.journalRoot = dir / "raw";
        fills = src.tradeFillRoot = dir / "fills";
        opt.root = dir / "flc";
        fs::create_directories(raw);
        const auto snapshot = [&](bool endpointDiffers, bool lateDiffers) {
            auto late = print(inside, 11), bound = print(right, 12);
            late["time"] = iso(inside).substr(0, 19) + (lateDiffers ? ".725585Z" : ".725586Z");
            bound["time"] = iso(right).substr(0, 19) + (endpointDiffers ? ".505735Z" : ".505736Z");
            return std::vector<json>{late, bound};
        };
        Journal j(raw);
        j.snapshot(0);
        j.trades(48 * Minute, {print(48 * Minute, 9)});
        j.trades(left, {print(left, 10)});
        j.trades(55 * Minute + 26'015, snapshot(first, lateFirst), true);
        j.trades(55 * Minute + 27'000, {print(55 * Minute, 13)});
        j.heartbeat(Hour + W);
        for (const auto at : {Hour + 8 * Minute + 25'444, Hour + 12 * Minute + 32'120}) {
            j.reconnect(at - 50);
            j.trades(at, snapshot(repeated, lateRepeated), true);
        }
        j.heartbeat(2 * Hour + W); j.close();
        ASSERT_EQ(fillGap(left, inside, right, iso(inside).substr(0, 19) + ".725586Z", 11, {}, ".505736Z").filled, 1u);
        pass();
        const auto compatible = first == repeated && lateFirst == lateRepeated;
        const auto ev = evidence();
        EXPECT_EQ(ev.accepted.size(), 4u);
        EXPECT_EQ(ev.admitted.size(), compatible ? 5u : 4u);
        EXPECT_EQ(ev.endpointTimingDifferences, first ? 1u : 0u);
        EXPECT_EQ(ev.timingDifferences, compatible && lateFirst ? 1u : 0u);
        EXPECT_EQ(status(inside), compatible ? Status::Complete : Status::Partial);
        EXPECT_EQ(status(right), compatible ? Status::Complete : Status::Partial);
        restart(); worker->initialize();
        EXPECT_EQ(status(inside), compatible ? Status::Complete : Status::Partial);
        EXPECT_EQ(status(right), compatible ? Status::Complete : Status::Partial);
    }
}

TEST_F(FlowAdmission, LeadingMinutesBefore0453RemainPartial) {
    Journal j(raw);
    const auto start = 4 * Hour + 53 * Minute;
    j.snapshot(start);
    j.trades(start + 100, {print(start, 10)});
    j.trades(start + Minute, {print(start + Minute, 11)});
    j.trades(start + 2 * Minute, {print(start + 2 * Minute, 12)});
    j.heartbeat(5 * Hour + W); j.close();
    pass();
    EXPECT_EQ(status(4 * Hour + 32 * Minute), Status::Partial);
    EXPECT_EQ(status(4 * Hour + 52 * Minute), Status::Partial);
    EXPECT_EQ(status(start), Status::Partial); // exactly at .000 is still inside the open edge
    EXPECT_EQ(status(start + Minute), Status::Complete);
    EXPECT_EQ(status(start + 2 * Minute), Status::Partial);
}

TEST_F(FlowAdmission, DogeLateOnlyOneMicrosecondAcrossMillisecond) {
    const std::string product = "DOGE-USD";
    src.symbols = {product};
    const int64_t time = 1'797'355'616'958, at = time - Epoch;
    const int64_t day = time / Day * Day, hour = time / Hour * Hour;
    ASSERT_EQ(iso(at), "2026-12-15T17:26:56.958Z");
    const auto doge = [&](int64_t rel, uint64_t id, std::string size) {
        auto t = trade(rel, std::to_string(id), .04463, "BUY", product);
        t["size"] = size;
        if (rel == at - 1) t["time"] = "2026-12-15T17:26:56.957999Z";
        return t;
    };
    Journal j(raw, product, "1", "0.04462", "0.04464", "0.00001");
    j.snapshot(hour - Epoch);
    j.trades(at - Minute, {doge(at - Minute, 176666904, "1")});
    j.trades(at - 100, {doge(at - 100, 176666905, "1")});
    j.trades(at + 100, {doge(at + 100, 176666908, "1")});
    j.trades(at + Minute, {doge(at + Minute, 176666909, "1")});
    j.trades(at + W + Minute, {doge(at - 1, 176666907, "216"), doge(at - 1, 176666906, "27")});
    j.heartbeat(hour + Hour + W - Epoch); j.close();
    const fill::Gap gap{product, {176666905, time - 100, .04463, 1, sentinel::flow::Side::Sell},
                                 {176666908, time + 100, .04463, 1, sentinel::flow::Side::Sell}};
    int64_t now = Epoch;
    fill::Fixture fixture{
        [&](const auto&) {
            auto rows = json::array();
            for (uint64_t id = gap.b.id; id >= gap.a.id; --id)
                rows.push_back({{"trade_id", id}, {"product_id", product}, {"price", "0.04463"},
                    {"size", id == 176666906 ? "27" : id == 176666907 ? "216" : "1"}, {"side", "buy"},
                    {"time", iso(id == gap.b.id ? at + 100 : id == gap.a.id ? at - 100 : at)}});
            return CoinbaseTradePage{200, rows.dump(), std::to_string(gap.a.id)};
        },
        [&] { return now; }, [&](auto delay, auto) { now += delay.count(); }
    };
    auto result = fill::replay(fills, std::span(&gap, 1), fixture).at(0);
    ASSERT_EQ(result.filled, 2u) << result.error;
    pass();
    const auto archive = store->archive(product);
    const auto grid = store->gridFor(product, day, *archive.catalog);
    const auto ev = worker->buildHour(product, hour, grid, *archive.catalog, {}, true);
    EXPECT_EQ(ev.timingDifferences, 2u);
    ASSERT_EQ(ev.excluded.size(), 2u);
    ASSERT_EQ(ev.admitted.size(), 6u);
    for (size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(ev.excluded[i].exchangeMs, time - 1);
        EXPECT_EQ(ev.admitted[i + 2].exchangeMs, time);
        EXPECT_EQ(ev.admitted[i + 2].id, std::to_string(176666906 + i));
        EXPECT_EQ(ev.admitted[i + 2].size, i == 0 ? 27 : 216);
        EXPECT_EQ(ev.admitted[i + 2].side, sentinel::flow::Side::Sell);
    }
    const auto second = time / 1000 * 1000;
    const auto reply = store->buildWindow(product, second, second + 1000);
    ASSERT_FALSE(reply.bars.empty());
    EXPECT_EQ(reply.bars.front().count, 3u);
    EXPECT_EQ(reply.ranges.at(0).status, "complete");
}

TEST_F(FlowAdmission, RawTimesAndAdmissionDirectionGuardMicrosecondTolerance) {
    struct Variation {
        const char* ws;
        const char* rest;
        bool late, matched;
    };
    for (const auto& v : std::array<Variation, 7>{{
        {".957001Z", ".957002Z", true, true},
        {".957001Z", ".957002Z", false, false},
        {".957002Z", ".957001Z", true, false},
        {".957998Z", ".958Z", true, false},
        {".957999001Z", ".958Z", true, false},
        {".999999Z", ".000Z", true, false},
        {".957999Z", ".958Z", false, false},
    }}) {
        SCOPED_TRACE(std::string(v.ws) + " -> " + v.rest);
        worker.reset(); store.reset();
        const auto dir = base / (std::string(v.ws) + v.rest + std::to_string(v.late));
        fs::create_directory(dir);
        raw = src.journalRoot = dir / "raw";
        fills = src.tradeFillRoot = dir / "fills";
        opt.root = dir / "flc";
        fs::create_directory(raw);
        const auto sec = Minute;
        const auto crossing = std::string_view(v.rest) == ".000Z";
        const auto rest = sec + (crossing ? 1000 : std::string_view(v.rest) == ".958Z" ? 958 : 957);
        auto t = print(sec + 957, 11);
        t["time"] = iso(sec).substr(0, 19) + v.ws;
        Journal j(raw);
        j.snapshot(0);
        j.trades(100, {print(100, 10)});
        if (!v.late) j.trades(sec + 1000, {t});
        j.trades(2 * Minute, {print(2 * Minute, 12)});
        if (v.late) j.trades(8 * Minute, {t});
        j.heartbeat(Hour + W); j.close();
        ASSERT_EQ(fillGap(100, rest, 2 * Minute, iso(rest).substr(0, 19) + v.rest).filled, 1u);
        pass();
        EXPECT_EQ(status(Minute), v.matched ? Status::Complete : Status::Partial);
        EXPECT_EQ(evidence().timingDifferences, v.matched ? 1u : 0u);
        EXPECT_EQ(evidence().admitted.size(), v.matched || !v.late ? 3u : 2u);
    }
}

TEST_F(FlowAdmission, ContinuousReconnectAndQuietMinutesNeedBothBounds) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(Minute, {print(Minute, 10)});
    j.reconnect(2 * Minute);
    j.trades(4 * Minute, {print(4 * Minute, 11), print(Minute, 10)}, true);
    j.heartbeat(Hour + W); j.close();
    pass();
    EXPECT_EQ(status(0), Status::Partial);
    EXPECT_EQ(status(Minute), Status::Partial);
    EXPECT_EQ(status(2 * Minute), Status::Complete);
    EXPECT_EQ(status(3 * Minute), Status::Complete);
    EXPECT_EQ(status(4 * Minute), Status::Partial);
    EXPECT_EQ(status(5 * Minute), Status::Partial);
    EXPECT_EQ(hour(0).count, (std::vector<uint32_t>{1, 1}));
}

TEST_F(FlowAdmission, DuplicateConflictAndBuilderRejectAreLocal) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 10)});
    j.trades(Minute, {print(Minute, 11)});
    j.trades(2 * Minute, {print(2 * Minute, 11, 100001)});
    j.trades(3 * Minute, {print(3 * Minute, 12)});
    auto rejected = trade(4 * Minute, "invalid", 100000);
    rejected["size"] = "0";
    j.trades(4 * Minute, {rejected});
    j.trades(5 * Minute, {print(5 * Minute, 13)});
    j.heartbeat(Hour + W); j.close();
    pass();
    EXPECT_EQ(status(0), Status::Partial);
    EXPECT_EQ(status(Minute), Status::Partial);
    EXPECT_EQ(status(2 * Minute), Status::Partial);
    EXPECT_EQ(status(3 * Minute), Status::Complete);
    EXPECT_EQ(status(4 * Minute), Status::Partial);
    EXPECT_EQ(status(5 * Minute), Status::Partial);
}

TEST_F(FlowAdmission, SolLastTradeInsideMinuteNeedsLaterHourWitness) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(Hour - 3 * Minute, {print(Hour - 3 * Minute, 367019743)});
    j.trades(Hour - 11'318, {print(Hour - 11'318, 367019744)});
    j.trades(Hour + 3'174, {print(Hour + 3'174, 367019786)});
    j.heartbeat(Hour + W); j.writer.flush();
    pass();
    EXPECT_EQ(status(Hour - 2 * Minute), Status::Complete);
    EXPECT_EQ(status(Hour - Minute), Status::Partial);
    j.trades(Hour + 6 * Minute, {print(Hour + 6 * Minute, 367019787)});
    j.heartbeat(2 * Hour + W); j.close();
    pass();
    EXPECT_EQ(status(Hour - 2 * Minute), Status::Complete);
    EXPECT_EQ(status(Hour - Minute), Status::Partial);
    EXPECT_EQ(status(Hour), Status::Partial);
    EXPECT_EQ(status(Hour + Minute), Status::Complete);
}

TEST_F(FlowAdmission, OpenGapCoversBothSidesOfMidnight) {
    Journal j(raw);
    j.snapshot(Day - Hour);
    j.trades(Day - Minute, {print(Day - Minute, 10)});
    j.trades(Day + Minute, {print(Day + Minute, 15)});
    j.heartbeat(Day + Hour + W); j.close();
    pass();
    EXPECT_EQ(status(Day - Minute), Status::Partial);
    EXPECT_EQ(status(Day), Status::Partial);
    EXPECT_EQ(status(Day + Minute), Status::Partial);
}
TEST_F(FlowAdmission, CachedSecondTapeRefusesChangedRawSourceUntilRevalidated) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 10)});
    j.trades(Minute, {print(Minute, 11)});
    j.trades(2 * Minute, {print(2 * Minute, 12)});
    j.heartbeat(Hour + W); j.close();
    size_t records = 0;
    src.afterRecordForTest = [&](std::stop_token) { ++records; };
    pass();
    auto replay = [&] { return store->buildWindow(Product, Epoch + Minute, Epoch + Minute + 1000); };
    ASSERT_EQ(replay().bars.size(), 1u);
    const auto scanned = records;
    EXPECT_EQ(replay().bars.size(), 1u);
    EXPECT_LE(records, scanned + 1); // optional grid snapshot, never the hour's trades
    const auto path = raw / Product / "2027" / "01" / "01" / "01.rawl2";
    ASSERT_TRUE(fs::is_regular_file(path));
    // A time-only change keeps a valid terminal prefix. Require a scan to
    // re-prove it, independent of the grid reader's own damage checks.
    const auto before = records;
    fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(1));
    EXPECT_EQ(replay().bars.size(), 1u);
    EXPECT_GE(records - before, 3u);
    fs::resize_file(path, fs::file_size(path) / 2);
    EXPECT_THROW(replay(), std::runtime_error);
}
TEST_F(FlowAdmission, LateOnlyRestoresSingleMinuteAndRefetchesSeconds) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 10)});
    j.trades(2 * Minute, {print(2 * Minute, 12)});
    j.trades(8 * Minute, {print(Minute, 11)});
    j.heartbeat(Hour + W); j.close();
    pass();
    ASSERT_EQ(status(Minute), Status::Partial);
    const auto first = store->buildWindow(Product, Epoch + Minute, Epoch + Minute + 1000);
    EXPECT_TRUE(first.bars.empty());
    ASSERT_EQ(fillGap(100, Minute, 2 * Minute).filled, 1u);
    pass();
    const auto second = store->buildWindow(Product, Epoch + Minute, Epoch + Minute + 1000);
    EXPECT_GT(second.secondRevision, first.secondRevision);
    EXPECT_EQ(status(Minute), Status::Complete);
    ASSERT_EQ(second.bars.size(), 1u);
    EXPECT_EQ(second.bars[0].count, 1u);
    EXPECT_EQ(second.bars[0].sellVol, hour(0).sellVol.at(1));
    EXPECT_EQ(second.ranges.at(0).status, "complete");
    const auto ev = evidence();
    ASSERT_EQ(ev.admitted.size(), 3u);
    EXPECT_EQ(ev.accepted.size(), 2u);
    EXPECT_EQ(ev.excluded.size(), 1u);
    EXPECT_EQ(ev.admitted[1].id, "11");
    EXPECT_EQ(ev.timingDifferences, 0u);
    const auto file = worker->filePath(Id, Epoch);
    auto index = file; index.replace_extension(".idgaps.json");
    auto times = [&] {
        std::vector<fs::file_time_type> result;
        for (const auto& p : {file, index, fs::path(file.string() + ".loc"), file.parent_path() / "epoch"})
            result.push_back(fs::last_write_time(p));
        return result;
    };
    const auto initial = times();
    pass();
    EXPECT_EQ(initial, times());
    restart();
    pass();
    EXPECT_EQ(initial, times());
    EXPECT_EQ(status(Minute), Status::Complete);
    const auto body = fills / "coinbase" / Product / "10-12.r1.jsonl";
    std::ofstream(body, std::ios::app) << "damage";
    pass();
    EXPECT_EQ(status(Minute), Status::Partial);
    EXPECT_EQ(evidence().admitted.size(), 2u);
    restart(); pass();
    EXPECT_EQ(status(Minute), Status::Partial);
}

TEST_F(FlowAdmission, LateOnlyNextHourMismatchBlocksBothMinutes) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(Hour - 3 * Minute, {print(Hour - 3 * Minute, 10)});
    j.trades(Hour + 2 * Minute, {print(Hour + 2 * Minute, 12)});
    j.trades(Hour + 6 * Minute + 39'000, {print(Hour - Minute, 11, 100001)});
    j.heartbeat(2 * Hour + W); j.close();
    ASSERT_EQ(fillGap(Hour - 3 * Minute, Hour - Minute, Hour + 2 * Minute).filled, 1u);
    pass();
    EXPECT_EQ(status(Hour - Minute), Status::Partial);
    EXPECT_EQ(evidence().admitted.size(), 1u);
}

TEST_F(FlowAdmission, AcceptedAtNextHourSuppressesRestAndConflictsBothWays) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(Hour - 2 * Minute, {print(Hour - 2 * Minute, 9)});
    j.trades(Hour - 100, {print(Hour - 100, 10)});
    j.trades(Hour + 1, {print(Hour + 1, 11)});
    j.trades(Hour + Minute, {print(Hour + Minute, 12)});
    j.trades(Hour + 2 * Minute, {print(Hour + 2 * Minute, 13)});
    j.heartbeat(2 * Hour + W); j.close();
    pass();
    EXPECT_EQ(status(Hour - 1), Status::Complete);
    ASSERT_EQ(fillGap(Hour - 100, Hour - 1, Hour + Minute).filled, 1u);
    pass();
    EXPECT_EQ(status(Hour - 1), Status::Partial);
    EXPECT_EQ(status(Hour), Status::Partial);
    EXPECT_EQ(status(Hour + Minute), Status::Complete);
    EXPECT_EQ(evidence().admitted.size(), 2u);
    const auto ev = evidence(Hour);
    ASSERT_EQ(ev.admitted.size(), 3u);
    EXPECT_EQ(ev.admitted[0].id, "11");
    EXPECT_EQ(ev.admitted[0].exchangeMs, Epoch + Hour + 1);
}

TEST_F(FlowAdmission, CorruptNeighbourWithholdsDependentDayOnRestart) {
    Journal j(raw);
    j.snapshot(Day - Hour);
    j.trades(Day - 2 * Minute, {print(Day - 2 * Minute, 9)});
    j.trades(Day - Minute, {print(Day - Minute, 10)});
    j.trades(Day + Minute, {print(Day + Minute, 11)});
    j.heartbeat(Day + Hour + W); j.close();
    pass();
    ASSERT_EQ(status(Day - Minute), Status::Complete);
    auto index = worker->filePath(Id, Epoch + Day); index.replace_extension(".idgaps.json");
    std::ofstream(index, std::ios::app) << "bad";
    restart(); worker->initialize();
    EXPECT_FALSE(worker->read(Id, Minute, Epoch + Day - Hour));
    EXPECT_FALSE(worker->read(Id, Minute, Epoch + Day));
    pass();
    EXPECT_EQ(status(Day - Minute), Status::Complete);
    EXPECT_EQ(status(Day), Status::Complete);
}

TEST_F(FlowAdmission, ReusedIdAcrossSeparateHourScansCountsOnce) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 9)});
    j.trades(Minute, {print(Minute, 10)});
    j.trades(Hour + Minute, {print(Hour + Minute, 10, 100001)});
    j.trades(Hour + 2 * Minute, {print(Hour + 2 * Minute, 11)});
    j.heartbeat(2 * Hour + W); j.close();
    pass();
    const auto a = evidence(), b = evidence(Hour);
    ASSERT_EQ(a.admitted.size(), 2u);
    ASSERT_EQ(b.admitted.size(), 1u);
    EXPECT_EQ(b.admitted[0].id, "11");
    EXPECT_EQ(status(Minute), Status::Partial);
    EXPECT_EQ(status(Hour + Minute), Status::Partial);
    restart(); pass();
    EXPECT_EQ(evidence(Hour).admitted.size(), 1u);
}

TEST_F(FlowAdmission, ConflictingLateCopyInLaterHourCannotOverwriteAcceptedPrint) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 10)});
    j.trades(Hour - Minute, {print(Hour - Minute, 11)});
    j.trades(Hour + 2 * Minute, {print(Hour + 2 * Minute, 12)});
    j.trades(Hour + 6 * Minute + 39'000, {print(Hour - Minute, 11, 100001)});
    j.heartbeat(2 * Hour + W); j.close();
    ASSERT_EQ(fillGap(100, Hour - Minute, Hour + 2 * Minute).filled, 1u);
    pass();
    const auto tape = evidence();
    ASSERT_EQ(tape.admitted.size(), 2u);
    EXPECT_EQ(tape.admitted[1].price, 100000);
    EXPECT_EQ(status(Hour - Minute), Status::Partial);
}

TEST_F(FlowAdmission, EqualLateCopyInLaterHourRestoresEarlierMinute) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(Hour - 3 * Minute, {print(Hour - 3 * Minute, 10)});
    j.trades(Hour + 2 * Minute, {print(Hour + 2 * Minute, 12)});
    j.trades(Hour + 6 * Minute + 39'000, {print(Hour - Minute, 11)});
    j.heartbeat(2 * Hour + W); j.close();
    ASSERT_EQ(fillGap(Hour - 3 * Minute, Hour - Minute, Hour + 2 * Minute).filled, 1u);
    pass();
    EXPECT_EQ(status(Hour - Minute), Status::Complete);
    EXPECT_EQ(evidence().admitted.size(), 2u);
    EXPECT_EQ(evidence(Hour).admitted.size(), 1u);
}

TEST_F(FlowAdmission, GoneContradictionsRemainPartialAndVerifiedFillWins) {
    namespace admission = sentinel::flow::admission;
    auto index = std::make_shared<fill::Index>(Product);
    admission::State state;
    state.catalog = index;
    auto& hour = state.hours[Epoch];
    hour.first = exec(100, 10);
    hour.last = exec(2 * Minute, 13);
    hour.gaps.push_back({Product, *hour.first, *hour.last});
    index->goneRanges.push_back({11, 12});
    state.resolve(Product);
    EXPECT_EQ(state.plans.at(Epoch).status(1), Status::Complete);
    auto& disputed = index->ids[12];
    disputed.values.push_back(exec(Minute, 12));
    state.resolve(Product);
    EXPECT_EQ(state.plans.at(Epoch).status(1), Status::Partial);
    EXPECT_TRUE(state.plans.at(Epoch).fills.empty());
    EXPECT_TRUE(state.open.empty());
    disputed.backfilled = true;
    state.resolve(Product);
    EXPECT_EQ(state.plans.at(Epoch).status(1), Status::Complete);
    EXPECT_EQ(state.plans.at(Epoch).fills, std::vector<uint64_t>{12});
    disputed.values.push_back(exec(Minute + 1, 12));
    state.resolve(Product);
    EXPECT_EQ(state.plans.at(Epoch).status(1), Status::Partial);
    EXPECT_TRUE(state.plans.at(Epoch).fills.empty());
}

TEST_F(FlowAdmission, DamagedRequiredSecondRevisionCannotFallBackOrRefetch) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 10)});
    j.trades(2 * Minute, {print(2 * Minute, 12)});
    j.heartbeat(Hour + W); j.close();
    const fill::Gap gap{Product, exec(100, 10), exec(2 * Minute, 12)};
    int64_t clock = Epoch + Day;
    fill::Fixture fixture{[&](const fill::Request&) {
        auto rows = json::array();
        for (const auto& v : {gap.b, gap.a})
            rows.push_back({{"trade_id", v.id}, {"price", "100000"}, {"size", "0.1"},
                            {"side", "buy"}, {"time", iso(v.ms - Epoch)}});
        return CoinbaseTradePage{200, rows.dump(), "10"};
    }, [&] { return clock; }, [&](auto delay, auto) { clock += delay.count(); }};
    ASSERT_EQ(fill::replay(fills, std::span(&gap, 1), fixture)[0].gone, 1u);
    std::vector<fill::Gap> jobs;
    src.submitTradeGaps = [&](auto gaps) { jobs.insert(jobs.end(), gaps.begin(), gaps.end()); };
    pass();
    ASSERT_EQ(status(Minute), Status::Complete);
    std::ofstream(fills / "coinbase" / Product / "10-12.r2.jsonl", std::ios::app) << "damage";
    std::ofstream(worker->filePath(Id, Epoch).string() + ".loc", std::ios::app) << "damage";
    restart(); worker->initialize();
    EXPECT_FALSE(worker->read(Id, Minute, Epoch));
    pass();
    EXPECT_EQ(status(Minute), Status::Partial);
    EXPECT_TRUE(jobs.empty());
    auto index = worker->filePath(Id, Epoch);
    index.replace_extension(".idgaps.json");
    std::ofstream(index, std::ios::app) << "damage";
    restart(); pass();
    EXPECT_EQ(status(Minute), Status::Partial);
    EXPECT_TRUE(jobs.empty());
}

TEST_F(FlowAdmission, NewInputDuringReplayIsFencedBeforePublication) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 10)});
    j.trades(2 * Minute, {print(2 * Minute, 12)});
    j.heartbeat(Hour + W); j.close();
    bool added = false;
    opt.afterReplayHourForTest = [&](const auto&, auto hour) {
        if (hour == Epoch && !std::exchange(added, true))
            EXPECT_EQ(fillGap(100, Minute, 2 * Minute).filled, 1u);
    };
    restart();
    EXPECT_GT(worker->runPass().failed, 0u);
    ASSERT_TRUE(added);
    EXPECT_FALSE(worker->read(Id, Minute, Epoch));
    EXPECT_THROW(store->buildWindow(Product, Epoch + Minute, Epoch + Minute + 1000), std::runtime_error);
    pass();
    EXPECT_EQ(status(Minute), Status::Complete);
    EXPECT_EQ(evidence().admitted.size(), 3u);
}

TEST_F(FlowAdmission, NewInputDuringOtherwiseUnchangedPassFencesSecondHistory) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 10)});
    j.trades(2 * Minute, {print(2 * Minute, 12)});
    j.heartbeat(Hour + W); j.close();
    bool insert = false;
    opt.afterBoundsForTest = [&](const auto&) {
        if (std::exchange(insert, false)) EXPECT_EQ(fillGap(100, Minute, 2 * Minute).filled, 1u);
    };
    pass();
    const auto before = store->secondRevision(Product);
    ASSERT_EQ(status(Minute), Status::Partial);
    insert = true;
    EXPECT_GT(worker->runPass().failed, 0u);
    EXPECT_FALSE(worker->read(Id, Minute, Epoch));
    EXPECT_FALSE(store->ifSecondCurrent(Product, before, [] {}));
    EXPECT_THROW(store->buildWindow(Product, Epoch + Minute, Epoch + Minute + 1000), std::runtime_error);
    pass();
    EXPECT_EQ(status(Minute), Status::Complete);
    EXPECT_GT(store->secondRevision(Product), before);
}

TEST_F(FlowAdmission, FillDuringBoundsDoesNotReplayAnUnrelatedDayAfterTheFence) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 10)});
    j.trades(2 * Minute, {print(2 * Minute, 12)});
    j.trades(Day + 100, {print(Day + 100, 13)});
    j.trades(Day + 2 * Minute, {print(Day + 2 * Minute, 14)});
    j.heartbeat(Day + Hour + W); j.close();
    bool install = false;
    std::vector<int64_t> replay;
    opt.afterReplayHourForTest = [&](const auto&, auto h) { replay.push_back(h - Epoch); };
    opt.afterBoundsForTest = [&](const auto&) {
        if (std::exchange(install, false)) EXPECT_EQ(fillGap(100, Minute, 2 * Minute).filled, 1u);
    };
    pass();
    const auto tomorrow = worker->filePath(Id, Epoch + Day);
    const auto modified = fs::last_write_time(tomorrow);
    ASSERT_EQ(status(Minute), Status::Partial);
    ASSERT_EQ(status(Day + Minute), Status::Complete);
    replay.clear();
    install = true;
    EXPECT_GT(worker->runPass().failed, 0u);
    EXPECT_FALSE(worker->read(Id, Minute, Epoch));
    EXPECT_FALSE(worker->read(Id, Minute, Epoch + Day));
    pass();
    EXPECT_EQ(status(Minute), Status::Complete);
    EXPECT_EQ(status(Day + Minute), Status::Complete);
    EXPECT_EQ(replay, std::vector<int64_t>{0});
    EXPECT_EQ(fs::last_write_time(tomorrow), modified);
    std::ofstream(tomorrow, std::ios::app) << "damage";
    EXPECT_FALSE(worker->read(Id, Minute, Epoch + Day));
    pass();
    EXPECT_EQ(status(Day + Minute), Status::Complete);
    EXPECT_NE(std::find(replay.begin(), replay.end(), Day), replay.end());
}

TEST_F(FlowAdmission, PublishedMinuteRechecksUncataloguedDuplicateAcrossMidnight) {
    constexpr auto at = Day - 7 * Minute;
    for (const std::string field : {"equal", "price", "size", "side", "fraction", "minute"}) {
        SCOPED_TRACE(field);
        worker.reset(); store.reset();
        const auto dir = base / field;
        raw = src.journalRoot = dir / "raw";
        fills = src.tradeFillRoot = dir / "fills";
        opt.root = dir / "flc";
        fs::create_directories(raw);
        auto original = print(at, 11);
        original["time"] = "2027-01-01T23:53:00.000123Z";
        {
            Journal j(raw); j.snapshot(Day - Hour);
            j.trades(Day - Hour + 100, {print(Day - Hour + 100, 10)});
            j.trades(at, {original});
            j.trades(at + Minute, {print(at + Minute, 12)});
            j.trades(Day + 2000, {print(Day + 2000, 13)});
            j.trades(Day + 2 * Minute, {print(Day + 2 * Minute, 14)});
            j.heartbeat(Day + W + 1200); j.close();
        }
        int64_t through = Epoch + Day;
        src.nowMs = [&] { return through + 10 * Minute; };
        src.hourThrough = [&](const auto&) { return through; };
        std::vector<int64_t> replay;
        std::vector<int64_t> probes;
        opt.afterReplayHourForTest = [&](const auto&, auto h) { replay.push_back(h - Epoch); };
        opt.afterDuplicateProbeForTest = [&](const auto&, auto h) { probes.push_back(h - Epoch); };
        pass();
        ASSERT_EQ(status(at), Status::Complete);
        const auto before = worker->stamp(Id, Minute, Epoch + Day - Hour);
        ASSERT_TRUE(before);
        const auto first = store->buildWindow(Product, Epoch + at, Epoch + at + Minute);
        ASSERT_EQ(first.ranges.at(0).status, "complete");
        {
            Journal j(raw);
            constexpr auto now = Day + Hour + 6 * Minute + 39'000;
            j.snapshot(now - 45'000);
            auto copy = original;
            if (field == "price") copy["price"] = "100001.00";
            if (field == "size") copy["size"] = "0.11";
            if (field == "side") copy["side"] = "SELL";
            if (field == "fraction") copy["time"] = "2027-01-01T23:53:00.000124Z";
            if (field == "minute") copy["time"] = "2027-01-01T23:54:00.000123Z";
            j.trades(now, {copy}, true);
            j.trades(now + 2000, {print(now + 2000, 15)});
            j.trades(Day + 2 * Hour + 3000, {print(Day + 2 * Hour + 3000, 16)});
            j.heartbeat(Day + 3 * Hour + W + 1000); j.close();
        }
        through = Epoch + Day + 3 * Hour;
        replay.clear();
        for (int phase = 0; phase < 3; ++phase) {
            SCOPED_TRACE(phase);
            if (phase == 2) { restart(); worker->initialize(); }
            pass();
            EXPECT_EQ(status(at), field == "equal" ? Status::Complete : Status::Partial);
            EXPECT_EQ(status(at + Minute), field == "minute" ? Status::Partial : Status::Complete);
            EXPECT_EQ(status(at - Minute), Status::Complete);
            const auto bars = hour(at);
            ASSERT_EQ(bars.count.size(), 3u);
            EXPECT_EQ(bars.count.at(1), 1u);
            EXPECT_EQ(bars.open.at(1), 100000 * bars.grids.front().priceScale);
            const auto seconds = store->buildWindow(Product, Epoch + at, Epoch + at + Minute);
            ASSERT_EQ(seconds.ranges.size(), 1u);
            EXPECT_EQ(seconds.ranges.front().status, field == "equal" ? "complete" : "partial");
            ASSERT_EQ(seconds.bars.size(), 1u);
            EXPECT_EQ(seconds.bars.front().count, 1u);
            EXPECT_TRUE(std::none_of(replay.begin(), replay.end(), [](auto h) { return h < Day; }));
            if (!phase && field != "equal") {
                EXPECT_FALSE(worker->verify(Id, Minute, Epoch + Day - Hour, *before));
                EXPECT_GT(seconds.secondRevision, first.secondRevision);
            }
            if (phase) EXPECT_TRUE(replay.empty());
            EXPECT_EQ(probes, std::vector<int64_t>{Day - Hour});
            replay.clear();
        }
    }
}

TEST_F(FlowAdmission, ColdAdjacentDuplicatesUseTheOriginalOnceWithoutAProbe) {
    for (const bool changed : {false, true}) {
        SCOPED_TRACE(changed);
        worker.reset(); store.reset();
        const auto dir = base / (changed ? "changed" : "same");
        raw = src.journalRoot = dir / "raw";
        fills = src.tradeFillRoot = dir / "fills";
        opt.root = dir / "flc";
        fs::create_directories(raw);
        constexpr auto at = 56 * Minute;
        Journal j(raw); j.snapshot(0);
        j.trades(100, {print(100, 10)});
        j.trades(at, {print(at, 11)});
        j.trades(at + Minute, {print(at + Minute, 12)});
        j.trades(Hour + 2000, {print(Hour + 2000, 13)});
        j.trades(Hour + 2 * Minute, {print(Hour + 2 * Minute, 14)});
        j.heartbeat(Hour + W);
        j.trades(Hour + 6 * Minute + 39'000, {print(at, 11, changed ? 100001 : 100000)}, true);
        j.heartbeat(2 * Hour + W); j.close();
        opt.afterDuplicateProbeForTest = [](const auto&, auto) { ADD_FAILURE() << "redundant duplicate scan"; };
        pass();
        EXPECT_EQ(status(at), changed ? Status::Partial : Status::Complete);
        EXPECT_EQ(hour(at).count.at(1), 1u);
        EXPECT_EQ(status(at + Minute), Status::Complete);
        pass();
        restart(); worker->initialize();
        EXPECT_EQ(status(at), changed ? Status::Partial : Status::Complete);
        pass();
    }
}

TEST_F(FlowAdmission, ChangingEitherJournalInvalidatesDuplicateProofAcrossDays) {
    constexpr auto at = Day - Hour - 7 * Minute;
    const auto original = [&](const fs::path& directory, int price) {
        Journal j(directory); j.snapshot(Day - 2 * Hour);
        j.trades(at - Minute, {print(at - Minute, 10)});
        j.trades(at, {print(at, 11, price)});
        j.trades(at + Minute, {print(at + Minute, 12)});
        j.trades(at + 2 * Minute, {print(at + 2 * Minute, 13)});
        j.close();
    };
    const auto later = [&](int price) {
        constexpr auto receipt = Day + Hour + W + Minute;
        Journal j(raw); j.snapshot(receipt - 100);
        j.trades(receipt, {print(at, 11, price), print(at + Minute, 12)}, true);
        j.trades(receipt + Minute, {print(receipt + Minute, 14)});
        j.heartbeat(Day + 2 * Hour + W); j.close();
    };
    std::vector<int64_t> probes;
    opt.afterDuplicateProbeForTest = [&](const auto&, auto h) { probes.push_back(h - Epoch); };
    src.hourThrough = [](const auto&) { return Epoch + Day + 2 * Hour; };
    // Keep warmup and seal witnesses in their own stable runs. Each
    // replacement below changes only the run containing the target print.
    { Journal j(raw); j.snapshot(0); j.close(); }
    // RAWL2 orders runs by writer startup. Both versions must predate
    // the seal run even though the second is installed after publication.
    original(raw, 100000);
    original(base / "replacement", 100001);
    { Journal j(raw); j.snapshot(Day - Hour + W); j.snapshot(Day); j.heartbeat(Day + W); j.close(); }
    later(100000);
    pass();
    ASSERT_EQ(status(at), Status::Complete);
    const auto version = store->secondRevision(Product);
    probes.clear();
    fs::rename(raw / Product / "2027/01/02/01.rawl2", base / "prior-snapshot");
    fs::rename(raw / Product / "2027/01/02/02.rawl2", base / "prior-tail");
    later(100001);
    pass();
    EXPECT_EQ(status(at), Status::Partial);
    EXPECT_EQ(status(at + Minute), Status::Complete);
    EXPECT_GT(store->secondRevision(Product), version);
    EXPECT_LE(std::count(probes.begin(), probes.end(), Day - 2 * Hour), 1);
    restart(); worker->initialize();
    ASSERT_EQ(status(at), Status::Partial);
    pass();
    probes.clear();
    fs::rename(raw / Product / "2027/01/01/22.rawl2", base / "prior-acceptance");
    fs::rename(base / "replacement" / Product / "2027/01/01/22.rawl2",
               raw / Product / "2027/01/01/22.rawl2");
    restart();
    pass();
    EXPECT_EQ(status(at), Status::Complete);
    EXPECT_EQ(status(at + Minute), Status::Complete);
    const auto data = hour(at);
    ASSERT_EQ(data.count.size(), 4u);
    EXPECT_EQ(data.count.at(1), 1u);
    EXPECT_EQ(data.open.at(1), 100001 * data.grids.front().priceScale);
    probes.clear();
    pass();
    restart(); worker->initialize(); pass();
    EXPECT_TRUE(probes.empty());
}

TEST_F(FlowAdmission, StoredBoundaryFractionProvesLateDisagreementWithoutReadingAcceptedHour) {
    constexpr auto at = 56 * Minute;
    auto t = print(at, 11);
    t["time"] = "2027-01-01T00:56:00.000123Z";
    Journal j(raw); j.snapshot(0);
    j.trades(100, {print(100, 10)});
    j.trades(at, {t});
    j.trades(Hour + 1000, {print(Hour + 1000, 12)});
    j.heartbeat(2 * Hour + W); j.writer.flush();
    opt.afterDuplicateProbeForTest = [](const auto&, auto) { ADD_FAILURE() << "unnecessary boundary probe"; };
    pass();
    ASSERT_EQ(status(at), Status::Complete);
    t["time"] = "2027-01-01T00:56:00.000124Z";
    j.trades(2 * Hour + W + Minute, {t}, true);
    j.heartbeat(3 * Hour + W); j.close();
    restart(); pass();
    EXPECT_EQ(status(at), Status::Partial);
    EXPECT_EQ(hour(at).count.at(1), 1u);
}

TEST_F(FlowAdmission, NewFillOnlyReplaysItsDependentHour) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 10)});
    j.trades(Hour + 100, {print(Hour + 100, 11)});
    j.trades(Hour + 2 * Minute, {print(Hour + 2 * Minute, 13)});
    j.trades(2 * Hour + 100, {print(2 * Hour + 100, 14)});
    j.trades(Day + 100, {print(Day + 100, 15)});
    j.heartbeat(Day + Hour + W); j.close();
    std::vector<int64_t> bounds, replay, changed;
    opt.afterBoundsHourForTest = [&](const auto&, auto h) { bounds.push_back(h - Epoch); };
    opt.afterReplayHourForTest = [&](const auto&, auto h) { replay.push_back(h - Epoch); };
    opt.afterDayForTest = [&](auto d) { changed.push_back(d - Epoch); };
    pass();
    const auto next = worker->filePath(Id, Epoch + Day);
    const auto modified = fs::last_write_time(next);
    bounds.clear(); replay.clear(); changed.clear();
    ASSERT_EQ(fillGap(Hour + 100, Hour + Minute, Hour + 2 * Minute, {}, 12).filled, 1u);
    pass();
    EXPECT_EQ(status(Hour + Minute), Status::Complete);
    EXPECT_EQ(bounds, std::vector<int64_t>{Hour});
    EXPECT_EQ(replay, std::vector<int64_t>{Hour});
    EXPECT_EQ(changed, std::vector<int64_t>{0});
    EXPECT_EQ(fs::last_write_time(next), modified);
}

TEST_F(FlowAdmission, ReplacedDayCannotPublishAnOldSealUnderTheCurrentEpoch) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 10)});
    j.trades(2 * Minute, {print(2 * Minute, 12)});
    j.trades(Day + Minute, {print(Day + Minute, 13)});
    j.heartbeat(Day + Hour + W); j.close();
    pass();
    ASSERT_EQ(status(Minute), Status::Partial);
    const auto file = worker->filePath(Id, Epoch);
    const auto old = base / "older.flc";
    fs::copy_file(file, old);
    ASSERT_EQ(fillGap(100, Minute, 2 * Minute).filled, 1u);
    pass();
    ASSERT_EQ(status(Minute), Status::Complete);
    fs::copy_file(old, file, fs::copy_options::overwrite_existing);
    fs::last_write_time(file, fs::last_write_time(file) + std::chrono::seconds(1));
    pass();
    EXPECT_EQ(status(Minute), Status::Complete);
    const auto data = hour(0);
    EXPECT_EQ(data.sellVol.size(), 3u);
}

TEST_F(FlowAdmission, AdjacentGapIndexMustRemainStableThroughPublication) {
    Journal j(raw);
    j.snapshot(Day - Hour);
    j.trades(Day - Hour + 100, {print(Day - Hour + 100, 10)});
    j.trades(Day - Hour + 2 * Minute, {print(Day - Hour + 2 * Minute, 12)});
    j.trades(Day - Minute, {print(Day - Minute, 13)});
    j.trades(Day + Minute, {print(Day + Minute, 14)});
    j.heartbeat(Day + Hour + W); j.close();
    bool inject = false;
    opt.afterReplayHourForTest = [&](const auto&, int64_t hour) {
        if (hour == Epoch + Day - Hour && std::exchange(inject, false)) {
            auto index = worker->filePath(Id, Epoch + Day);
            index.replace_extension(".idgaps.json");
            std::ofstream(index, std::ios::app) << "damage";
        }
    };
    pass();
    ASSERT_EQ(fillGap(Day - Hour + 100, Day - Hour + Minute, Day - Hour + 2 * Minute).filled, 1u);
    inject = true;
    EXPECT_GT(worker->runPass().failed, 0u);
    EXPECT_FALSE(inject);
    EXPECT_FALSE(worker->read(Id, Minute, Epoch + Day - Hour));
    pass();
    EXPECT_EQ(status(Day - Hour + Minute), Status::Complete);
    EXPECT_EQ(status(Day - Minute), Status::Complete);
}

TEST_F(FlowAdmission, CancelledPrepassCannotServeAnIncompleteIndex) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 10)});
    j.trades(Hour + Minute, {print(Hour + Minute, 11)});
    j.heartbeat(2 * Hour + W); j.close();
    std::stop_source stop;
    opt.afterBoundsHourForTest = [&](const auto&, auto hour) { if (hour == Epoch) stop.request_stop(); };
    restart();
    EXPECT_TRUE(worker->runPass(stop.get_token()).stopped);
    EXPECT_FALSE(worker->read(Id, Minute, Epoch));
    opt.afterBoundsHourForTest = {};
    restart(); pass();
    EXPECT_EQ(status(Hour - Minute), Status::Complete);
    const auto file = worker->filePath(Id, Epoch);
    const auto bytes = [](const auto& path) {
        std::ifstream in(path, std::ios::binary);
        return std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    };
    const auto original = bytes(file);
    opt.root = base / "fresh";
    restart(); pass();
    EXPECT_EQ(original, bytes(worker->filePath(Id, Epoch)));
}

TEST_F(FlowAdmission, IdAnomaliesCannotScheduleRepairs) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(100, {print(100, 200010)});
    j.trades(Minute, {print(Minute, 10)}); // reset by more than 100k
    j.trades(2 * Minute, {print(2 * Minute, 200011)});
    j.trades(2 * Minute + 100, {print(Minute + 10, 200014)}); // inversion
    j.trades(3 * Minute, {print(3 * Minute, 200015)});
    j.trades(4 * Minute, {print(4 * Minute, UINT64_MAX)}); // after would wrap
    j.heartbeat(Hour + W); j.close();
    std::vector<fill::Gap> jobs;
    src.submitTradeGaps = [&](std::span<const fill::Gap> gaps) {
        jobs.insert(jobs.end(), gaps.begin(), gaps.end());
    };
    pass();
    EXPECT_TRUE(jobs.empty());
    for (auto t : std::array<int64_t, 5>{0, Minute, 2 * Minute, 3 * Minute, 4 * Minute})
        EXPECT_EQ(status(t), Status::Partial);
}

TEST_F(FlowAdmission, ResetInTheNextHourDoesNotScheduleALowerIdRange) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(Minute, {print(Minute, 500'000)});
    j.trades(Hour + 100, {print(Hour + 100, 10)});
    j.trades(Hour + Minute, {print(Hour + Minute, 13)});
    j.trades(Hour + 2 * Minute, {print(Hour + 2 * Minute, 14)});
    j.heartbeat(2 * Hour + W); j.close();
    std::vector<fill::Gap> jobs;
    src.submitTradeGaps = [&](auto gaps) { jobs.insert(jobs.end(), gaps.begin(), gaps.end()); };
    pass();
    EXPECT_TRUE(jobs.empty());
    EXPECT_EQ(status(Minute), Status::Partial);
    EXPECT_EQ(status(Hour), Status::Partial);
    EXPECT_EQ(status(Hour + Minute), Status::Partial);
    restart(); pass();
    EXPECT_TRUE(jobs.empty());
}

TEST_F(FlowAdmission, RightBoundAcrossMidnightReusesPriorPayloadAndEmptyHour) {
    Journal j(raw);
    j.snapshot(Day - 2 * Hour);
    j.trades(Day - 2 * Hour, {print(Day - 2 * Hour, 10)});
    j.heartbeat(Day + W); j.writer.flush();
    std::vector<int64_t> replayed, updated;
    opt.afterReplayHourForTest = [&](auto&, int64_t hour) { replayed.push_back(hour - Epoch); };
    opt.afterStatusHourForTest = [&](auto&, int64_t hour) { updated.push_back(hour - Epoch); };
    pass();
    ASSERT_EQ(status(Day - Minute), Status::Partial);
    replayed.clear(); updated.clear();
    j.trades(Day + 6 * Minute, {print(Day + 6 * Minute, 11)});
    j.heartbeat(Day + Hour + W); j.close();
    pass();
    EXPECT_EQ(status(Day - Minute), Status::Complete);
    EXPECT_EQ(status(Day), Status::Complete);
    EXPECT_EQ(status(Day + 7 * Minute), Status::Partial);
    EXPECT_EQ(replayed, (std::vector<int64_t>{Day}));
    EXPECT_EQ(updated, (std::vector<int64_t>{Day - 2 * Hour, Day - Hour}));
}
} // namespace
