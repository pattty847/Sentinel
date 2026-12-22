// Synthetic RAWL2 and archive-only trade-fill fixtures. No network or live data.
#include "servermodel/FlowChunkStore.hpp"
#include "flow/TradeFill.hpp"
#include "roller/fixtures/FlowJournal.hpp"
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <fstream>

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
    fill::Result fillGap(int64_t left, int64_t middle, int64_t right, std::string time = {}, uint64_t id = 11) {
        const fill::Gap gap{Product, exec(left, id - 1), exec(right, id + 1)};
        int64_t clock = Epoch + 4 * Day;
        fill::Fixture fixture{
            [&](const fill::Request&) {
                json rows = json::array();
                for (const auto& e : {gap.b, exec(middle, id), gap.a}) {
                    rows.push_back({{"trade_id", e.id}, {"price", "100000"}, {"size", "0.1"}, {"side", "buy"},
                                    {"time", e.id == id && !time.empty() ? time : iso(e.ms - Epoch)}});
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

TEST_F(FlowAdmission, ContinuousReconnectAndQuietMinutesNeedBothBounds) {
    Journal j(raw);
    j.snapshot(0);
    j.trades(Minute, {print(Minute, 10)});
    j.reconnect(2 * Minute);
    j.trades(4 * Minute, {print(4 * Minute, 11), print(Minute, 10)}, true);
    j.heartbeat(Hour + W); j.close();
    pass();
    EXPECT_EQ(status(0), Status::Partial);
    EXPECT_EQ(status(Minute), Status::Complete);
    EXPECT_EQ(status(2 * Minute), Status::Complete);
    EXPECT_EQ(status(4 * Minute), Status::Complete);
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
    EXPECT_EQ(status(0), Status::Complete);
    EXPECT_EQ(status(Minute), Status::Partial);
    EXPECT_EQ(status(2 * Minute), Status::Partial);
    EXPECT_EQ(status(3 * Minute), Status::Complete);
    EXPECT_EQ(status(4 * Minute), Status::Partial);
    EXPECT_EQ(status(5 * Minute), Status::Complete);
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
    j.trades(Hour - 100, {print(Hour - 100, 10)});
    j.trades(Hour + 1, {print(Hour + 1, 11)});
    j.trades(Hour + Minute, {print(Hour + Minute, 12)});
    j.heartbeat(2 * Hour + W); j.close();
    pass();
    EXPECT_EQ(status(Hour - 1), Status::Complete);
    ASSERT_EQ(fillGap(Hour - 100, Hour - 1, Hour + Minute).filled, 1u);
    pass();
    EXPECT_EQ(status(Hour - 1), Status::Partial);
    EXPECT_EQ(status(Hour), Status::Partial);
    EXPECT_EQ(status(Hour + Minute), Status::Complete);
    EXPECT_EQ(evidence().admitted.size(), 1u);
    const auto ev = evidence(Hour);
    ASSERT_EQ(ev.admitted.size(), 2u);
    EXPECT_EQ(ev.admitted[0].id, "11");
    EXPECT_EQ(ev.admitted[0].exchangeMs, Epoch + Hour + 1);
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
