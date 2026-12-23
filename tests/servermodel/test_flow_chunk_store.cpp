// Synthetic durable RAWL2 fixtures exercise disk recovery, canonical seals and
// epoch fencing. Never opens the recorder's roots or starts a server/service.
#include "servermodel/FlowChunkStore.hpp"
#include "../support/TestPaths.hpp"
#include "servermodel/FlowChunkService.hpp"
#include "protocol/FlowChunkWire.hpp"
#include "flow/FlowChunkView.hpp"
#include "roller/fixtures/FlowJournal.hpp"
#include "roller/JournalReader.hpp"
#include "roller/Roller.hpp"
#include "flow/FlowCompose.hpp"
#include "ConfigLoader.hpp"
#include "Crc32.hpp"
#include "heatmap/ChunkCodec.hpp"
#include <QTemporaryDir>
#include <QFile>
#include <QScopeGuard>
#include <QProcess>
#include <gtest/gtest.h>
#include <fstream>
#include <future>
using namespace flow_fixture;
namespace fs = std::filesystem;
namespace c = sentinel::flow::chunks;
using recording::FlowStore;
using recording::FlowChunkStore;
namespace {
constexpr int64_t Day = 24 * Hour;
const std::string Id = "coinbase:BTC-USD";
class ChunkStoreTest : public testing::Test {
protected:
    QTemporaryDir temp;
    fs::path base = temp.path().toStdString(), raw = base / "raw", hmc = base / "hmc", root = base / "flc";
    sentinel::metrics::MetricsRegistry metrics;
    int catalogs = 0;
    void SetUp() override { fs::create_directory(raw); fs::create_directory(hmc); }
    FlowStore::Options sourceOptions() {
        FlowStore::Options o;
        o.journalRoot = raw; o.hmc2Root = hmc; o.root = base / "fld";
        o.symbols = {"BTC-USD", "ETH-USD"};
        o.nowMs = [] { return Epoch + 30 * Day; };
        o.hourThrough = [](const std::string &) { return Epoch + Day; };
        o.afterCatalogConstructForTest = [&] { ++catalogs; };
        o.lowerPriority = false;
        return o;
    }
    FlowChunkStore::Options options() {
        FlowChunkStore::Options o; o.root = root; o.lowerPriority = false; o.metrics = &metrics;
        o.rules.sealWindowMs = 15000; // These synthetic journals place their seal records at W = 15 s.
        return o;
    }
    void fixture(int days = 1, const std::string &symbol = "BTC-USD") {
        Journal j(raw, symbol);
        j.snapshot(-Minute);
        for (int d = 0; d < days; ++d) for (int h = 0; h < 24; ++h) {
            const auto t = d * Day + h * Hour;
            if (h == 0) j.snapshot(t);
            j.trades(t + 1000, {trade(t + 100, std::to_string(1 + d * 24 + h), 100000 + h, "BUY", symbol)});
            j.heartbeat(t + Hour + 15000);
        }
        j.close();
    }
    std::vector<uint8_t> readBytes(const fs::path &p) {
        std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}};
    }
    void rollerOrderByFirstReceive() {
        sentinel::roller::JournalReader catalog(raw, "BTC-USD");
        std::map<std::string, int64_t> starts;
        for (const auto &file : catalog.files()) starts.try_emplace(file.run, file.openedNs);
        for (const auto &file : catalog.files()) {
            auto b = readBytes(file.path);
            uint32_t length = 0;
            for (unsigned i = 0; i < 4; ++i) length |= uint32_t(b[8 + i]) << (8 * i);
            auto header = nlohmann::json::parse(b.begin() + 16, b.begin() + 16 + length);
            header["run_started_system_ns"] = starts.at(file.run);
            const auto text = header.dump(); ASSERT_EQ(text.size(), length);
            std::copy(text.begin(), text.end(), b.begin() + 16);
            const auto crc = sentinel::crc32(text.data(), text.size());
            for (unsigned i = 0; i < 4; ++i) b[12 + i] = uint8_t(crc >> (8 * i));
            std::ofstream out(file.path, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char *>(b.data()), b.size());
        }
    }
    c::DayFile day(FlowChunkStore &store, int64_t start = Epoch) { return c::parseDayFile(readBytes(store.filePath(Id, start))); }
    void editLocator(const fs::path &path, const std::function<void(nlohmann::json &)> &edit, bool seal = true) {
        auto loc = nlohmann::json::parse(readBytes(path));
        loc.erase("crc");
        edit(loc);
        if (seal) {
            const auto body = loc.dump();
            loc["crc"] = sentinel::crc32(body.data(), body.size());
        } else loc["crc"] = 0;
        std::ofstream out(path, std::ios::trunc); out << loc.dump();
    }
};
TEST_F(ChunkStoreTest, SealMembershipAndFirstSealRecord) {
    Journal j(raw); j.snapshot(-Minute);
    j.trades(Minute + 14999, {trade(100, "1", 100000)});
    j.trades(Minute + 15000, {trade(200, "2", 100001)});
    j.trades(Minute + 15001, {trade(300, "3", 100002)});
    j.trades(Hour + 15000, {trade(Hour - 100, "4", 100003)}); j.close();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto data = day(store);
    EXPECT_EQ(data.lateTrades, 3u); EXPECT_TRUE(data.sections[0].sealed); EXPECT_FALSE(data.sections[1].sealed);
    EXPECT_FALSE(data.sections[24].sealed); EXPECT_FALSE(data.sections[25].sealed);
    const auto payload = store.read(Id, Minute, Epoch); ASSERT_TRUE(payload);
    const auto bars = c::toBars(c::decode(payload->bytes, Minute, Epoch, 60, false, uint64_t(1) << payload->stepExponent));
    ASSERT_EQ(bars.size(), 1u); EXPECT_EQ(bars[0].count, 1u);
    EXPECT_NE(metrics.render().find("sentinel_flow_late_trades_total{instrument=\"coinbase:BTC-USD\"} 3"), std::string::npos);
    EXPECT_FALSE(store.read(Id, Minute, Epoch + Hour));
}
TEST_F(ChunkStoreTest, SealMustBeReachedByDurableRecord) {
    Journal j(raw); j.snapshot(-Minute); j.trades(1000, {trade(500, "1", 100000)}); j.heartbeat(Hour + 14999); j.close();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_FALSE(store.read(Id, Minute, Epoch));
    EXPECT_FALSE(fs::exists(store.filePath(Id, Epoch)));
}
TEST_F(ChunkStoreTest, RestartHourRetainsRecordedTrades) {
    const int64_t hour = 17 * Hour, start = Epoch + hour;
    auto opts = options(); opts.rules.sealWindowMs = 5 * Minute;
    Journal journal(raw);
    journal.snapshot(hour - Minute);
    // Coinbase reports maker side: SELL is an aggressor buy, BUY an aggressor sell.
    auto before = trade(hour + 6 * Minute, "1", 100000, "SELL"); before["size"] = "0.2";
    journal.trades(hour + 6 * Minute, {before});
    journal.heartbeat(hour + 7 * Minute + 16000);
    journal.writer.flush();
    {
        FlowStore source(sourceOptions()); FlowChunkStore store(source, opts);
        ASSERT_EQ(store.runPass().failed, 0u);
        EXPECT_FALSE(store.read(Id, Minute, start)); // 17:00 is still unsealed at shutdown.
    }
    // Only the server/store stops (17:07:16--17:08:47). Capture remains in the
    // same run and records the intervening sell while no server object exists.
    auto during = trade(hour + 8 * Minute, "2", 100000, "BUY"); during["size"] = "0.3";
    journal.trades(hour + 8 * Minute, {during});
    auto after = trade(hour + 8 * Minute + 47000, "3", 100000, "SELL"); after["size"] = "0.5";
    journal.trades(hour + 8 * Minute + 47000, {after});
    journal.writer.flush();
    FlowStore source(sourceOptions()); FlowChunkStore restarted(source, opts);
    ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_FALSE(restarted.read(Id, Minute, start));
    journal.heartbeat(hour + Hour + 5 * Minute); // Durable 18:05 seal crossing, no wall-clock wait.
    journal.close();
    ASSERT_EQ(restarted.runPass().failed, 0u);
    recording::FlowChunkService service(restarted);
    for (const bool rows : {true, false}) {
        SCOPED_TRACE(rows ? "flow.rows" : "flow.summary");
        const protocol::chunks::Key key{Id, rows ? "flow.rows" : "flow.summary", Minute, rows ? 1u : 0u, start};
        const auto reply = service.serve(key); ASSERT_TRUE(reply.bytes);
        const auto frame = protocol::chunks::decode(*reply.bytes);
        ASSERT_EQ(frame.kind, protocol::chunks::Kind::Chunk);
        EXPECT_TRUE(frame.sealed); EXPECT_EQ(frame.committedThroughMs, start + Hour);
        EXPECT_EQ(frame.key, key);
        const auto chunk = c::decode(frame.payload, frame.key, 60, frame.epoch);
        ASSERT_EQ(chunk.bars, 2u); ASSERT_EQ(chunk.grids.size(), 1u);
        EXPECT_EQ(chunk.slot[0], 6); EXPECT_EQ(chunk.slot[1], 8);
        const auto scale = chunk.grids[0].baseScale;
        EXPECT_EQ(chunk.count[0], 1u); EXPECT_EQ(chunk.count[1], 2u);
        EXPECT_EQ(chunk.buyVol[0], scale / 5); EXPECT_EQ(chunk.sellVol[0], 0);
        EXPECT_EQ(chunk.buyVol[1], scale / 2); EXPECT_EQ(chunk.sellVol[1], 3 * scale / 10);
        EXPECT_EQ(chunk.baseVol[0] + chunk.baseVol[1], scale);
        EXPECT_EQ(chunk.buyVol[0] + chunk.buyVol[1] - chunk.sellVol[0] - chunk.sellVol[1], 2 * scale / 5);
        EXPECT_EQ(chunk.quoteVol[0] + chunk.quoteVol[1], 100000 * chunk.grids[0].quoteScale);
        if (rows) {
            ASSERT_EQ(chunk.row.size(), 2u);
            EXPECT_EQ(chunk.row[0].askVol + chunk.row[1].askVol, 7 * scale / 10);
            EXPECT_EQ(chunk.row[0].bidVol + chunk.row[1].bidVol, 3 * scale / 10);
        } else EXPECT_TRUE(chunk.row.empty());
    }
}
TEST_F(ChunkStoreTest, WatermarkStaysAtMaximumAfterReceiveClockStepsBack) {
    Journal journal(raw); journal.snapshot(-Minute);
    journal.trades(Minute + 15000, {trade(100, "1", 100000)});
    journal.trades(Minute + 10000, {trade(200, "2", 100001)}); // clock steps back, M stays at seal
    journal.heartbeat(Hour + 15000); journal.close();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto file = day(store);
    EXPECT_EQ(file.lateTrades, 2u);
    EXPECT_EQ(file.regressions, 1u);
    auto payload = store.read(Id, Minute, Epoch); ASSERT_TRUE(payload);
    EXPECT_TRUE(c::toBars(c::decode(payload->bytes, Minute, Epoch, 60, false,
        uint64_t(1) << payload->stepExponent)).empty());
}
TEST_F(ChunkStoreTest, ReorderedRunsStartAtFirstEligibleRecordInReaderOrder) {
    { Journal first(raw); first.snapshot(-30 * Minute);
      first.trades(-30000, {trade(100, "first", 100000)}); first.close(); }
    { Journal second(raw); second.snapshot(-20 * Minute);
      second.trades(-20000, {trade(200, "second", 100001)});
      second.heartbeat(Hour + 15000); second.close(); }
    rollerOrderByFirstReceive();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    auto payload = store.read(Id, Minute, Epoch); ASSERT_TRUE(payload);
    const auto bars = c::toBars(c::decode(payload->bytes, Minute, Epoch, 60, false,
        uint64_t(1) << payload->stepExponent));
    ASSERT_EQ(bars.size(), 1u);
    EXPECT_EQ(bars.front().count, 2u); // last-opened-before-warmup loses "first"
}
// The hour scan's warm-up minute holds only a lifecycle marker and an
// unsequenced frame; the hour's first trade frame is a gap continuous replay
// rejects. The scan settles before the hour (JournalFeed::tradeEntry) instead
// of taking that frame as a fresh baseline.
TEST_F(ChunkStoreTest, HourScanSettlesBeforeTheHour) {
    Journal journal(raw); journal.snapshot(-10 * Minute);
    journal.trades(-9 * Minute, {trade(-9 * Minute - 100, "before", 100000)});
    journal.append(-30000, sentinel::capture::Kind::ResyncRequested, R"({"product":"BTC-USD","reason":"level2 silent"})");
    journal.append(-20000, sentinel::capture::Kind::Frame, R"({"channel":"heartbeats"})"); // unsequenced
    journal.sequence += 5; // a gap: continuous replay rejects the next frame
    journal.trades(1000, {trade(100, "gap", 100000)});
    journal.trades(2000, {trade(200, "after", 100001)});
    journal.heartbeat(Hour + 15000); journal.close();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    auto payload = store.read(Id, Minute, Epoch); ASSERT_TRUE(payload);
    const auto bars = c::toBars(c::decode(payload->bytes, Minute, Epoch, 60, false,
        uint64_t(1) << payload->stepExponent));
    ASSERT_EQ(bars.size(), 1u);
    EXPECT_EQ(bars.front().count, 1u); // "after" only
}
// The scan's skipped prefix (before the warm-up) crosses a missing segment;
// the trade entry then primes from a sequenced frame after the hole, with a
// fresh reader that never sees it. The damage still fails the hour.
TEST_F(ChunkStoreTest, HourScanDamageInTheSkippedPrefixStillFailsTheHour) {
    Journal journal(raw); journal.snapshot(-30 * Minute);
    journal.trades(-29 * Minute, {trade(-29 * Minute - 100, "before", 100000)});
    journal.writer.sealSegment();
    journal.heartbeat(-20 * Minute); // the segment removed below
    journal.writer.sealSegment();
    journal.heartbeat(-5 * Minute);  // the trade entry's origin
    journal.append(-30000, sentinel::capture::Kind::ResyncRequested, R"({"product":"BTC-USD","reason":"level2 silent"})");
    journal.append(-20000, sentinel::capture::Kind::Frame, R"({"channel":"heartbeats"})"); // unsequenced
    journal.trades(1000, {trade(100, "in", 100000)});
    journal.heartbeat(Hour + 15000); journal.close();
    const auto files = sentinel::roller::JournalReader(raw, "BTC-USD").files();
    ASSERT_GE(files.size(), 3u);
    ASSERT_EQ(files.at(1).segment, 1u);
    ASSERT_TRUE(fs::remove(files.at(1).path));
    FlowStore source(sourceOptions()); auto o = options(); o.damageRetry = std::chrono::milliseconds(0);
    FlowChunkStore store(source, o);
    EXPECT_GT(store.runPass().failed, 0u);
    EXPECT_FALSE(store.read(Id, Minute, Epoch));
}
TEST_F(ChunkStoreTest, FiveMinuteSealWindowIncludesTheLeadInAndSealsAtEquality) {
    EXPECT_EQ(FlowChunkStore::Options{}.rules.sealWindowMs, 300000u);
    Journal journal(raw); journal.snapshot(-Minute);
    journal.trades(Minute + 299999, {trade(100, "1", 100000)});
    journal.trades(Minute + 300000, {trade(200, "2", 100001)});
    journal.heartbeat(Hour + 299999); journal.writer.flush();
    FlowStore source(sourceOptions()); auto o = options(); o.rules.sealWindowMs = 300000;
    FlowChunkStore store(source, o); EXPECT_FALSE(store.read(Id, Minute, Epoch));
    EXPECT_EQ(store.runPass().failed, 0u); EXPECT_FALSE(store.read(Id, Minute, Epoch));
    journal.heartbeat(Hour + 300000); journal.close();
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto file = day(store); EXPECT_EQ(file.lateTrades, 1u);
    auto payload = store.read(Id, Minute, Epoch); ASSERT_TRUE(payload);
    const auto bars = c::toBars(c::decode(payload->bytes, Minute, Epoch, 60, false,
        uint64_t(1) << payload->stepExponent));
    ASSERT_EQ(bars.size(), 1u); EXPECT_EQ(bars.front().count, 1u);
}
TEST_F(ChunkStoreTest, ResentAcceptedTradeDoesNotCountAsLate) {
    Journal journal(raw); journal.snapshot(-Minute);
    journal.trades(1000, {trade(100, "1", 100000)});
    for (int i = 0; i < 17000; ++i)
        journal.trades(2000 + i, {trade(200 + i, std::to_string(i + 2), 100000)});
    journal.trades(Minute + 15000, {trade(100, "1", 100000)}, true);
    journal.heartbeat(Hour + 15000); journal.close();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(day(store).lateTrades, 0u);
}
TEST_F(ChunkStoreTest, CatalogIsSharedAndFldBytesUnchanged) {
    fixture(); FlowStore source(sourceOptions());
    ASSERT_EQ(source.runPass().failed, 0u);
    const auto before = readBytes(source.filePath("BTC-USD", Epoch));
    const auto archive = source.archive("BTC-USD"); const auto count = catalogs;
    FlowChunkStore store(source, options()); ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(catalogs, count); EXPECT_EQ(archive.catalog.get(), source.archive("BTC-USD").catalog.get());
    EXPECT_EQ(readBytes(source.filePath("BTC-USD", Epoch)), before);
    ASSERT_EQ(source.runPass().failed, 0u); EXPECT_EQ(readBytes(source.filePath("BTC-USD", Epoch)), before);
}
TEST_F(ChunkStoreTest, DeterministicIndependentReverseAndDayPassWithClockSteps) {
    // A later-created run starts earlier and sorts before the first run.
    { Journal j(raw); j.snapshot(3 * Hour); j.trades(3 * Hour + 100, {trade(3 * Hour, "50", 100005)});
      j.heartbeat(4 * Hour + 15000); j.close(); }
    { Journal j(raw); j.snapshot(-Minute); j.trades(1000, {trade(100, "1", 100000)});
      j.heartbeat(2000); j.trades(1500, {trade(200, "2", 100001)}); // within-hour regression
      j.heartbeat(Hour + 15000); j.trades(Hour + 1000, {trade(Hour + 100, "3", 100002)});
      j.heartbeat(2 * Hour + 15000); j.close(); }
    // Writer stamps run start from the host clock. Set fixture headers to the
    // simulated receive clock so the restarted run genuinely sorts earlier.
    rollerOrderByFirstReceive();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    auto expected = day(store), forward = expected, reverse = expected;
    const auto archive = source.archive("BTC-USD"); const auto grid = source.gridFor("BTC-USD", Epoch, *archive.catalog);
    for (auto *target : {&forward, &reverse}) {
        target->lateTrades = target->rejectedTrades = target->regressions = 0;
        for (int n = 0; n < 24; ++n) {
            const int h = target == &forward ? n : 23 - n;
            auto result = store.buildHour("BTC-USD", Epoch + h * Hour, grid, *archive.catalog);
            target->sections[h] = result.section;
            target->lateTrades += result.late; target->rejectedTrades += result.rejected; target->regressions += result.regressions;
        }
    }
    EXPECT_GT(expected.regressions, 0u);
    EXPECT_EQ(c::encodeDayFile(expected), c::encodeDayFile(forward));
    EXPECT_EQ(c::encodeDayFile(expected), c::encodeDayFile(reverse));
    // The durable locator cache must agree with independent full hour scans,
    // including the reordered run and receive-clock regression.
    const auto cached = nlohmann::json::parse(readBytes(store.filePath(Id, Epoch).string() + ".loc"));
    for (int h = 0; h < 4; ++h) {
        const auto full = store.buildHour("BTC-USD", Epoch + h * Hour, grid, *archive.catalog);
        if (!full.section.sealed) continue;
        ASSERT_TRUE(full.source);
        const auto &entry = cached.at("hours").at(h);
        EXPECT_EQ(entry.at("first").get<sentinel::roller::JournalPos>(), full.source->first);
        EXPECT_EQ(entry.at("last").get<sentinel::roller::JournalPos>(), full.source->last);
    }
    auto restartOptions = options(); size_t located = 0;
    restartOptions.afterLocateForTest = [&](int64_t) { ++located; };
    FlowChunkStore restarted(source, restartOptions);
    ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_EQ(located, 0u);
    EXPECT_EQ(readBytes(restarted.filePath(Id, Epoch)), c::encodeDayFile(expected));
    fs::remove(store.filePath(Id, Epoch).string() + ".loc");
    located = 0;
    std::map<int64_t, FlowChunkStore::SourceCheck> found;
    restartOptions.afterLocatedForTest = [&](int64_t hour, const auto &sourceCheck) {
        found.emplace(hour, sourceCheck);
    };
    FlowChunkStore withoutCache(source, restartOptions);
    const auto unchangedEpoch = restarted.epoch(Id);
    ASSERT_EQ(withoutCache.runPass().failed, 0u);
    EXPECT_GT(located, 0u);
    EXPECT_EQ(withoutCache.epoch(Id), unchangedEpoch);
    EXPECT_EQ(readBytes(withoutCache.filePath(Id, Epoch)), c::encodeDayFile(expected));
    for (int h = 0; h < 4; ++h) {
        const auto full = store.buildHour("BTC-USD", Epoch + h * Hour, grid, *archive.catalog);
        if (!full.section.sealed) continue;
        ASSERT_TRUE(found.contains(Epoch + h * Hour));
        ASSERT_TRUE(full.source);
        EXPECT_EQ(found.at(Epoch + h * Hour).first, full.source->first);
        EXPECT_EQ(found.at(Epoch + h * Hour).last, full.source->last);
    }
}
TEST_F(ChunkStoreTest, CoarseEntriesComposeOnlyWhenAllHoursSealedAndAssembleDays) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u); const auto file = day(store);
    ASSERT_TRUE(file.sections[24].sealed); ASSERT_TRUE(file.sections[25].sealed);
    std::vector<sentinel::flow::FlowBar> minutes, hours;
    for (int h = 0; h < 24; ++h) {
        const auto &s = file.sections[h]; auto bars = c::toBars(c::decode(s.payload, Minute, Epoch + h * Hour, 60, false, uint64_t(1) << s.stepExponent));
        if (!bars.empty()) {
            auto composed = sentinel::flow::composeFlowBars(bars, Hour); composed.notable.clear();
            hours.push_back(std::move(composed));
        }
        minutes.insert(minutes.end(), bars.begin(), bars.end());
    }
    const auto &hourSection = file.sections[24];
    EXPECT_EQ(c::toBars(c::decode(hourSection.payload, Hour, Epoch, 24, false, uint64_t(1) << hourSection.stepExponent)), hours);
    auto expected = sentinel::flow::composeFlowBars(minutes, Day); expected.notable.clear();
    const auto &piece = file.sections[25];
    EXPECT_EQ(c::toBars(c::decode(piece.payload, Day, Epoch, 1, false, uint64_t(1) << piece.stepExponent)).front(), expected);
    for (int i = 26; i < 50; ++i) EXPECT_FALSE(file.sections[i].sealed);
}
TEST_F(ChunkStoreTest, CorruptOrLostFileRebuildsIdenticallyWithoutEpochChange) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u); const auto path = store.filePath(Id, Epoch);
    const auto original = readBytes(path); const auto epoch = store.epoch(Id);
    { std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out); f.seekp(100); f.put(char(original[100] ^ 1)); }
    EXPECT_FALSE(store.read(Id, Minute, Epoch)); const auto ranges = store.sealed(Id, Hour);
    EXPECT_FALSE(std::any_of(ranges.ranges.begin(), ranges.ranges.end(), [](const auto &r) { return r.fromMs <= Epoch && Epoch < r.toMs; }));
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(readBytes(path), original); EXPECT_EQ(store.epoch(Id), epoch);
    fs::remove(path); EXPECT_FALSE(store.read(Id, Minute, Epoch));
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(readBytes(path), original); EXPECT_EQ(store.epoch(Id), epoch);
}
TEST_F(ChunkStoreTest, GridValidationPreservesBytesOrTransitionsEpochWithoutRuleChange) {
    for (const double tick : {1.0, 2.0}) {
        SCOPED_TRACE(tick);
        fs::remove_all(raw); fs::remove_all(root); fs::remove_all(hmc);
        fs::create_directory(raw); fs::create_directory(hmc);
        fixture(); FlowStore source(sourceOptions());
        std::vector<uint8_t> original; uint64_t oldEpoch, identity;
        {
            FlowChunkStore initial(source, options());
            ASSERT_EQ(initial.runPass().failed, 0u);
            original = readBytes(initial.filePath(Id, Epoch));
            oldEpoch = initial.epoch(Id); identity = day(initial).ruleIdentity;
        }
        sentinel::roller::RollOptions roll{raw, hmc, "BTC-USD", Epoch, Epoch + Minute};
        roll.overrides = {{"near_tick", tick}};
        sentinel::roller::roll(roll);
        FlowChunkStore store(source, options()); // restart validates every sealed day
        ASSERT_EQ(store.runPass().failed, 0u);
        EXPECT_EQ(day(store).ruleIdentity, identity);
        EXPECT_EQ(day(store).grid.rowTickUnits, int64_t(tick * 100));
        if (tick == 1) {
            EXPECT_EQ(store.epoch(Id), oldEpoch);
            EXPECT_EQ(readBytes(store.filePath(Id, Epoch)), original);
        } else {
            EXPECT_NE(store.epoch(Id), oldEpoch);
            EXPECT_NE(readBytes(store.filePath(Id, Epoch)), original);
        }
    }
}

TEST_F(ChunkStoreTest, ChangedSourceMovesOnlyItsEpoch) {
    fixture(); fixture(1, "ETH-USD"); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u); const auto btc = store.epoch(Id), eth = store.epoch("coinbase:ETH-USD");
    const auto archive = source.archive("BTC-USD"); const auto path = archive.catalog->files().front().path;
    fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_NE(store.epoch(Id), btc); EXPECT_EQ(store.epoch("coinbase:ETH-USD"), eth);
}
TEST_F(ChunkStoreTest, FailedEpochWriteRetriesTransitionBeforePublishing) {
    fixture(); FlowStore source(sourceOptions()); auto o = options(); o.damageRetry = std::chrono::milliseconds(0);
    bool fail = false;
    o.beforeEpochWriteForTest = [&] { if (std::exchange(fail, false)) throw std::runtime_error("injected epoch write failure"); };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    const auto before = store.epoch(Id);
    const auto path = source.archive("BTC-USD").catalog->files().front().path;
    fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));
    fail = true;
    EXPECT_GT(store.runPass().failed, 0u);
    EXPECT_FALSE(store.read(Id, Minute, Epoch));
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_NE(store.epoch(Id), before);
    EXPECT_TRUE(store.read(Id, Minute, Epoch));
}
TEST_F(ChunkStoreTest, ReadDiscardsBytesWhenEpochMovesAfterDiskRead) {
    fixture(); FlowStore source(sourceOptions()); auto o = options();
    FlowChunkStore *active = nullptr; bool changed = false;
    o.afterSectionReadForTest = [&] {
        if (changed) return;
        changed = true;
        const auto path = source.archive("BTC-USD").catalog->files().front().path;
        fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));
        EXPECT_EQ(active->runPass().failed, 0u);
    };
    FlowChunkStore store(source, o); active = &store;
    ASSERT_EQ(store.runPass().failed, 0u); const auto before = store.epoch(Id);
    EXPECT_FALSE(store.read(Id, Minute, Epoch));
    EXPECT_NE(store.epoch(Id), before);
}
TEST_F(ChunkStoreTest, FullySealedRestartDoesNotFeedTrades) {
    fixture(); FlowStore source(sourceOptions());
    uint64_t first;
    { FlowChunkStore store(source, options()); ASSERT_EQ(store.runPass().failed, 0u); first = store.epoch(Id); }
    auto o = options(); size_t replayed = 0;
    o.afterRecordForTest = [&](std::stop_token) { ++replayed; };
    FlowChunkStore restarted(source, o);
    ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_EQ(replayed, 0u);
    EXPECT_EQ(restarted.epoch(Id), first);
    EXPECT_TRUE(restarted.read(Id, Minute, Epoch));
}
TEST_F(ChunkStoreTest, RestartUsesDayBoundLocatorsWithoutFullHourScans) {
    fixture(2); FlowStore source(sourceOptions());
    { FlowChunkStore first(source, options()); ASSERT_EQ(first.runPass().failed, 0u); }
    auto o = options(); size_t located = 0, fed = 0;
    o.afterLocateForTest = [&](int64_t) { ++located; };
    o.afterRecordForTest = [&](std::stop_token) { ++fed; };
    FlowChunkStore restarted(source, o);
    ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_EQ(located, 0u); EXPECT_EQ(fed, 0u);
    EXPECT_TRUE(restarted.read(Id, Minute, Epoch));
    EXPECT_TRUE(restarted.read(Id, Minute, Epoch + Day));
}
TEST_F(ChunkStoreTest, MissingLocatorOnOpenSealFileRequiresHourReplay) {
    Journal journal(raw); journal.snapshot(-Minute);
    journal.trades(1000, {trade(100, "1", 100000)});
    journal.heartbeat(Hour + 15000); journal.writer.flush();
    FlowStore source(sourceOptions());
    { FlowChunkStore first(source, options()); ASSERT_EQ(first.runPass().failed, 0u);
      fs::remove(first.filePath(Id, Epoch).string() + ".loc"); }
    auto o = options(); size_t fed = 0;
    o.afterRecordForTest = [&](std::stop_token) { ++fed; };
    FlowChunkStore restarted(source, o);
    ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_GT(fed, 0u);
    EXPECT_TRUE(restarted.read(Id, Minute, Epoch));
    journal.close();
}
TEST_F(ChunkStoreTest, AvailabilityDiscardsRangesWhenEpochChangesDuringEnumeration) {
    fixture(); FlowStore source(sourceOptions()); auto o = options();
    FlowChunkStore *active = nullptr; bool changed = false;
    o.afterAvailabilityReadForTest = [&] {
        if (changed) return;
        changed = true;
        const auto path = source.archive("BTC-USD").catalog->files().front().path;
        fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));
        EXPECT_EQ(active->runPass().failed, 0u);
    };
    FlowChunkStore store(source, o); active = &store;
    ASSERT_EQ(store.runPass().failed, 0u); const auto epoch = store.epoch(Id);
    EXPECT_TRUE(store.sealed(Id, Hour).ranges.empty());
    EXPECT_NE(store.epoch(Id), epoch);
    const auto current = store.sealed(Id, Hour);
    EXPECT_EQ(current.epoch, store.epoch(Id));
    EXPECT_FALSE(current.ranges.empty());
}
TEST_F(ChunkStoreTest, RemovedArchiveFencesOldSectionsUntilSourcesReturn) {
    fixture(); FlowStore source(sourceOptions()); auto o = options(); o.damageRetry = std::chrono::milliseconds(0);
    FlowChunkStore store(source, o);
    ASSERT_EQ(store.runPass().failed, 0u); const auto epoch = store.epoch(Id);
    const auto original = readBytes(store.filePath(Id, Epoch));
    struct Backup { fs::path path; std::vector<uint8_t> bytes; fs::file_time_type modified; };
    std::vector<Backup> backup;
    for (const auto &file : source.archive("BTC-USD").catalog->files()) {
        backup.push_back({file.path, readBytes(file.path), fs::last_write_time(file.path)});
        fs::remove(file.path); // synthetic fixture only
    }
    EXPECT_GT(store.runPass().failed, 0u); EXPECT_NE(store.epoch(Id), epoch);
    EXPECT_FALSE(store.read(Id, Minute, Epoch)); EXPECT_TRUE(store.sealed(Id, Hour).ranges.empty());
    for (const auto &b : backup) {
        { std::ofstream f(b.path, std::ios::binary); f.write(reinterpret_cast<const char *>(b.bytes.data()), b.bytes.size()); }
        fs::last_write_time(b.path, b.modified);
    }
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_TRUE(store.read(Id, Minute, Epoch));
    EXPECT_EQ(readBytes(store.filePath(Id, Epoch)), original);
}
TEST_F(ChunkStoreTest, RuleChangeFencesAllDaysAndCrashResumeAdvancesAgain) {
    fixture(2); fixture(1, "ETH-USD"); FlowStore source(sourceOptions());
    uint64_t btc, eth, interrupted;
    { FlowChunkStore original(source, options()); ASSERT_EQ(original.runPass().failed, 0u);
      btc = original.epoch(Id); eth = original.epoch("coinbase:ETH-USD"); }
    auto o = options(); o.bigFloors[Id] = 42;
    std::stop_source stop; std::vector<int64_t> order;
    o.afterDayForTest = [&](int64_t day) { order.push_back(day); stop.request_stop(); };
    { FlowChunkStore next(source, o); next.initialize();
      EXPECT_NE(next.epoch(Id), btc); EXPECT_EQ(next.epoch("coinbase:ETH-USD"), eth);
      EXPECT_FALSE(next.read(Id, Minute, Epoch)); EXPECT_FALSE(next.read(Id, Minute, Epoch + Day));
      EXPECT_TRUE(next.read("coinbase:ETH-USD", Minute, Epoch));
      EXPECT_TRUE(next.runPass(stop.get_token()).stopped); interrupted = next.epoch(Id); }
    ASSERT_FALSE(order.empty()); EXPECT_GE(order.front(), Epoch + Day);
    o.afterDayForTest = {};
    FlowChunkStore resumed(source, o); resumed.initialize(); EXPECT_NE(resumed.epoch(Id), interrupted);
    ASSERT_EQ(resumed.runPass().failed, 0u); EXPECT_TRUE(resumed.read(Id, Minute, Epoch));
    EXPECT_EQ(resumed.epoch("coinbase:ETH-USD"), eth);
}
TEST_F(ChunkStoreTest, ChangedSealWindowCompletesExistingEpochTransition) {
    fixture(); FlowStore source(sourceOptions());
    { FlowChunkStore original(source, options()); ASSERT_EQ(original.runPass().failed, 0u); }
    auto changed = options(); changed.rules.sealWindowMs = 20000;
    FlowChunkStore store(source, changed); store.initialize();
    const auto epoch = store.epoch(Id);
    EXPECT_FALSE(store.read(Id, Minute, Epoch));
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(store.epoch(Id), epoch);
    EXPECT_TRUE(store.read(Id, Minute, Epoch));
    EXPECT_FALSE(store.read(Id, Minute, Epoch + 23 * Hour));
}
TEST_F(ChunkStoreTest, StopsDuringReplayAndResumesFromPendingEpoch) {
    fixture(); FlowStore source(sourceOptions()); auto o = options();
    std::promise<void> entered; auto future = entered.get_future(); std::atomic<bool> once{false};
    o.afterRecordForTest = [&](std::stop_token stop) {
        if (once.exchange(true)) return;
        entered.set_value(); std::mutex m; std::condition_variable_any cv; std::unique_lock lock(m);
        cv.wait(lock, stop, [] { return false; });
    };
    { FlowChunkStore store(source, o); store.start(); ASSERT_EQ(future.wait_for(std::chrono::seconds(5)), std::future_status::ready); store.stop(); }
    FlowChunkStore resumed(source, options()); ASSERT_EQ(resumed.runPass().failed, 0u); EXPECT_TRUE(resumed.read(Id, Minute, Epoch));
}
TEST_F(ChunkStoreTest, RefusesSourceAndFldRootOverlap) {
    FlowStore source(sourceOptions());
    for (const auto &path : {raw, hmc, source.root(), source.root() / "flc", base}) {
        auto o = options(); o.root = path; EXPECT_THROW(FlowChunkStore(source, o), std::invalid_argument);
    }
}
TEST_F(ChunkStoreTest, RefusesSymlinkRootAndCleansOnlyOwnedStaleTemps) {
    fixture(); FlowStore source(sourceOptions());
    fs::create_directories(root / "coinbase" / "BTC-USD");
    const auto directory = root / "coinbase" / "BTC-USD";
    { std::ofstream(directory / "epoch.A1b2C3") << "stale";
      std::ofstream(directory / "2027-01-01.flc.A1b2C3") << "stale";
      std::ofstream(directory / "other.A1b2C3") << "keep"; }
    FlowChunkStore store(source, options()); ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_FALSE(fs::exists(directory / "epoch.A1b2C3"));
    EXPECT_FALSE(fs::exists(directory / "2027-01-01.flc.A1b2C3"));
    EXPECT_TRUE(fs::exists(directory / "other.A1b2C3"));
    fs::create_directory(base / "real-root"); fs::create_directory_symlink(base / "real-root", base / "link-root");
    auto o = options(); o.root = base / "link-root";
    EXPECT_THROW(FlowChunkStore forbidden(source, o), std::invalid_argument);
}
TEST_F(ChunkStoreTest, DefaultRootWithTrailingSlashIsSiblingOfHmc) {
    auto sourceConfig = sourceOptions(); sourceConfig.hmc2Root = fs::path(hmc.string() + "/");
    FlowStore source(sourceConfig); auto o = options(); o.root.clear();
    const auto hmcRoot = fs::weakly_canonical(hmc).string();
    const auto old = fs::path(hmcRoot + "-flc/coinbase/BTC-USD");
    fs::create_directories(old);
    { std::ofstream(old / "epoch") << "v1"; }
    FlowChunkStore store(source, o);
    ASSERT_EQ(store.filePath(Id, Epoch).parent_path(), fs::path(hmcRoot + "-flc2/coinbase/BTC-USD"));
    fixture();
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(readBytes(old / "epoch"), (std::vector<uint8_t>{'v', '1'}));
    EXPECT_FALSE(fs::exists(old / "2027-01-01.flc"));
    FlowChunkStore explicitStore(source, options());
    EXPECT_EQ(explicitStore.filePath(Id, Epoch).parent_path(), fs::weakly_canonical(root) / "coinbase" / "BTC-USD");
}
TEST_F(ChunkStoreTest, ConfigFlatWrappedDefaultsAndInvalidWindow) {
    ServerConfig cfg;
    EXPECT_TRUE(cfg.recording.flowChunkDir.empty()); EXPECT_EQ(cfg.flow.sealWindowMs, 300000u);
    EXPECT_EQ(cfg.flow.chunkCacheBytes, 64u * 1024u * 1024u);
    const auto path = base / "config.yaml";
    { std::ofstream f(path); f << "flow:\n  seal_window_ms: 25000\n  chunk_cache_bytes: 1234\nrecording:\n  flow_chunk_dir: " << root.string() << "\n"; }
    ASSERT_TRUE(ConfigLoader::loadServerConfig(path.string(), &cfg));
    EXPECT_EQ(cfg.flow.chunkCacheBytes, 1234u); EXPECT_EQ(cfg.flow.sealWindowMs, 25000u); EXPECT_EQ(cfg.recording.flowChunkDir, root.string());
    { std::ofstream f(path); f << "server:\n  flow:\n    seal_window_ms: 15000\n"; }
    ASSERT_TRUE(ConfigLoader::loadServerConfig(path.string(), &cfg)); EXPECT_EQ(cfg.flow.sealWindowMs, 15000u);
    { std::ofstream f(path); f << "flow:\n  seal_window_ms: -1\n"; }
    EXPECT_FALSE(ConfigLoader::loadServerConfig(path.string(), &cfg));
}
TEST_F(ChunkStoreTest, SixteenDayReadRequiresEveryRecordedDayAndKeepsExactSections) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto start = heatmap::chunkStartOf(Day, Epoch);
    const auto payload = store.read(Id, Day, start);
    // The final source day contains only a receive tail, not a sealed day.
    EXPECT_FALSE(payload);
    const auto file = day(store);
    const auto hour = store.read(Id, Minute, Epoch); ASSERT_TRUE(hour);
    EXPECT_EQ(hour->bytes, file.sections[0].payload); EXPECT_EQ(hour->summaryLength, file.sections[0].summaryLength);
    EXPECT_EQ(hour->stepExponent, file.sections[0].stepExponent);
    const auto dailyHours = store.read(Id, Hour, Epoch); ASSERT_TRUE(dailyHours);
    EXPECT_EQ(dailyHours->bytes, file.sections[24].payload);
}
TEST_F(ChunkStoreTest, MissingAndUnreadableEpochFenceAndRevalidateAllDays) {
    fixture(); FlowStore source(sourceOptions()); uint64_t epoch;
    { FlowChunkStore store(source, options()); ASSERT_EQ(store.runPass().failed, 0u); epoch = store.epoch(Id); }
    const auto path = root / "coinbase" / "BTC-USD" / "epoch";
    { std::ofstream f(path, std::ios::binary | std::ios::trunc); f << "broken"; }
    FlowChunkStore resumed(source, options()); resumed.initialize(); EXPECT_FALSE(resumed.read(Id, Minute, Epoch));
    ASSERT_EQ(resumed.runPass().failed, 0u); EXPECT_TRUE(resumed.read(Id, Minute, Epoch));
    // Recovery uses now-ms, not a reused small default counter.
    EXPECT_GE(c::parseEpochFile(readBytes(path)).counter, uint64_t(Epoch + 30 * Day));
}

TEST_F(ChunkStoreTest, SixteenDayAssemblySucceedsWithUnrecordedDays) {
    fixture(10); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto start = heatmap::chunkStartOf(Day, Epoch);
    const auto payload = store.read(Id, Day, start); ASSERT_TRUE(payload);
    const auto chunk = c::decode(payload->bytes, Day, start, 16, false, uint64_t(1) << payload->stepExponent);
    ASSERT_EQ(chunk.bars, 10u);
    for (const auto count : chunk.count) EXPECT_EQ(count, 24u);
    EXPECT_EQ(chunk.coverage.front().status, c::Status::Unrecorded);
    const auto ranges = store.sealed(Id, Day);
    EXPECT_TRUE(std::any_of(ranges.ranges.begin(), ranges.ranges.end(), [&](const auto &r) { return r.fromMs <= start && start < r.toMs; }));
}
TEST_F(ChunkStoreTest, AppendingAndClosingSealFileKeepsExactBytesAndEpoch) {
    Journal j(raw); j.snapshot(-Minute); j.trades(1000, {trade(100, "1", 100000)});
    j.heartbeat(Hour + 15000); j.writer.flush();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u); const auto original = readBytes(store.filePath(Id, Epoch)); const auto epoch = store.epoch(Id);
    j.heartbeat(Hour + 2 * Minute); j.writer.flush();
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(readBytes(store.filePath(Id, Epoch)), original); EXPECT_EQ(store.epoch(Id), epoch);
    j.close();
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(readBytes(store.filePath(Id, Epoch)), original); EXPECT_EQ(store.epoch(Id), epoch);
}
TEST_F(ChunkStoreTest, FormingDayDoesNotReplaySealedHoursUntilNextSeal) {
    Journal journal(raw); journal.snapshot(-Minute);
    journal.trades(1000, {trade(100, "1", 100000)}); journal.heartbeat(Hour + 15000); journal.writer.flush();
    FlowStore source(sourceOptions()); auto o = options(); size_t replayed = 0, located = 0;
    o.afterRecordForTest = [&](std::stop_token) { ++replayed; };
    o.afterLocateForTest = [&](int64_t) { ++located; };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    ASSERT_TRUE(store.read(Id, Minute, Epoch)); EXPECT_FALSE(store.read(Id, Minute, Epoch + Hour));
    replayed = 0;
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(replayed, 0u);
    journal.trades(Hour + 20000, {trade(Hour + 100, "2", 100001)}); journal.writer.flush();
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(replayed, 0u);
    // Rotate the first hour's seal file while the next hour is still forming.
    // Its one-time close revalidation is allowed; the later seal must not
    // locate that already closed hour again.
    journal.trades(2 * Hour + 1000, {trade(2 * Hour + 100, "3", 100002)}); journal.writer.flush();
    ASSERT_EQ(store.runPass().failed, 0u);
    journal.heartbeat(2 * Hour + 15000); journal.close();
    located = 0;
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_GT(replayed, 0u);
    EXPECT_EQ(located, 0u); // the prior sealed hour has cached positions
    EXPECT_TRUE(store.read(Id, Minute, Epoch + Hour));
}
TEST_F(ChunkStoreTest, SteadyPassOverClosedDaysFeedsNoTrades) {
    fixture(3); FlowStore source(sourceOptions()); auto o = options(); size_t replayed = 0, loads = 0;
    o.afterRecordForTest = [&](std::stop_token) { ++replayed; };
    o.beforeDayLoadForTest = [&](int64_t day) { if (day >= Epoch && day < Epoch + 3 * Day) ++loads; };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    replayed = loads = 0;
    const auto begin = std::chrono::steady_clock::now();
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
    EXPECT_EQ(replayed, 0u);
    EXPECT_EQ(loads, 0u);
    const auto rendered = metrics.render();
    EXPECT_NE(rendered.find("sentinel_flow_chunk_pending_days{instrument=\"coinbase:BTC-USD\"} 0"), std::string::npos);
    std::cout << "steady_pass_days=3 feed_records=" << replayed << " day_loads=" << loads << " wall_ms=" << ms << '\n';
}
TEST_F(ChunkStoreTest, FirstBackfillReportsEveryDiscoveredDayUntilChecked) {
    fixture(3); FlowStore source(sourceOptions());
    const auto discovered = source.archive("BTC-USD").days.size();
    ASSERT_GT(discovered, 3u);
    auto pending = [&](size_t count) {
        return metrics.render().find("sentinel_flow_chunk_pending_days{instrument=\"coinbase:BTC-USD\"} " +
            std::to_string(count) + "\n") != std::string::npos;
    };
    FlowChunkStore store(source, options());
    EXPECT_FALSE(fs::exists(root / "coinbase" / "BTC-USD" / "epoch"));
    store.initialize(); EXPECT_TRUE(pending(discovered));
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_TRUE(pending(0));
    // A restart must count validation even though the files and epoch exist.
    FlowChunkStore restarted(source, options());
    restarted.initialize(); EXPECT_TRUE(pending(discovered));
    ASSERT_EQ(restarted.runPass().failed, 0u); EXPECT_TRUE(pending(0));
}

TEST_F(ChunkStoreTest, PendingDaysClearsAcrossMidPassRefreshWithGrowingTail) {
    for (const bool grow : {false, true}) {
        fs::remove_all(raw); fs::remove_all(root); fs::remove_all(base / "fld"); fs::create_directory(raw);
        sentinel::metrics::MetricsRegistry local;
        fixture(6);
        Journal live(raw); live.heartbeat(6 * Day + 2 * Hour); live.writer.flush();
        auto sc = sourceOptions(); sc.symbols = {"BTC-USD"};
        FlowStore source(sc);
        auto o = options(); o.metrics = &local;
        auto tick = std::chrono::steady_clock::time_point{};
        o.schedulerNow = [&] { return tick; };
        int n = 0; size_t refreshed = 0;
        o.afterArchiveRefreshForTest = [&] { ++refreshed; };
        o.afterDayForTest = [&](int64_t) {
            tick += std::chrono::seconds(10);
            if (grow) { live.heartbeat(6 * Day + 2 * Hour + 1000 * ++n); live.writer.flush(); }
        };
        FlowChunkStore store(source, o);
        for (int pass = 0; pass < 3; ++pass) {
            SCOPED_TRACE(testing::Message() << "grow=" << grow << " pass=" << pass);
            EXPECT_EQ(store.runPass().failed, 0u);
            EXPECT_NE(local.render().find("sentinel_flow_chunk_pending_days{instrument=\"coinbase:BTC-USD\"} 0\n"), std::string::npos);
        }
        EXPECT_GE(refreshed, 4u); // initial inventories plus the timed mid-pass refresh
    }
}
TEST_F(ChunkStoreTest, GrowingTailReusesUnpublishedBoundsAcrossEachTimedRefresh) {
    fixture(5);
    Journal live(raw);
    live.heartbeat(5 * Day + 2 * Hour); live.writer.flush();
    auto sc = sourceOptions(); sc.symbols = {"BTC-USD"};
    FlowStore source(sc);
    auto o = options();
    auto tick = std::chrono::steady_clock::time_point{};
    o.schedulerNow = [&] { return tick; };
    std::map<int64_t, int> bounds, published;
    size_t days = 0, prepasses = 0;
    o.afterBoundsHourForTest = [&](const auto&, int64_t hour) { ++bounds[hour]; };
    o.afterReplayHourForTest = [&](const auto&, int64_t hour) { ++published[hour]; };
    o.afterBoundsForTest = [&](const auto&) { ++prepasses; };
    o.afterDayForTest = [&](int64_t) {
        tick += std::chrono::seconds(31);
        live.heartbeat(5 * Day + 2 * Hour + 1000 * ++days); live.writer.flush();
    };
    FlowChunkStore store(source, o);
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_GE(prepasses, 4u);
    EXPECT_GE(days, 6u);
    for (int n = 0; n < 5 * 24 + 1; ++n) {
        SCOPED_TRACE(n);
        EXPECT_EQ(bounds[Epoch + n * Hour], 1);
        EXPECT_EQ(published[Epoch + n * Hour], 1);
    }
    const auto firstBounds = bounds, firstPublished = published;
    EXPECT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(bounds, firstBounds);
    EXPECT_EQ(published, firstPublished);
}
#if defined(__APPLE__) || defined(__linux__)
TEST_F(ChunkStoreTest, RestartReusesVerifiedLocatorsAcrossSlowPriorityRefreshes) {
    fixture(6);
    constexpr auto forming = Epoch + 6 * Day;
    Journal live(raw);
    live.heartbeat(6 * Day + Hour + 15000); live.writer.flush();
    auto sc = sourceOptions(); sc.symbols = {"BTC-USD"};
    {
        FlowStore source(sc); FlowChunkStore published(source, options());
        ASSERT_EQ(published.runPass().failed, 0u);
        ASSERT_TRUE(day(published).sections[25].sealed);
    }

    FlowStore source(sc);
    auto o = options();
    auto tick = std::chrono::steady_clock::time_point{};
    source.setLiveRetentionFloor("BTC-USD", forming);
    size_t historical = 0, refreshes = 0;
    std::vector<size_t> checkpoints;
    std::map<int64_t, size_t> pairs, cursors;
    o.schedulerNow = [&] { return tick; };
    o.afterArchiveRefreshForTest = [&] { ++refreshes; };
    o.afterBoundaryPairForTest = [&](int64_t hour) { ++pairs[hour]; };
    o.afterLocateForTest = [&](int64_t hour) { EXPECT_FALSE(hour >= Epoch && hour < forming); };
    o.afterBoundsHourForTest = o.afterReplayHourForTest = [&](const auto&, int64_t hour) {
        EXPECT_FALSE(hour >= Epoch && hour < forming);
    };
    o.afterCursorProbeForTest = [&](int64_t hour) { ++cursors[hour]; };
    o.afterBoundsForTest = [&](const auto&) { checkpoints.push_back(historical); };
    o.beforeDayLoadForTest = [&](int64_t day) {
        if (checkpoints.empty()) return; // initialization
        if (day == forming) {
            tick += std::chrono::seconds(35);
        } else if (day >= Epoch && day < forming) {
            if (!historical) EXPECT_EQ(refreshes, 1u);
            ++historical;
            tick += std::chrono::seconds(15);
            const auto receiveHour = historical < 4 ? Hour : 2 * Hour;
            live.heartbeat(6 * Day + receiveHour + 15000 + 1000 * historical); live.writer.flush();
        }
    };
    FlowChunkStore restarted(source, o);
    const auto result = restarted.runPass();
    ASSERT_EQ(result.failed, 0u);
    EXPECT_TRUE(restarted.read(Id, Minute, forming + Hour));
    EXPECT_EQ(historical, 6u);
    EXPECT_EQ(checkpoints, (std::vector<size_t>{0, 2, 4, 6}));
    for (auto hour = Epoch; hour < forming; hour += Hour) {
        SCOPED_TRACE(hour);
        EXPECT_EQ(pairs[hour], 1u);
        EXPECT_EQ(cursors[hour], 1u);
    }
    EXPECT_NE(metrics.render().find("sentinel_flow_chunk_pending_days{instrument=\"coinbase:BTC-USD\"} 0\n"), std::string::npos);
}

TEST_F(ChunkStoreTest, RestoredSealIsRecheckedAfterSameStatReplacementBeforeDayLoad) {
    fixture(2);
    auto sc = sourceOptions(); sc.symbols = {"BTC-USD"};
    FlowStore source(sc);
    { FlowChunkStore first(source, options()); ASSERT_EQ(first.runPass().failed, 0u); }
    const auto path = raw / "BTC-USD" / "2027" / "01" / "02" / "00.rawl2";
    const auto modified = fs::last_write_time(path);
    const auto replacement = base / "replacement";
    fs::copy_file(path, replacement);
    fs::last_write_time(replacement, modified);
    auto o = options();
    const auto hour = Epoch + 23 * Hour;
    size_t checks = 0;
    bool replaced = false;
    o.afterBoundaryPairForTest = [&](int64_t h) { if (h == hour) ++checks; };
    o.afterLocateForTest = [&](int64_t h) { if (h == hour) ++checks; };
    o.afterBoundsForTest = [&](const auto&) {
        ASSERT_EQ(checks, 1u);
        fs::rename(replacement, path);
        replaced = true;
    };
    FlowChunkStore restarted(source, o);
    ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_TRUE(replaced);
    EXPECT_EQ(checks, 2u);
    EXPECT_TRUE(restarted.read(Id, Minute, hour));
}
#endif

TEST_F(ChunkStoreTest, NewSealFencesOnlyHoursWhoseEvidenceChangedBeforePublication) {
    Journal live(raw); live.snapshot(0);
    for (int t = 0; t < 3; ++t) {
        live.trades(t * Hour + 1000, {trade(t * Hour + 100, std::to_string(t + 10), 100000)});
        live.heartbeat((t + 1) * Hour + 15000);
    }
    live.writer.flush();
    auto sc = sourceOptions(); sc.symbols = {"BTC-USD"};
    FlowStore source(sc); auto o = options();
    bool growing = false, checked = false;
    FlowChunkStore* active = nullptr;
    std::vector<int64_t> replayed, statuses;
    o.afterBoundsForTest = [&](const auto&) {
        if (!growing) return;
        checked = true;
        EXPECT_TRUE(active->read(Id, Minute, Epoch));
        EXPECT_TRUE(active->read(Id, Minute, Epoch + Hour));
        EXPECT_FALSE(active->read(Id, Minute, Epoch + 2 * Hour));
        EXPECT_FALSE(active->read(Id, Minute, Epoch + 3 * Hour));
    };
    o.afterReplayHourForTest = [&](const auto&, auto hour) { replayed.push_back(hour); };
    o.afterStatusHourForTest = [&](const auto&, auto hour) { statuses.push_back(hour); };
    FlowChunkStore store(source, o); active = &store;
    ASSERT_EQ(store.runPass().failed, 0u);
    ASSERT_TRUE(store.read(Id, Minute, Epoch + 2 * Hour));
    growing = true; replayed.clear(); statuses.clear();
    live.trades(3 * Hour + 16000, {trade(3 * Hour + 16000, "13", 100000)});
    live.heartbeat(4 * Hour + 15000); live.close();
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_TRUE(checked);
    EXPECT_EQ(replayed, std::vector<int64_t>{Epoch + 3 * Hour});
    EXPECT_EQ(statuses, std::vector<int64_t>{Epoch + 2 * Hour});
    EXPECT_TRUE(store.read(Id, Minute, Epoch + 2 * Hour));
    EXPECT_TRUE(store.read(Id, Minute, Epoch + 3 * Hour));
}
TEST_F(ChunkStoreTest, MissingGridRetriesWithExponentialBackoffDespiteAbsentFile) {
    Journal journal(raw, "ETH-USD");
    journal.trades(3 * Hour + 1000, {trade(3 * Hour + 100, "first", 100000, "BUY", "ETH-USD")});
    journal.heartbeat(4 * Hour + 15000); journal.close(); // no snapshot anywhere
    auto sourceConfig = sourceOptions(); size_t gridRecords = 0;
    sourceConfig.afterRecordForTest = [&](std::stop_token) { ++gridRecords; };
    FlowStore source(sourceConfig); auto o = options();
    auto now = std::chrono::steady_clock::time_point{};
    o.schedulerNow = [&] { return now; };
    FlowChunkStore store(source, o);
    EXPECT_EQ(store.runPass().failed, 1u); ASSERT_GT(gridRecords, 0u);
    const auto first = gridRecords;
    now += std::chrono::seconds(59); EXPECT_EQ(store.runPass().failed, 0u); EXPECT_EQ(gridRecords, first);
    now += std::chrono::seconds(1); EXPECT_EQ(store.runPass().failed, 1u); EXPECT_GT(gridRecords, first);
    const auto second = gridRecords;
    now += std::chrono::seconds(60); EXPECT_EQ(store.runPass().failed, 0u); EXPECT_EQ(gridRecords, second);
    now += std::chrono::seconds(59); EXPECT_EQ(store.runPass().failed, 0u); EXPECT_EQ(gridRecords, second);
    now += std::chrono::seconds(1); EXPECT_EQ(store.runPass().failed, 1u); EXPECT_GT(gridRecords, second);
    EXPECT_FALSE(fs::exists(store.filePath("coinbase:ETH-USD", Epoch)));
}
TEST_F(ChunkStoreTest, NextDayCaptureDoesNotRetryUnrecordedPreviousDay) {
    { Journal journal(raw);
      journal.snapshot(Day + 13 * Minute);
      journal.trades(Day + 13 * Minute + 1000,
                     {trade(Day + 13 * Minute + 100, "next", 100000)});
      journal.heartbeat(Day + Hour + 15000);
      journal.close(); }
    auto sourceConfig = sourceOptions(); sourceConfig.symbols = {"BTC-USD"};
    FlowStore source(sourceConfig);
    const auto archive = source.archive("BTC-USD");
    ASSERT_TRUE(std::binary_search(archive.days.begin(), archive.days.end(), Epoch));
    ASSERT_EQ(source.sourceState("BTC-USD", Epoch, Epoch + Day, true, 15000),
              FlowStore::SourceState::Absent);
    auto o = options();
    auto now = std::chrono::steady_clock::time_point{};
    o.schedulerNow = [&] { return now; };
    FlowChunkStore store(source, o);
    EXPECT_EQ(store.runPass().failed, 0u);
    EXPECT_FALSE(fs::exists(store.filePath(Id, Epoch)));
    EXPECT_NE(metrics.render().find("sentinel_flow_chunk_build_failures_total{instrument=\"" + Id + "\"} 0\n"),
              std::string::npos);
    now += std::chrono::seconds(60);
    EXPECT_EQ(store.runPass().failed, 0u);
    EXPECT_FALSE(fs::exists(store.filePath(Id, Epoch)));

    { Journal journal(raw);
      journal.snapshot(0);
      journal.trades(1000, {trade(100, "prior", 100000)});
      journal.heartbeat(Hour + 15000);
      journal.close(); }
    rollerOrderByFirstReceive();
    EXPECT_GT(source.archive("BTC-USD").generation, archive.generation);
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_TRUE(fs::exists(store.filePath(Id, Epoch)));
    EXPECT_TRUE(store.read(Id, Minute, Epoch));
}
TEST_F(ChunkStoreTest, FirstBtcDayWithoutAnyBookSnapshotSealsFromExactMetadataGrid) {
    Journal journal(raw);
    journal.trades(3 * Hour + 1000, {trade(3 * Hour + 100, "first", 100000)});
    journal.heartbeat(Day + 15000); journal.close();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto file = day(store);
    EXPECT_EQ(file.grid.rowTickUnits, 100); EXPECT_EQ(file.grid.priceScale, 100);
    EXPECT_TRUE(file.sections[24].sealed); EXPECT_TRUE(file.sections[25].sealed);
    const auto bars = c::toBars(c::decode(file.sections[3].payload, Minute, Epoch + 3 * Hour, 60, false));
    ASSERT_EQ(bars.size(), 1u); EXPECT_EQ(bars.front().count, 1u);
}
TEST_F(ChunkStoreTest, FirstSnapshotInFollowingDayLeadInSealsEarlierTrades) {
    Journal journal(raw, "ETH-USD", "0.00000001", "2999", "3001");
    journal.trades(3 * Hour + 1000, {trade(3 * Hour + 100, "first", 3000, "BUY", "ETH-USD")});
    journal.snapshot(Day + 1000); journal.heartbeat(Day + 15000); journal.close();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto file = c::parseDayFile(readBytes(store.filePath("coinbase:ETH-USD", Epoch)));
    EXPECT_TRUE(file.sections[24].sealed); EXPECT_TRUE(file.sections[25].sealed);
    const auto bars = c::toBars(c::decode(file.sections[3].payload, Minute, Epoch + 3 * Hour, 60, false));
    ASSERT_EQ(bars.size(), 1u); EXPECT_EQ(bars.front().count, 1u);
}
TEST_F(ChunkStoreTest, RestartWithMissingRootRebuildsIdenticalDay) {
    fixture(); FlowStore source(sourceOptions()); std::vector<uint8_t> original;
    { FlowChunkStore store(source, options()); ASSERT_EQ(store.runPass().failed, 0u); original = readBytes(store.filePath(Id, Epoch)); }
    fs::remove_all(root); // this test's private QTemporaryDir only
    FlowChunkStore restarted(source, options()); EXPECT_FALSE(restarted.read(Id, Minute, Epoch));
    ASSERT_EQ(restarted.runPass().failed, 0u); EXPECT_EQ(readBytes(restarted.filePath(Id, Epoch)), original);
}
TEST_F(ChunkStoreTest, RewriteDuringReplayCannotPublishMixedSourceBytes) {
    fixture(); FlowStore source(sourceOptions()); auto o = options(); o.damageRetry = std::chrono::milliseconds(0);
    bool changed = false;
    const auto archive = source.archive("BTC-USD"); const auto path = archive.catalog->files().front().path;
    o.afterRecordForTest = [&](std::stop_token) {
        if (std::exchange(changed, true)) return;
        fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));
    };
    FlowChunkStore store(source, o);
    EXPECT_GT(store.runPass().failed, 0u); EXPECT_FALSE(store.read(Id, Minute, Epoch));
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_TRUE(store.read(Id, Minute, Epoch));
}
TEST_F(ChunkStoreTest, SealSegmentChangeBeforePublicationIsRejectedThenRecovers) {
    constexpr auto forming = Epoch + Day, fresh = forming + 2 * Hour;
    const auto sealFile = fs::path("BTC-USD") / "2027" / "01" / "02" / "03.rawl2";
    for (const bool rewrite : {false, true}) {
        SCOPED_TRACE(rewrite ? "rotation and rewrite inside the seal" : "hourly rotation after the seal");
        const auto dir = base / (rewrite ? "rewrite" : "rotation");
        const auto journals = dir / "raw", other = dir / "new"; // equal header lengths
        fs::create_directories(journals); fs::create_directories(other);
        // One trade each hour. Every hour's seal record is in the next hour's segment.
        const auto history = [](Journal &j) {
            j.snapshot(Day - 2 * Hour);
            for (int h = -2; h < 2; ++h) {
                const auto t = Day + h * Hour;
                j.trades(t + 20000, {trade(t + 16000, std::to_string(h + 3), 100000 + h)});
                j.heartbeat(t + Hour + 15000);
            }
            j.writer.flush();
        };
        const auto newHour = [](Journal &j, const char *size) {
            const auto t = Day + 2 * Hour;
            j.trades(t + 20000, {trade(t + 16000, "5", 100002)});
            auto last = trade(t + Hour - 100, "6", 100002); last["size"] = size;
            j.trades(t + Hour + 1000, {last}); // in the seal's own segment
            j.heartbeat(t + Hour + 15000); j.writer.flush();
        };
        Journal live(journals); history(live);
        auto sc = sourceOptions();
        sc.symbols = {"BTC-USD"}; sc.journalRoot = journals; sc.root = dir / "fld";
        FlowStore source(sc);
        sentinel::metrics::MetricsRegistry local;
        auto o = options(); o.root = dir / "flc"; o.metrics = &local;
        auto now = std::chrono::steady_clock::time_point{};
        o.schedulerNow = [&] { return now; };
        std::vector<int64_t> replayed, announced;
        std::vector<uint8_t> before;
        bool change = false;
        o.onDayPublished = [&](const auto &, int64_t, uint64_t, auto, auto hours, auto) {
            announced.insert(announced.end(), hours.begin(), hours.end());
        };
        o.afterReplayHourForTest = [&](const auto &, int64_t hour) {
            replayed.push_back(hour);
            if (hour != fresh || !std::exchange(change, false)) return;
            before = readBytes(journals / sealFile);
            // The first record of 04:00 closes 03.rawl2 with its index.
            live.heartbeat(Day + 4 * Hour); live.writer.flush();
            if (!rewrite) return;
            // The closed segment also gets another size in trade 6, before the seal record.
            Journal changed(other); history(changed); newHour(changed, "0.7");
            changed.heartbeat(Day + 4 * Hour);
            auto bytes = readBytes(other / sealFile);
            const auto header = 16 + (size_t(before.at(8)) | size_t(before.at(9)) << 8);
            ASSERT_TRUE(std::equal(before.begin() + 8, before.begin() + 12, bytes.begin() + 8));
            std::copy_n(before.begin(), header, bytes.begin()); // same run, segment and start
            std::ofstream out(journals / sealFile, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        };
        static std::vector<std::string> *failures;
        std::vector<std::string> rejected; failures = &rejected;
        const auto previous = qInstallMessageHandler([](QtMsgType, const QMessageLogContext &, const QString &text) {
            if (text.contains("Flow chunk build failed")) failures->push_back(text.toStdString());
        });
        const auto restore = qScopeGuard([&] { qInstallMessageHandler(previous); failures = nullptr; });

        FlowChunkStore store(source, o);
        const auto closedPath = store.filePath(Id, Epoch), formingPath = store.filePath(Id, forming);
        const auto pending = [&] { return c::parseEpochFile(readBytes(formingPath.parent_path() / "epoch")).pending; };
        const auto metric = [&](const std::string &name, int value) {
            return local.render().find(name + "{instrument=\"" + Id + "\"} " + std::to_string(value) + "\n") != std::string::npos;
        };
        const auto derived = [&] { // sections, admission bounds and locators
            std::vector<std::vector<uint8_t>> out;
            for (const auto &path : {closedPath, formingPath}) {
                auto gaps = path; gaps.replace_extension(".idgaps.json");
                for (const auto &file : {path, gaps, fs::path(path.string() + ".loc")}) {
                    out.push_back(readBytes(file)); EXPECT_FALSE(out.back().empty()) << file;
                }
            }
            return out;
        };
        ASSERT_EQ(store.runPass().failed, 0u);
        const auto published = derived();
        const auto old = day(store, forming);
        ASSERT_TRUE(old.sections[1].sealed); ASSERT_FALSE(old.sections[2].sealed);
        ASSERT_TRUE(pending().empty()); ASSERT_TRUE(metric("sentinel_flow_chunk_pending_days", 0));

        newHour(live, "0.2");
        change = true; replayed.clear(); announced.clear();
        EXPECT_EQ(store.runPass().failed, 1u);
        EXPECT_EQ(replayed, std::vector<int64_t>{fresh});
        const auto after = readBytes(journals / sealFile);
        ASSERT_FALSE(before.empty());
        ASSERT_GT(after.size(), before.size());
        // A rotation only appends the closing index. The rewrite changes the sealed bytes.
        EXPECT_EQ(std::equal(before.begin(), before.end(), after.begin()), !rewrite);
        EXPECT_TRUE(sentinel::capture::scan(QString::fromStdString((journals / sealFile).string())).indexed);
        EXPECT_TRUE(fs::exists(journals / sealFile.parent_path() / "04.rawl2"));
        ASSERT_EQ(rejected.size(), 1u);
        EXPECT_TRUE(rejected[0].ends_with(rewrite ? "error=RAWL2 changed during chunk build"
                                                  : "error=RAWL2 source identity changed during chunk build"))
            << rejected[0];
        const auto stillRejected = [&] {
            EXPECT_EQ(derived(), published);
            EXPECT_EQ(std::count(announced.begin(), announced.end(), fresh), 0);
            for (int h = 0; h < 3; ++h) EXPECT_FALSE(store.read(Id, Minute, forming + h * Hour)) << h;
            for (int h = 22; h < 24; ++h) {
                const auto section = store.read(Id, Minute, Epoch + h * Hour);
                ASSERT_TRUE(section) << h;
                EXPECT_EQ(section->bytes, day(store).sections[h].payload);
            }
            EXPECT_EQ(pending(), std::vector<int64_t>{forming});
            EXPECT_TRUE(metric("sentinel_flow_chunk_pending_days", 1));
            EXPECT_TRUE(metric("sentinel_flow_chunk_build_failures_total", 1));
        };
        stillRejected();

        replayed.clear();
        now += std::chrono::milliseconds(59'999);
        EXPECT_EQ(store.runPass().failed, 0u);
        EXPECT_TRUE(replayed.empty());
        stillRejected();

        now += std::chrono::milliseconds(1);
        ASSERT_EQ(store.runPass().failed, 0u);
        EXPECT_EQ(replayed, std::vector<int64_t>{fresh});
        EXPECT_EQ(rejected.size(), 1u);
        EXPECT_TRUE(pending().empty());
        EXPECT_TRUE(metric("sentinel_flow_chunk_pending_days", 0));
        EXPECT_EQ(std::count(announced.begin(), announced.end(), fresh), 1);
        EXPECT_EQ(readBytes(closedPath), published[0]);
        const auto bars = [](const c::DayFile &file, int h) {
            return c::decode(file.sections[h].payload, Minute, file.dayStartMs + h * Hour, 60, false,
                             uint64_t(1) << file.sections[h].stepExponent);
        };
        const auto recovered = day(store, forming);
        for (int h = 0; h < 2; ++h) {
            EXPECT_EQ(c::toBars(bars(recovered, h)), c::toBars(bars(old, h)));
            EXPECT_TRUE(store.read(Id, Minute, forming + h * Hour));
        }
        EXPECT_TRUE(store.read(Id, Minute, fresh));
        const auto hour = bars(recovered, 2);
        ASSERT_EQ(hour.bars, 2u); ASSERT_EQ(hour.grids.size(), 1u);
        EXPECT_EQ(hour.slot[0], 0); EXPECT_EQ(hour.slot[1], 59);
        EXPECT_EQ(hour.baseVol[0], hour.grids[0].baseScale / 10);
        EXPECT_EQ(hour.baseVol[1], hour.grids[0].baseScale * (rewrite ? 7 : 2) / 10);

        // The recovered files equal a build that never saw the change.
        sc.root = dir / "cold-fld"; FlowStore coldSource(sc);
        auto cold = options(); cold.root = dir / "cold-flc"; cold.metrics = nullptr;
        FlowChunkStore rebuilt(coldSource, cold);
        ASSERT_EQ(rebuilt.runPass().failed, 0u);
        EXPECT_EQ(readBytes(rebuilt.filePath(Id, forming)), readBytes(formingPath));
    }
}
TEST_F(ChunkStoreTest, LaterJournalRotationDoesNotInvalidateEarlierDayBuild) {
    fixture(); FlowStore source(sourceOptions()); auto o = options(); bool rotated = false;
    o.afterRecordForTest = [&](std::stop_token) {
        if (std::exchange(rotated, true)) return;
        Journal later(raw); later.snapshot(20 * Day); later.close();
    };
    FlowChunkStore store(source, o);
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_TRUE(store.read(Id, Minute, Epoch));
}
TEST_F(ChunkStoreTest, DamagedHourLeavesHealthySectionsAndBacksOff) {
    fixture();
    const auto victim = raw / "BTC-USD" / "2027" / "01" / "01" / "05.rawl2";
    ASSERT_TRUE(fs::exists(victim)); fs::resize_file(victim, fs::file_size(victim) - 6);
    FlowStore source(sourceOptions()); auto o = options(); size_t replayed = 0;
    o.afterRecordForTest = [&](std::stop_token) { ++replayed; };
    FlowChunkStore store(source, o);
    EXPECT_GT(store.runPass().failed, 0u);
    EXPECT_TRUE(store.read(Id, Minute, Epoch));
    EXPECT_FALSE(store.read(Id, Minute, Epoch + 5 * Hour));
    EXPECT_TRUE(store.read(Id, Minute, Epoch + 8 * Hour));
    replayed = 0; store.runPass(); EXPECT_EQ(replayed, 0u);
}

TEST_F(ChunkStoreTest, StartupPublishesUnchangedInstrumentBeforeAnyOtherReplay) {
    fixture(); fixture(1, "ETH-USD"); FlowStore source(sourceOptions()); uint64_t eth;
    { FlowChunkStore original(source, options()); ASSERT_EQ(original.runPass().failed, 0u); eth = original.epoch("coinbase:ETH-USD"); }
    auto o = options(); o.bigFloors[Id] = 42;
    FlowChunkStore *active = nullptr; bool observed = false;
    o.afterRecordForTest = [&](std::stop_token) {
        if (observed) return;
        observed = true;
        EXPECT_EQ(active->epoch("coinbase:ETH-USD"), eth);
        EXPECT_TRUE(active->read("coinbase:ETH-USD", Minute, Epoch));
        EXPECT_FALSE(active->read(Id, Minute, Epoch));
    };
    FlowChunkStore restarted(source, o); active = &restarted;
    ASSERT_EQ(restarted.runPass().failed, 0u); EXPECT_TRUE(observed);
}

TEST_F(ChunkStoreTest, FormingDayRunsBeforeBackfillAndBetweenOlderDays) {
    fixture(3);
    Journal forming(raw); forming.snapshot(3 * Day + 1000);
    forming.trades(3 * Day + 2000, {trade(3 * Day + 100, "forming", 100000)});
    forming.heartbeat(3 * Day + Hour + 15000);
    forming.writer.flush();
    FlowStore source(sourceOptions()); auto o = options();
    FlowChunkStore *active = nullptr; std::vector<int64_t> order;
    auto tick = std::chrono::steady_clock::time_point{};
    o.schedulerNow = [&] { return tick; };
    bool advanced = false, checked = false;
    o.afterDayForTest = [&](int64_t day) {
        order.push_back(day);
        // The six-hour live floor also covers the preceding day at 01:00.
        // Advance the clock during the first genuinely historical build.
        if (day == Epoch + Day && !advanced) {
            advanced = true;
            forming.heartbeat(3 * Day + 2 * Hour + 15000); forming.close();
            tick += std::chrono::seconds(31);
        }
        if (day == Epoch) {
            checked = true;
            EXPECT_TRUE(active->read(Id, Minute, Epoch + 3 * Day + Hour));
        }
    };
    FlowChunkStore store(source, o); active = &store;
    ASSERT_EQ(store.runPass().failed, 0u);
    ASSERT_GE(order.size(), 3u);
    EXPECT_EQ(order.front(), Epoch + 3 * Day);
    EXPECT_TRUE(advanced); EXPECT_TRUE(checked);
}

TEST_F(ChunkStoreTest, DamagedPreviouslySealedHourAdvancesEpoch) {
    fixture(); FlowStore source(sourceOptions()); auto o = options(); o.damageRetry = std::chrono::milliseconds(0);
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    const auto before = store.epoch(Id);
    const auto victim = raw / "BTC-USD" / "2027" / "01" / "01" / "05.rawl2";
    const auto original = readBytes(victim);
    fs::resize_file(victim, original.size() - 6);
    EXPECT_GT(store.runPass().failed, 0u);
    EXPECT_NE(store.epoch(Id), before);
    EXPECT_FALSE(store.read(Id, Minute, Epoch + 5 * Hour));
    { std::ofstream f(victim, std::ios::binary | std::ios::trunc);
      f.write(reinterpret_cast<const char *>(original.data()), original.size()); }
    fs::last_write_time(victim, fs::last_write_time(victim) + std::chrono::seconds(5));
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_TRUE(store.read(Id, Minute, Epoch + 5 * Hour));
}

TEST_F(ChunkStoreTest, OnlyAffectedDayRetriesFailedEpochWrite) {
    Journal journal(raw); journal.snapshot(-Minute);
    journal.trades(1000, {trade(100, "1", 100000)});
    journal.heartbeat(Hour + 15000); journal.close();
    FlowStore source(sourceOptions()); auto o = options(); o.damageRetry = std::chrono::milliseconds(0); bool fail = false;
    o.beforeEpochWriteForTest = [&] { if (std::exchange(fail, false)) throw std::runtime_error("epoch write"); };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    const auto before = store.epoch(Id);
    const auto victim = source.archive("BTC-USD").catalog->files().front().path;
    fs::last_write_time(victim, fs::last_write_time(victim) + std::chrono::seconds(2));
    fail = true;
    EXPECT_GT(store.runPass().failed, 0u);
    EXPECT_FALSE(store.read(Id, Minute, Epoch));
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_NE(store.epoch(Id), before);
    EXPECT_TRUE(store.read(Id, Minute, Epoch));
}

TEST_F(ChunkStoreTest, HeaderCountersSurviveNewHourAndMetricsCountOnce) {
    Journal journal(raw); journal.snapshot(-Minute);
    journal.trades(Minute + 15000, {trade(100, "late", 100000)});
    journal.heartbeat(Hour + 15000); journal.writer.flush();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    ASSERT_EQ(day(store).lateTrades, 1u);
    journal.trades(Hour + 20000, {trade(Hour + 100, "on-time", 100001)});
    journal.heartbeat(2 * Hour + 15000); journal.close();
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(day(store).lateTrades, 1u);
    const auto counters = metrics.render();
    const auto victim = source.archive("BTC-USD").catalog->files().front().path;
    fs::last_write_time(victim, fs::last_write_time(victim) + std::chrono::seconds(2));
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(day(store).lateTrades, 1u);
    EXPECT_EQ(metrics.render(), counters);
}

TEST_F(ChunkStoreTest, ClosedDayPassDecodesNoCursorRecords) {
    Journal journal(raw); journal.snapshot(-Minute);
    for (int h = 0; h < 24; ++h) {
        const auto t = h * Hour;
        journal.trades(t + 1000, {trade(t + 100, std::to_string(h + 1), 100000 + h)});
        journal.heartbeat(t + Hour + 15000);
    }
    journal.writer.flush();
    FlowStore source(sourceOptions()); auto o = options(); size_t cursorRecords = 0;
    o.afterCursorRecordForTest = [&] { ++cursorRecords; };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    cursorRecords = 0;
    journal.heartbeat(Day + 20000); journal.writer.flush(); // pure append to the open tail
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(cursorRecords, 0u);
    journal.close();
}

#if defined(__APPLE__) || defined(__linux__)
TEST_F(ChunkStoreTest, RotationReusesOnlyCursorsProbedInThisStore) {
    Journal journal(raw); journal.snapshot(13 * Minute);
    for (int h = 0; h < 24; ++h) {
        const auto t = h * Hour + 14 * Minute;
        journal.trades(t, {trade(t - 100, std::to_string(h + 1), 100000 + h)});
        journal.heartbeat((h + 1) * Hour + 5 * Minute);
    }
    journal.writer.flush();
    FlowStore source(sourceOptions()); auto o = options(); o.rules.sealWindowMs = 5 * Minute;
    size_t probes = 0, loads = 0;
    std::vector<int64_t> located;
    std::stop_source cancel; bool armed = false;
    o.beforeDayLoadForTest = [&](int64_t day) {
        if (day != Epoch) return;
        ++loads;
        if (std::exchange(armed, false)) cancel.request_stop();
    };
    o.afterCursorProbeForTest = [&](int64_t) { ++probes; };
    o.afterLocateForTest = [&](int64_t hour) { located.push_back(hour); };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().built, 24u);
    const auto file = store.filePath(Id, Epoch), loc = fs::path(file.string() + ".loc");
    const auto bytes = readBytes(file); const auto epoch = store.epoch(Id);
    ASSERT_TRUE(day(store).sections[25].sealed);
    probes = loads = 0;
    journal.heartbeat(Day + 6 * Minute); journal.writer.flush();
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(loads, 0u); EXPECT_EQ(probes, 0u); EXPECT_TRUE(located.empty());
    journal.heartbeat(Day + Hour + 1000); journal.writer.flush();
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(loads, 1u); EXPECT_EQ(probes, 0u);
    EXPECT_EQ(located, std::vector<int64_t>{Epoch + 23 * Hour}); // the seal file closed
    located.clear();
    const auto locator = readBytes(loc);
    fs::last_write_time(loc, fs::last_write_time(loc) - std::chrono::seconds(5));
    const auto modified = fs::last_write_time(loc);
    auto rotate = [&](int64_t offset) {
        journal.writer.sealSegment(); // another file before the next seal
        journal.heartbeat(Day + Hour + offset); journal.writer.flush();
        probes = loads = 0;
    };
    rotate(2000);
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(loads, 1u); EXPECT_EQ(probes, 0u); EXPECT_TRUE(located.empty());
    EXPECT_EQ(store.epoch(Id), epoch); EXPECT_EQ(readBytes(file), bytes);

    probes = 0;
    FlowChunkStore restarted(source, o);
    ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_EQ(probes, 24u); EXPECT_TRUE(located.empty());
    rotate(3000);
    armed = true;
    EXPECT_TRUE(restarted.runPass(cancel.get_token()).stopped);
    EXPECT_EQ(loads, 1u); EXPECT_EQ(probes, 0u);
    ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_EQ(loads, 2u); EXPECT_EQ(probes, 0u); EXPECT_TRUE(located.empty());
    EXPECT_EQ(restarted.epoch(Id), epoch); EXPECT_EQ(readBytes(file), bytes);
    EXPECT_EQ(readBytes(loc), locator); EXPECT_EQ(fs::last_write_time(loc), modified);

    editLocator(loc, [](auto &json) { json["hours"][5]["cursor"]["record"] = UINT32_MAX; });
    FlowChunkStore repaired(source, o);
    ASSERT_EQ(repaired.runPass().failed, 0u);
    // The corrupt cursor fails its prepass probe and is checked again after relocation.
    EXPECT_EQ(probes, 25u); EXPECT_EQ(located, std::vector<int64_t>{Epoch + 5 * Hour});
    EXPECT_EQ(readBytes(loc), locator); EXPECT_EQ(readBytes(file), bytes);
    journal.close();
}

TEST_F(ChunkStoreTest, CursorReplacementDuringProbeRequiresAnotherRead) {
    Journal journal(raw); journal.snapshot(13 * Minute);
    journal.heartbeat(Hour + 15000); journal.close();
    FlowStore source(sourceOptions()); auto o = options();
    const auto path = source.archive("BTC-USD").catalog->files().front().path;
    const auto mtime = fs::last_write_time(path);
    auto replace = [&] {
        const auto copy = base / "copy";
        fs::copy_file(path, copy);
        fs::last_write_time(copy, mtime);
        fs::rename(copy, path);
        ASSERT_EQ(fs::last_write_time(path), mtime);
    };
    size_t probes = 0; bool armed = false;
    o.afterCursorRecordForTest = [&] {
        ++probes;
        if (std::exchange(armed, false)) replace();
    };
    { FlowChunkStore first(source, o); ASSERT_EQ(first.runPass().built, 1u); }
    FlowChunkStore store(source, o);
    ASSERT_EQ(store.rebuildDay(Id, Epoch).failed, 0u); // reuse from a locator still reads the cursor
    const auto epoch = store.epoch(Id);
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(probes, 0u);
    replace(); armed = true;
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(probes, 1u);
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(probes, 2u);
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(probes, 2u);
    EXPECT_EQ(store.epoch(Id), epoch); EXPECT_TRUE(store.read(Id, Minute, Epoch));
}

TEST_F(ChunkStoreTest, OpenCursorAfterOutageIsProbedUntilSuperseded) {
    Journal journal(raw); journal.snapshot(3 * Hour + 10 * Minute); journal.writer.flush();
    FlowStore source(sourceOptions()); auto o = options(); size_t probes = 0;
    o.afterCursorRecordForTest = [&] { ++probes; };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().built, 3u);
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(probes, 3u);
    journal.writer.sealSegment(); journal.heartbeat(3 * Hour + 11 * Minute); journal.writer.flush();
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(probes, 6u);
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(probes, 6u);
    journal.close();
}
#endif

TEST_F(ChunkStoreTest, CursorFollowsEarlierRunAndItsRemoval) {
    { Journal first(raw); first.snapshot(11 * Minute);
      first.trades(12 * Minute, {trade(12 * Minute, "early", 100000)});
      first.heartbeat(10 * Minute); first.close(); } // receive clock regresses
    { Journal later(raw); later.snapshot(13 * Minute);
      later.trades(14 * Minute, {trade(14 * Minute, "later", 100001)});
      later.heartbeat(Hour + 15000); later.close(); }
    rollerOrderByFirstReceive();
    const auto path = sentinel::roller::JournalReader(raw, "BTC-USD").files().front().path;
    fs::rename(path, base / "held");
    FlowStore source(sourceOptions()); auto o = options(); size_t probes = 0;
    o.afterCursorRecordForTest = [&] { ++probes; };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().built, 1u);
    const auto original = readBytes(store.filePath(Id, Epoch));
    const auto epoch = store.epoch(Id);
    fs::rename(base / "held", path);
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(probes, 1u);
    EXPECT_NE(store.epoch(Id), epoch);
    const auto updated = day(store);
    EXPECT_EQ(updated.regressions, 1u);
    EXPECT_EQ(c::toBars(c::decode(updated.sections[0].payload, Minute, Epoch, 60, false)).size(), 2u);
    fs::remove(path);
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(probes, 2u);
    EXPECT_EQ(readBytes(store.filePath(Id, Epoch)), original);
}

TEST_F(ChunkStoreTest, EmptyFirstEligibleFileForcesRealCursorRead) {
    { Journal first(raw); first.heartbeat(11 * Minute); first.close(); }
    { Journal later(raw); later.snapshot(13 * Minute);
      later.heartbeat(Hour + 15000); later.close(); }
    rollerOrderByFirstReceive();
    const auto path = sentinel::roller::JournalReader(raw, "BTC-USD").files().front().path;
    const auto bytes = readBytes(path);
    uint32_t header = 0; for (unsigned i = 0; i < 4; ++i) header |= uint32_t(bytes[8 + i]) << (8 * i);
    fs::resize_file(path, 16 + header);
    FlowStore source(sourceOptions()); auto o = options(); size_t probes = 0;
    o.afterCursorRecordForTest = [&] { ++probes; };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().built, 1u);
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(probes, 1u);
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(probes, 2u);
    EXPECT_TRUE(store.read(Id, Minute, Epoch));
}

TEST_F(ChunkStoreTest, RotationFindsFirstBlockDamageWithRestoredSizeAndMtime) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto epoch = store.epoch(Id);
    const auto path = raw / "BTC-USD" / "2027" / "01" / "01" / "05.rawl2";
    const auto mtime = fs::last_write_time(path);
    auto bytes = readBytes(path);
    uint32_t header = 0; for (unsigned i = 0; i < 4; ++i) header |= uint32_t(bytes[8 + i]) << (8 * i);
    bytes.at(16 + header + 48) ^= 1;
    { std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size()); }
    fs::last_write_time(path, mtime);
    ASSERT_EQ(fs::last_write_time(path), mtime); ASSERT_EQ(fs::file_size(path), bytes.size());
    Journal next(raw); next.heartbeat(Day + Hour + 1000); next.close();
    EXPECT_GT(store.runPass().failed, 0u);
    EXPECT_NE(store.epoch(Id), epoch);
    EXPECT_FALSE(store.read(Id, Minute, Epoch + 5 * Hour));
    EXPECT_FALSE(store.read(Id, Minute, Epoch + 6 * Hour)); // the damaged file held this hour's cursor
    EXPECT_TRUE(store.read(Id, Minute, Epoch + 8 * Hour));
}

TEST_F(ChunkStoreTest, ReadRevalidatesOnlyItsCopiedIndex) {
    fixture(); FlowStore source(sourceOptions()); auto o = options();
    FlowChunkStore *active = nullptr; bool restored = false;
    o.beforeReadInvalidationForTest = [&] {
        if (restored) return;
        restored = true;
        const auto path = active->filePath(Id, Epoch);
        const auto saved = readBytes(base / "saved.flc");
        { std::ofstream f(path, std::ios::binary | std::ios::trunc);
          f.write(reinterpret_cast<const char *>(saved.data()), saved.size()); }
        fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));
        EXPECT_EQ(active->runPass().failed, 0u);
    };
    FlowChunkStore store(source, o); active = &store;
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto path = store.filePath(Id, Epoch);
    fs::copy_file(path, base / "saved.flc");
    fs::resize_file(path, fs::file_size(path) - 1);
    EXPECT_FALSE(store.read(Id, Minute, Epoch));
    EXPECT_TRUE(restored);
    EXPECT_TRUE(store.read(Id, Minute, Epoch));
}

TEST_F(ChunkStoreTest, SameStatSectionCorruptionIsRejectedByReadCrc) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto path = store.filePath(Id, Epoch);
    const auto modified = fs::last_write_time(path);
    auto encoded = readBytes(path); const auto payload = day(store).sections[0].payload;
    auto at = std::search(encoded.begin(), encoded.end(), payload.begin(), payload.end());
    ASSERT_NE(at, encoded.end()); *at ^= 1;
    { std::ofstream f(path, std::ios::binary | std::ios::trunc);
      f.write(reinterpret_cast<const char *>(encoded.data()), encoded.size()); }
    fs::last_write_time(path, modified);
    EXPECT_FALSE(store.read(Id, Minute, Epoch));
}

TEST_F(ChunkStoreTest, FirstBlockHourFailureLeavesLaterHoursAndBacksOff) {
    fixture();
    const auto victim = raw / "BTC-USD" / "2027" / "01" / "01" / "05.rawl2";
    auto encoded = readBytes(victim);
    uint32_t header = 0; for (unsigned i = 0; i < 4; ++i) header |= uint32_t(encoded[8 + i]) << (8 * i);
    encoded.at(16 + header + 48) ^= 1;
    { std::ofstream f(victim, std::ios::binary | std::ios::trunc);
      f.write(reinterpret_cast<const char *>(encoded.data()), encoded.size()); }
    FlowStore source(sourceOptions()); auto o = options(); size_t replayed = 0;
    o.afterRecordForTest = [&](std::stop_token) { ++replayed; };
    FlowChunkStore store(source, o);
    EXPECT_GT(store.runPass().failed, 0u);
    EXPECT_TRUE(store.read(Id, Minute, Epoch + 8 * Hour));
    replayed = 0; store.runPass(); EXPECT_EQ(replayed, 0u);
}
TEST_F(ChunkStoreTest, FirstBlockDamageAfterSealUsesPerHourBackoff) {
    fixture(); FlowStore source(sourceOptions()); auto o = options(); size_t replayed = 0;
    o.afterRecordForTest = [&](std::stop_token) { ++replayed; };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    const auto victim = raw / "BTC-USD" / "2027" / "01" / "01" / "05.rawl2";
    auto encoded = readBytes(victim);
    uint32_t header = 0; for (unsigned i = 0; i < 4; ++i) header |= uint32_t(encoded[8 + i]) << (8 * i);
    encoded.at(16 + header + 48) ^= 1;
    { std::ofstream f(victim, std::ios::binary | std::ios::trunc);
      f.write(reinterpret_cast<const char *>(encoded.data()), encoded.size()); }
    EXPECT_GT(store.runPass().failed, 0u);
    EXPECT_FALSE(store.read(Id, Minute, Epoch + 5 * Hour));
    EXPECT_TRUE(store.read(Id, Minute, Epoch + 8 * Hour));
    replayed = 0; store.runPass(); EXPECT_EQ(replayed, 0u);
}

TEST_F(ChunkStoreTest, OfflineDiffListsEveryMovedTrade) {
    Journal j(raw); j.snapshot(-Minute);
    j.trades(1000, {trade(100, "1", 100000)});
    j.trades(Minute + 300000, {trade(200, "2", 100001)});
    j.heartbeat(Day + 300000); j.close();
    FlowStore source(sourceOptions()); ASSERT_EQ(source.runPass().failed, 0u);
    QProcess process;
    process.start(testpaths::qenv("FLOW_CHUNK_DIFF_EXE"), {QString::fromStdString(raw.string()), QString::fromStdString(hmc.string()),
        QString::fromStdString(source.root().string()), QString::fromStdString((base / "diff").string()),
        "BTC-USD", "2027-01-01"});
    ASSERT_TRUE(process.waitForFinished(60000));
    const auto output = process.readAllStandardOutput().toStdString();
    EXPECT_EQ(process.exitCode(), 0) << process.readAllStandardError().toStdString() << output;
    EXPECT_NE(output.find("differing_bars=1 trades_moved=1 late_trades=1"), std::string::npos) << output;
    EXPECT_NE(output.find("moved=excluded id=2"), std::string::npos) << output;
    EXPECT_NE(output.find("legacy_membership_proven=1"), std::string::npos) << output;
    QProcess repeated;
    repeated.start(testpaths::qenv("FLOW_CHUNK_DIFF_EXE"), {QString::fromStdString(raw.string()), QString::fromStdString(hmc.string()),
        QString::fromStdString(source.root().string()), QString::fromStdString((base / "diff").string()),
        "BTC-USD", "2027-01-01"});
    ASSERT_TRUE(repeated.waitForFinished(60000));
    EXPECT_EQ(repeated.exitCode(), 0) << repeated.readAllStandardError().toStdString();
    EXPECT_NE(repeated.readAllStandardOutput().toStdString().find("differing_bars=1 trades_moved=1"), std::string::npos);
}


TEST_F(ChunkStoreTest, MidnightPrioritySealsBothProductsBeforeOlderBackfill) {
    fixture(3); fixture(3, "ETH-USD");
    FlowStore source(sourceOptions());
    source.setLiveRetentionFloor("BTC-USD", Epoch + 2 * Day + 17 * Hour);
    source.setLiveRetentionFloor("ETH-USD", Epoch + 2 * Day + 17 * Hour);
    auto o = options(); FlowChunkStore *active = nullptr; bool sawBackfill = false;
    o.afterDayForTest = [&](int64_t day) {
        if (day != Epoch + Day || sawBackfill) return;
        sawBackfill = true;
        EXPECT_TRUE(active->read(Id, Minute, Epoch + 2 * Day + 23 * Hour));
        EXPECT_TRUE(active->read("coinbase:ETH-USD", Minute, Epoch + 2 * Day + 23 * Hour));
    };
    FlowChunkStore store(source, o); active = &store;
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_TRUE(sawBackfill);
}
TEST_F(ChunkStoreTest, SteadyInventoryRefreshCountIsIndependentOfClosedDays) {
    fixture(12); FlowStore source(sourceOptions());
    auto o = options(); size_t refreshed = 0, closedLoads = 0;
    o.beforeDayLoadForTest = [&](int64_t day) { if (day >= Epoch && day < Epoch + 12 * Day) ++closedLoads; };
    o.afterArchiveRefreshForTest = [&] { ++refreshed; };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    refreshed = 0; closedLoads = 0;
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(closedLoads, 0u);
    EXPECT_LE(refreshed, source.options().symbols.size());
}
TEST_F(ChunkStoreTest, PriorityFailureBacksOffWithinTheSamePass) {
    fixture(3); fixture(3, "ETH-USD");
    const auto victim = raw / "BTC-USD" / "2027" / "01" / "03" / "05.rawl2";
    ASSERT_TRUE(fs::exists(victim)); fs::resize_file(victim, fs::file_size(victim) - 6);
    FlowStore source(sourceOptions());
    source.setLiveRetentionFloor("BTC-USD", Epoch + 2 * Day + 17 * Hour);
    source.setLiveRetentionFloor("ETH-USD", Epoch + 2 * Day + 17 * Hour);
    auto o = options(); auto tick = std::chrono::steady_clock::time_point{};
    o.schedulerNow = [&] { return tick; };
    size_t priorityWrites = 0; FlowChunkStore *active = nullptr; bool checkedOtherProduct = false;
    o.afterDayForTest = [&](int64_t day) {
        if (day == Epoch + 2 * Day) ++priorityWrites;
        if (day == Epoch + Day && !checkedOtherProduct) {
            checkedOtherProduct = true;
            EXPECT_TRUE(active->read("coinbase:ETH-USD", Minute, Epoch + 2 * Day + 23 * Hour));
            // Force a new archive generation while day 2 is still damaged.
            Journal next(raw); next.snapshot(3 * Day + 1000); next.close();
            tick += std::chrono::seconds(65); // beyond backoff, still one attempt in this pass
        }
    };
    FlowChunkStore store(source, o); active = &store;
    EXPECT_GT(store.runPass().failed, 0u);
    EXPECT_EQ(priorityWrites, 2u); // one attempted day per instrument, no retry after rotation
    EXPECT_TRUE(checkedOtherProduct);
}
TEST_F(ChunkStoreTest, PriorityRefreshIsRateLimitedToThirtySeconds) {
    fixture(6); auto sourceConfig = sourceOptions(); sourceConfig.symbols = {"BTC-USD"};
    FlowStore source(sourceConfig);
    auto o = options(); auto tick = std::chrono::steady_clock::time_point{};
    o.schedulerNow = [&] { return tick; };
    size_t refreshed = 0, builtDays = 0;
    o.afterArchiveRefreshForTest = [&] { ++refreshed; };
    o.afterDayForTest = [&](int64_t) { ++builtDays; tick += std::chrono::seconds(10); };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(builtDays, 7u); // six journal days plus the prior-day receive tail
    // One initial inventory, one post-build inventory per day, and one
    // priority refresh after 30 seconds of historical work.
    EXPECT_EQ(refreshed, 1u + builtDays + 1u);
}
TEST_F(ChunkStoreTest, LocatorRejectsChangedDayFileBinding) {
    fixture(); FlowStore source(sourceOptions());
    { FlowChunkStore first(source, options()); ASSERT_EQ(first.runPass().failed, 0u);
      auto file = day(first); ++file.lateTrades;
      const auto encoded = c::encodeDayFile(file);
      std::ofstream out(first.filePath(Id, Epoch), std::ios::binary | std::ios::trunc);
      out.write(reinterpret_cast<const char *>(encoded.data()), encoded.size()); }
    auto o = options(); size_t located = 0; o.afterLocateForTest = [&](int64_t) { ++located; };
    FlowChunkStore restarted(source, o); ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_GT(located, 0u);
}
TEST_F(ChunkStoreTest, LocatorRejectsInvalidSavedBoundaryRecord) {
    fixture(); FlowStore source(sourceOptions());
    fs::path loc;
    { FlowChunkStore first(source, options()); ASSERT_EQ(first.runPass().failed, 0u);
      loc = first.filePath(Id, Epoch).string() + ".loc"; }
    editLocator(loc, [](auto &json) { json["hours"][5]["first"]["record"] = UINT32_MAX; });
    auto o = options(); size_t located = 0; o.afterLocateForTest = [&](int64_t) { ++located; };
    FlowChunkStore restarted(source, o); ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_GT(located, 0u);
}
TEST_F(ChunkStoreTest, LocatorRejectsHourPrefixMismatch) {
    fixture(); FlowStore source(sourceOptions());
    fs::path loc;
    { FlowChunkStore first(source, options()); ASSERT_EQ(first.runPass().failed, 0u);
      loc = first.filePath(Id, Epoch).string() + ".loc"; }
    editLocator(loc, [](nlohmann::json &json) { json["hours"][5]["prefix"] = json["hours"][5]["prefix"].get<uint64_t>() + 1; });
    auto o = options(); size_t located = 0; o.afterLocateForTest = [&](int64_t) { ++located; };
    FlowChunkStore restarted(source, o); ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_GT(located, 0u);
}
TEST_F(ChunkStoreTest, LocatorOwnCrcRejectsSinglePositionDigitFlip) {
    fixture(); FlowStore source(sourceOptions());
    fs::path loc;
    { FlowChunkStore first(source, options()); ASSERT_EQ(first.runPass().failed, 0u);
      loc = first.filePath(Id, Epoch).string() + ".loc"; }
    // Pick two valid record positions in one boundary block. Without the
    // locator's own CRC, the modified first position passes boundary checks.
    auto json = nlohmann::json::parse(readBytes(loc));
    const auto catalog = source.archive("BTC-USD").catalog;
    size_t chosen = 24; uint32_t alternate = 0;
    for (size_t h = 0; h < 24; ++h) {
        const auto first = json["hours"][h]["first"].get<sentinel::roller::JournalPos>();
        sentinel::roller::JournalReader reader(*catalog, first);
        sentinel::roller::JournalRecord a, b;
        if (reader.next(a) && reader.next(b) && a.pos.block == b.pos.block &&
            a.pos.run == b.pos.run && a.pos.record < 10 && b.pos.record < 10 &&
            a.pos.record != b.pos.record) { chosen = h; alternate = b.pos.record; break; }
    }
    ASSERT_LT(chosen, 24u);
    const auto original = json["hours"][chosen]["first"]["record"].get<uint32_t>();
    auto rawLoc = readBytes(loc);
    auto at = std::string(rawLoc.begin(), rawLoc.end()).find(R"("first":)");
    for (size_t h = 0; h < chosen; ++h)
        at = std::string(rawLoc.begin(), rawLoc.end()).find(R"("first":)", at + 1);
    ASSERT_NE(at, std::string::npos);
    at = std::string(rawLoc.begin(), rawLoc.end()).find(R"("record":)", at);
    ASSERT_NE(at, std::string::npos); at += 9;
    ASSERT_EQ(rawLoc[at], '0' + original);
    rawLoc[at] = '0' + alternate;
    { std::ofstream out(loc, std::ios::binary | std::ios::trunc);
      out.write(reinterpret_cast<const char *>(rawLoc.data()), rawLoc.size()); }
    auto o = options(); size_t located = 0; o.afterLocateForTest = [&](int64_t) { ++located; };
    FlowChunkStore restarted(source, o); ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_GT(located, 0u);
}
TEST_F(ChunkStoreTest, ClosedSealFileUpgradePersistsAcrossSecondRestart) {
    Journal journal(raw); journal.snapshot(-Minute);
    journal.trades(1000, {trade(100, "1", 100000)});
    journal.heartbeat(Hour + 15000); journal.writer.flush();
    FlowStore source(sourceOptions());
    { FlowChunkStore first(source, options()); ASSERT_EQ(first.runPass().failed, 0u); }
    journal.close();
    auto o = options(); size_t located = 0; o.afterLocateForTest = [&](int64_t) { ++located; };
    { FlowChunkStore upgraded(source, o); ASSERT_EQ(upgraded.runPass().failed, 0u); EXPECT_GT(located, 0u); }
    located = 0;
    { FlowChunkStore second(source, o); ASSERT_EQ(second.runPass().failed, 0u); EXPECT_EQ(located, 0u); }
}
TEST_F(ChunkStoreTest, FailedEpochWriteCannotMarkDayPendingInMemory) {
    fixture();
    FlowStore source(sourceOptions()); auto o = options(); o.damageRetry = std::chrono::milliseconds(0);
    bool fail = false; size_t writes = 0;
    o.beforeEpochWriteForTest = [&] { ++writes; if (fail) throw std::runtime_error("epoch write"); };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    const auto before = store.epoch(Id);
    const auto oldWrites = writes;
    const auto victim = raw / "BTC-USD" / "2027" / "01" / "01" / "05.rawl2";
    fs::last_write_time(victim, fs::last_write_time(victim) + std::chrono::seconds(2));
    fail = true;
    EXPECT_GT(store.runPass().failed, 0u);
    EXPECT_FALSE(store.read(Id, Minute, Epoch));
    EXPECT_GT(store.runPass().failed, 0u);
    EXPECT_FALSE(store.read(Id, Minute, Epoch));
    EXPECT_EQ(writes, oldWrites + 2);
    fail = false;
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_NE(store.epoch(Id), before);
    EXPECT_TRUE(store.read(Id, Minute, Epoch));
}
TEST_F(ChunkStoreTest, ServingUsesStoredPrefixStepAndHashes) {
    Journal journal(raw); journal.snapshot(-Minute);
    journal.trades(1000, {trade(100, "1", 100000), trade(200, "2", 10000000)});
    journal.heartbeat(Hour + 15000); journal.close();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    recording::FlowChunkService service(store, 1024 * 1024, &metrics);
    protocol::chunks::Key rows{Id, "flow.rows", Minute, 1, Epoch};
    auto summary = rows; summary.channel = "flow.summary"; summary.priceStep = 0;
    const auto stored = store.read(Id, Minute, Epoch); ASSERT_TRUE(stored); ASSERT_GT(stored->stepExponent, 0);
    auto reply = service.serve(rows); ASSERT_TRUE(reply.bytes);
    const auto r = protocol::chunks::decode(*reply.bytes);
    EXPECT_EQ(r.payload, stored->bytes); EXPECT_EQ(r.key.priceStep, uint64_t(1) << stored->stepExponent);
    auto sreply = service.serve(summary); ASSERT_TRUE(sreply.bytes);
    const auto s = protocol::chunks::decode(*sreply.bytes);
    EXPECT_EQ(s.payload, (std::vector<uint8_t>(stored->bytes.begin(), stored->bytes.begin() + stored->summaryLength)));
    EXPECT_NE(s.contentHash, r.contentHash); EXPECT_EQ(s.key.priceStep, 0u);
    const auto nm = protocol::chunks::decode(*service.serve(rows, r.contentHash).bytes);
    EXPECT_EQ(nm.kind, protocol::chunks::Kind::NotModified); EXPECT_EQ(nm.epoch, store.epoch(Id));
    EXPECT_EQ(nm.key.priceStep, r.key.priceStep); EXPECT_EQ(nm.committedThroughMs, Epoch + Hour);
    EXPECT_EQ(protocol::chunks::decode(*service.serve(rows, r.contentHash ^ 1).bytes).kind, protocol::chunks::Kind::Chunk);
    rows.startMs += Hour;
    EXPECT_EQ(protocol::chunks::decode(*service.serve(rows, r.contentHash).bytes).error, protocol::chunks::Error::Unavailable);
    EXPECT_GE(service.stats().hits, 3u); EXPECT_EQ(service.stats().misses, 1u);
    EXPECT_NE(metrics.render().find("sentinel_flow_chunk_cache_hits_total 3"), std::string::npos);
}
TEST_F(ChunkStoreTest, ServingFenceDropsCacheAndInFlightBeforeEpochWrite) {
    fixture(); fixture(1, "ETH-USD"); FlowStore source(sourceOptions()); auto o = options();
    recording::FlowChunkService* service = nullptr;
    protocol::chunks::Key key{Id, "flow.rows", Minute, 1, Epoch};
    recording::FlowChunkService::Reply inflight;
    uint64_t hash = 0; bool observed = false;
    o.beforeEpochWriteForTest = [&] {
        observed = true;
        const auto refused = protocol::chunks::decode(*service->serve(key, hash).bytes);
        EXPECT_EQ(refused.kind, protocol::chunks::Kind::Error);
        EXPECT_EQ(refused.error, protocol::chunks::Error::Unavailable);
        EXPECT_FALSE(service->admit(key, inflight, [] { ADD_FAILURE() << "fenced reply admitted"; }));
    };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    recording::FlowChunkService serving(store); service = &serving;
    inflight = service->serve(key); ASSERT_TRUE(inflight.bytes); hash = protocol::chunks::decode(*inflight.bytes).contentHash;
    const auto before = store.epoch(Id);
    auto eth = key; eth.instrument = "coinbase:ETH-USD";
    auto untouched = service->serve(eth); ASSERT_TRUE(untouched.bytes);
    const auto victim = raw / "BTC-USD" / "2027" / "01" / "01" / "05.rawl2";
    fs::last_write_time(victim, fs::last_write_time(victim) + std::chrono::seconds(2));
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_TRUE(observed); EXPECT_NE(store.epoch(Id), before);
    EXPECT_FALSE(service->admit(key, inflight, [] { ADD_FAILURE(); }));
    const auto hits = service->stats().hits;
    EXPECT_EQ(service->serve(eth).bytes, untouched.bytes); EXPECT_EQ(service->stats().hits, hits + 1);
    const auto fresh = protocol::chunks::decode(*service->serve(key, hash).bytes);
    EXPECT_EQ(fresh.epoch, store.epoch(Id)); EXPECT_EQ(fresh.kind, protocol::chunks::Kind::NotModified);
    EXPECT_EQ(service->stats().evictions, 0u); // invalidation is not a budget eviction
}
TEST_F(ChunkStoreTest, ServingWithdrawnFileInvalidatesCacheAndSameEpochInFlightReply) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u); recording::FlowChunkService service(store);
    protocol::chunks::Key key{Id, "flow.rows", Minute, 1, Epoch};
    auto inflight = service.serve(key); ASSERT_TRUE(inflight.bytes);
    const auto hash = protocol::chunks::decode(*inflight.bytes).contentHash;
    const auto epoch = store.epoch(Id);
    { std::ofstream corrupt(store.filePath(Id, Epoch), std::ios::trunc); corrupt << "damaged"; }
    const auto refused = service.serve(key, hash); ASSERT_TRUE(refused.bytes);
    EXPECT_EQ(protocol::chunks::decode(*refused.bytes).error, protocol::chunks::Error::Unavailable);
    EXPECT_GE(service.stats().bytes, inflight.bytes->capacity()); EXPECT_EQ(store.epoch(Id), epoch);
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_EQ(store.epoch(Id), epoch);
    EXPECT_FALSE(service.admit(key, inflight, [] { ADD_FAILURE() << "withdrawn generation admitted"; }));
    inflight.bytes.reset(); EXPECT_EQ(service.stats().bytes, 0u);
    const auto fresh = service.serve(key, hash); ASSERT_TRUE(fresh.bytes);
    EXPECT_EQ(protocol::chunks::decode(*fresh.bytes).kind, protocol::chunks::Kind::NotModified);
}
TEST_F(ChunkStoreTest, ServingPendingRuleChangeNeverConfirmsOldHash) {
    fixture(); FlowStore source(sourceOptions()); uint64_t hash;
    protocol::chunks::Key key{Id, "flow.rows", Minute, 1, Epoch};
    { FlowChunkStore original(source, options()); ASSERT_EQ(original.runPass().failed, 0u);
      recording::FlowChunkService service(original); hash = protocol::chunks::decode(*service.serve(key).bytes).contentHash; }
    auto o = options(); ++o.rules.builderVersion;
    FlowChunkStore pending(source, o); pending.initialize(); recording::FlowChunkService service(pending);
    const auto reply = protocol::chunks::decode(*service.serve(key, hash).bytes);
    EXPECT_EQ(reply.kind, protocol::chunks::Kind::Error); EXPECT_EQ(reply.error, protocol::chunks::Error::Unavailable);
}
TEST_F(ChunkStoreTest, ServingSixteenDaysAssemblesOnceForBothChannelsAndAvailability) {
    fixture(10); FlowStore source(sourceOptions()); auto o = options(); size_t reads = 0;
    o.afterSectionReadForTest = [&] { ++reads; };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    recording::FlowChunkService service(store);
    protocol::chunks::Key key{Id, "flow.rows", Day, 1, heatmap::chunkStartOf(Day, Epoch)};
    const auto a = service.serve(key); ASSERT_TRUE(a.bytes);
    EXPECT_EQ(protocol::chunks::decode(*a.bytes).kind, protocol::chunks::Kind::Chunk);
    EXPECT_EQ(service.serve(key).bytes, a.bytes);
    key.channel = "flow.summary"; key.priceStep = 0;
    EXPECT_EQ(protocol::chunks::decode(*service.serve(key).bytes).kind, protocol::chunks::Kind::Chunk);
    ASSERT_TRUE(service.availability(Id)); ASSERT_TRUE(service.availability(Id));
    EXPECT_EQ(reads, 1u);
}
TEST_F(ChunkStoreTest, ServingCachedSixteenDaysRechecksUnrecordedSourceDays) {
    fixture(10); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u); recording::FlowChunkService service(store);
    protocol::chunks::Key key{Id, "flow.rows", Day, 1, heatmap::chunkStartOf(Day, Epoch)};
    const auto cached = service.serve(key); ASSERT_TRUE(cached.bytes);
    const auto frame = protocol::chunks::decode(*cached.bytes); ASSERT_EQ(frame.kind, protocol::chunks::Kind::Chunk);
    const auto missingDay = key.startMs < Epoch - Day ? key.startMs : Epoch + 11 * Day;
    ASSERT_LT(missingDay, key.startMs + 16 * Day);
    Journal later(raw); later.snapshot(missingDay - Epoch); later.close();
    source.archive("BTC-USD"); // Shared inventory moves before the chunk builder.
    const auto reply = service.serve(key, frame.contentHash); ASSERT_TRUE(reply.bytes);
    EXPECT_EQ(protocol::chunks::decode(*reply.bytes).error, protocol::chunks::Error::Unavailable);
}
TEST_F(ChunkStoreTest, SameEpochPublishBetweenStampAndVerifyIsRetried) {
    Journal first(raw); first.snapshot(-Minute); first.trades(1000, {trade(100, "1", 100000)});
    first.heartbeat(Hour + 15000); first.close();
    FlowStore source(sourceOptions()); auto o = options(); bool refresh = false;
    FlowChunkStore* storePtr = nullptr;
    o.beforeVerifyForTest = [&] { if (std::exchange(refresh, false)) ASSERT_EQ(storePtr->runPass().failed, 0u); };
    FlowChunkStore store(source, o); storePtr = &store; ASSERT_EQ(store.runPass().failed, 0u);
    recording::FlowChunkService service(store);
    protocol::chunks::Key key{Id, "flow.rows", Minute, 1, Epoch};
    const auto original = service.serve(key); ASSERT_TRUE(original.bytes);
    const auto hash = protocol::chunks::decode(*original.bytes).contentHash;
    const auto epoch = store.epoch(Id);
    Journal later(raw); later.snapshot(Hour + 20000);
    // A bound would change the previous hour's coverage and epoch. Seal
    // an empty hour to exercise same-epoch publication during verification.
    later.heartbeat(2 * Hour + 15000); later.close();
    refresh = true;
    const auto reply = service.serve(key, hash); ASSERT_TRUE(reply.bytes);
    const auto frame = protocol::chunks::decode(*reply.bytes);
    EXPECT_EQ(frame.kind, protocol::chunks::Kind::NotModified);
    EXPECT_EQ(frame.epoch, epoch);
    EXPECT_FALSE(refresh);
    EXPECT_EQ(service.stats().evictions, 0u); // replacing a cached generation is not budget pressure
}
TEST_F(ChunkStoreTest, TransientVerifyFailureWithUnchangedStampIsRetried) {
    fixture(); FlowStore source(sourceOptions()); auto o = options();
    bool armed = false; int verifies = 0;
    o.rejectVerifyForTest = [&] { return armed && ++verifies == 1; };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    recording::FlowChunkService service(store);
    protocol::chunks::Key key{Id, "flow.rows", Minute, 1, Epoch};
    const auto original = service.serve(key); ASSERT_TRUE(original.bytes);
    const auto hash = protocol::chunks::decode(*original.bytes).contentHash;
    armed = true;
    const auto reply = service.serve(key, hash); ASSERT_TRUE(reply.bytes);
    EXPECT_EQ(verifies, 2);
    EXPECT_EQ(protocol::chunks::decode(*reply.bytes).kind, protocol::chunks::Kind::NotModified);
}
TEST_F(ChunkStoreTest, OversizeFrameFailureIsRememberedForItsStamp) {
    fixture(); FlowStore source(sourceOptions()); auto o = options(); size_t reads = 0;
    o.afterSectionReadForTest = [&] { ++reads; };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    recording::FlowChunkService service(store);
    service.beforeEncodeForTest = [](auto& frame) {
        if (frame.key.channel == "flow.rows") frame.payload.resize(protocol::chunks::MaxFrameBytes + 1, 3);
    };
    protocol::chunks::Key key{Id, "flow.rows", Minute, 1, Epoch};
    for (int n = 0; n < 2; ++n) {
        const auto reply = service.serve(key); ASSERT_TRUE(reply.bytes);
        EXPECT_EQ(protocol::chunks::decode(*reply.bytes).error, protocol::chunks::Error::BuildFailed);
    }
    EXPECT_EQ(reads, 1u);
}
TEST_F(ChunkStoreTest, UnrelatedCachedKeyIsNotBlockedByAnotherDiskRead) {
    fixture(3); FlowStore source(sourceOptions()); auto o = options();
    std::promise<void> entered, release; auto gate = release.get_future().share();
    std::atomic<bool> pause = false, once = false;
    o.afterSectionReadForTest = [&] {
        if (pause && !once.exchange(true)) { entered.set_value(); gate.wait(); }
    };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    recording::FlowChunkService service(store);
    protocol::chunks::Key slow{Id, "flow.rows", Minute, 1, Epoch};
    auto fast = slow; fast.startMs += 32 * Hour; // collides with the former 32-shard build lock
    ASSERT_TRUE(service.serve(fast).bytes); pause = true;
    auto pending = std::async(std::launch::async, [&] { return service.serve(slow); });
    auto cleanup = qScopeGuard([&] { release.set_value(); pending.wait(); });
    ASSERT_EQ(entered.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    auto hit = std::async(std::launch::async, [&] { return service.serve(fast); });
    const auto status = hit.wait_for(std::chrono::seconds(2));
    if (status != std::future_status::ready) {
        ADD_FAILURE() << "unrelated cache hit waited behind a disk read";
        release.set_value(); cleanup.dismiss();
    }
    EXPECT_TRUE(hit.get().bytes);
}
TEST_F(ChunkStoreTest, ConcurrentAvailabilitySharesOneStatScanPerGeneration) {
    fixture(2); FlowStore source(sourceOptions()); auto o = options();
    std::atomic<size_t> scans = 0, stats = 0;
    o.afterAvailabilityReadForTest = [&] { ++scans; };
    o.afterAvailabilityStatForTest = [&] { ++stats; };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    recording::FlowChunkService service(store);
    std::vector<std::future<std::optional<FlowChunkStore::Snapshot>>> subscribers;
    for (int n = 0; n < 8; ++n) subscribers.push_back(std::async(std::launch::async, [&] {
        return service.availability(Id);
    }));
    for (auto& result : subscribers) ASSERT_TRUE(result.get());
    const auto indexedDays = source.archive("BTC-USD").days.size();
    EXPECT_EQ(scans, 1u); EXPECT_EQ(stats, 3u); // three indexed files, one pass across all levels
    EXPECT_LT(stats, 3 * indexedDays);
    const auto firstStats = stats.load();
    source.setLiveRetentionFloor("BTC-USD", Epoch - 6 * Hour);
    ASSERT_TRUE(service.availability(Id));
    EXPECT_EQ(scans, 2u); EXPECT_EQ(stats, 2 * firstStats);
}
TEST_F(ChunkStoreTest, SixteenDayInteriorUnrecordedIsRefusedAcrossRestart) {
    // Two capture runs surround a whole absent UTC day. Resume after 02:00
    // so no receive-tail file is created in the absent day.
    auto run = [&](int from, int through, bool first) {
        Journal journal(raw);
        if (!first) journal.snapshot(from * Day + 3 * Hour);
        for (int d = from; d <= through; ++d) for (int h = 0; h < 24; ++h) {
            if (!first && d == from && h < 3) continue;
            const auto t = d * Day + h * Hour;
            if (h == 0) journal.snapshot(t);
            journal.trades(t + 1000, {trade(t + 100, std::to_string(1 + d * 24 + h), 100000 + h)});
            if (d != 3 || h != 23) journal.heartbeat(t + Hour + 15000);
        }
        journal.close();
    };
    run(0, 3, true);
    run(5, 10, false); // Day 4 has no RAWL2 file; day 10 seals day 9.
    FlowStore source(sourceOptions());
    const auto archive = source.archive("BTC-USD");
    ASSERT_EQ(archive.days.front(), Epoch - Day); // Inventory includes the prior-day receive tail.
    ASSERT_FALSE(std::binary_search(archive.days.begin(), archive.days.end(), Epoch + 4 * Day));
    ASSERT_EQ(source.sourceState("BTC-USD", Epoch + 4 * Day, Epoch + 5 * Day), FlowStore::SourceState::Absent);
    const auto chunkStart = heatmap::chunkStartOf(Day, Epoch);
    ASSERT_EQ(chunkStart + 16 * Day, Epoch + 10 * Day);
    uint64_t epoch;
    {
        FlowChunkStore store(source, options()); ASSERT_EQ(store.runPass().failed, 0u);
        for (int d = -1; d <= 9; ++d) {
            if (d == 4) continue;
            ASSERT_TRUE(store.stamp(Id, Hour, Epoch + d * Day)) << "unsealed recorded day " << d;
        }
        ASSERT_FALSE(store.stamp(Id, Day, chunkStart));
        ASSERT_FALSE(store.read(Id, Day, chunkStart));
        EXPECT_TRUE(store.sealed(Id, Day).ranges.empty());
        epoch = store.epoch(Id);
    }
    FlowChunkStore restarted(source, options());
    ASSERT_EQ(restarted.runPass().failed, 0u);
    EXPECT_EQ(restarted.epoch(Id), epoch);
    for (int d = -1; d <= 9; ++d) {
        if (d == 4) continue;
        ASSERT_TRUE(restarted.stamp(Id, Hour, Epoch + d * Day)) << "unsealed recorded day after restart " << d;
    }
    EXPECT_FALSE(restarted.stamp(Id, Day, chunkStart));
    EXPECT_FALSE(restarted.read(Id, Day, chunkStart));
    EXPECT_TRUE(restarted.sealed(Id, Day).ranges.empty());
}
TEST_F(ChunkStoreTest, ServingCacheIsByteBoundedAndEvictsLeastRecentlyUsed) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    recording::FlowChunkService service(store, 4096);
    protocol::chunks::Key key{Id, "flow.rows", Minute, 1, Epoch};
    for (int h = 0; h < 24; ++h) {
        key.startMs = Epoch + h * Hour; ASSERT_TRUE(service.serve(key).bytes); EXPECT_LE(service.stats().bytes, 4096u);
    }
    EXPECT_GT(service.stats().evictions, 0u);
    const auto misses = service.stats().misses; service.serve(key); EXPECT_EQ(service.stats().misses, misses);
    key.startMs = Epoch; service.serve(key); EXPECT_EQ(service.stats().misses, misses + 1);
    recording::FlowChunkService disabled(store, 0); disabled.serve(key);
    EXPECT_EQ(disabled.stats().bytes, 0u);
}
TEST_F(ChunkStoreTest, AvailabilitySnapshotCoalescesAndTracksLiveFloorAndEpoch) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u); source.setLiveRetentionFloor("BTC-USD", Epoch - 6 * Hour);
    auto snapshot = store.snapshot(Id); ASSERT_TRUE(snapshot);
    EXPECT_EQ(snapshot->liveFromMs, Epoch - 6 * Hour); EXPECT_EQ(snapshot->epoch, store.epoch(Id));
    EXPECT_TRUE(std::any_of(snapshot->levels[0].begin(), snapshot->levels[0].end(), [](auto r) {
        return r.fromMs <= Epoch && r.toMs >= Epoch + Day;
    }));
    for (size_t n = 1; n < snapshot->levels[0].size(); ++n)
        EXPECT_LT(snapshot->levels[0][n-1].toMs, snapshot->levels[0][n].fromMs);
    const auto victim = source.archive("BTC-USD").catalog->files().front().path;
    fs::last_write_time(victim, fs::last_write_time(victim) + std::chrono::seconds(2));
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto updated = store.snapshot(Id); ASSERT_TRUE(updated); EXPECT_NE(updated->epoch, snapshot->epoch);
}
TEST_F(ChunkStoreTest, FailedAndSkippedDayRetainsPreviousIntegrityUntilItIsChecked) {
    fixture(2); fixture(1, "ETH-USD"); FlowStore source(sourceOptions()); auto o = options();
    bool fail = false; size_t loads = 0;
    auto tick = std::chrono::steady_clock::time_point{}; o.schedulerNow = [&] { return tick; };
    o.beforeDayLoadForTest = [&](int64_t day) {
        if (day == Epoch && fail) { ++loads; throw std::runtime_error("injected day load failure"); }
    };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    const auto path = raw / "BTC-USD" / "2027" / "01" / "01" / "05.rawl2";
    fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));
    fail = true; EXPECT_GT(store.runPass().failed, 0u); EXPECT_GT(loads, 0u);
    const auto failedLoads = loads;
    store.runPass(); EXPECT_EQ(loads, failedLoads); // backoff skipped the day
    tick += std::chrono::seconds(61);
    EXPECT_GT(store.runPass().failed, 0u); EXPECT_GT(loads, failedLoads); // integrity still forces retry
    fail = false; tick += std::chrono::seconds(121);
    ASSERT_EQ(store.runPass().failed, 0u); EXPECT_TRUE(store.read(Id, Minute, Epoch));
}

TEST_F(ChunkStoreTest, RewriteObservedMidPassIsRechecked) {
    fixture(3); FlowStore source(sourceOptions()); auto o = options();
    bool armed = false, touched = false;
    const auto victim = raw / "BTC-USD" / "2027" / "01" / "03" / "05.rawl2";
    o.afterRecordForTest = [&](std::stop_token) {
        if (!armed || touched) return;
        touched = true;
        fs::last_write_time(victim, fs::last_write_time(victim) + std::chrono::seconds(2));
    };
    FlowChunkStore store(source, o); ASSERT_EQ(store.runPass().failed, 0u);
    ASSERT_TRUE(fs::exists(victim)); const auto before = store.epoch(Id);
    fs::remove(store.filePath(Id, Epoch)); // rebuild an older day after the newest was processed
    armed = true;
    ASSERT_EQ(store.runPass().failed, 0u); ASSERT_TRUE(touched);
    ASSERT_EQ(store.runPass().failed, 0u);
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_NE(store.epoch(Id), before);
}

}

namespace {
TEST_F(ChunkStoreTest, WireCacheLargeCapacitySlackStaysWithinBudget) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    protocol::chunks::Key first{Id, "flow.rows", Minute, 1, Epoch};
    recording::FlowChunkService tight(store), wide(store);
    tight.beforeCacheForTest = [](auto& data) { std::vector<uint8_t>(data).swap(data); };
    wide.beforeCacheForTest = [](auto& data) { data.reserve(data.size() * 2); };
    const auto tightRows = tight.serve(first).bytes, wideRows = wide.serve(first).bytes;
    first.channel = "flow.summary"; first.priceStep = 0;
    const auto tightSummary = tight.serve(first).bytes, wideSummary = wide.serve(first).bytes;
    const auto slack = wideRows->capacity() + wideSummary->capacity() - tightRows->capacity() - tightSummary->capacity();
    EXPECT_EQ(wide.stats().bytes, tight.stats().bytes + slack);
    constexpr size_t limit = 4096;
    recording::FlowChunkService service(store, limit), oracle(store);
    service.beforeCacheForTest = [](auto& bytes) { bytes.reserve(1024 * 1024); };
    for (int h = 0; h < 24; ++h) {
        protocol::chunks::Key key{Id, "flow.rows", Minute, 1, Epoch + h * Hour};
        auto rows = service.serve(key).bytes; ASSERT_TRUE(rows);
        EXPECT_EQ(*rows, *oracle.serve(key).bytes);
        key.channel = "flow.summary"; key.priceStep = 0;
        auto summary = service.serve(key).bytes; ASSERT_TRUE(summary);
        EXPECT_EQ(*summary, *oracle.serve(key).bytes);
        EXPECT_LE(rows->capacity() + summary->capacity(), service.stats().bytes);
        EXPECT_LE(service.stats().bytes, limit);
    }
}
TEST_F(ChunkStoreTest, WireCacheAndBorrowersRefundExactlyOnce) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    protocol::chunks::Key rowsKey{Id, "flow.rows", Minute, 1, Epoch};
    auto summaryKey = rowsKey; summaryKey.channel = "flow.summary"; summaryKey.priceStep = 0;
    recording::FlowChunkService probe(store); probe.serve(rowsKey);
    const auto charge = probe.stats().bytes; ASSERT_GT(charge, 0u);
    auto service = std::make_unique<recording::FlowChunkService>(store, charge, &metrics);
    auto rows = service->serve(rowsKey).bytes, summary = service->serve(summaryKey).bytes;
    auto second = service->serve(rowsKey).bytes; ASSERT_EQ(rows, second);
    EXPECT_EQ(service->stats().bytes, charge);
    auto next = rowsKey; next.startMs += Hour; service->serve(next);
    EXPECT_EQ(service->stats().evictions, 0u);
    EXPECT_EQ(service->serve(rowsKey).bytes, rows);
    EXPECT_EQ(service->serve(summaryKey).bytes, summary);
    EXPECT_EQ(service->stats().bytes, charge);
    EXPECT_NE(metrics.render().find("sentinel_flow_chunk_cache_bytes " + std::to_string(charge) + "\n"), std::string::npos);
    rows.reset(); EXPECT_EQ(service->stats().bytes, charge);
    service.reset(); // outstanding sends outlive the cache safely
    auto& gauge = metrics.gauge("sentinel_flow_chunk_cache_bytes", "");
    EXPECT_EQ(gauge.value(), double(charge));
    summary.reset(); EXPECT_GT(gauge.value(), 0); EXPECT_LT(gauge.value(), double(charge));
    EXPECT_GT(protocol::chunks::decode(*second).contentHash, 0u);
    std::thread release([held = std::move(second)]() mutable { held.reset(); }); release.join();
    EXPECT_EQ(gauge.value(), 0);
}
} // namespace

namespace {
TEST_F(ChunkStoreTest, WireCacheBorrowerPressurePreservesRemainingEntries) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto varySize = [](protocol::chunks::Frame& frame) {
        if (frame.key.channel != "flow.rows" || frame.key.startMs == Epoch + Hour) return;
        // Opaque transport payload isolates large and small cache entries.
        frame.payload.resize(4096);
        uint32_t value = 17;
        for (auto& byte : frame.payload) { value ^= value << 13; value ^= value >> 17; value ^= value << 5; byte = uint8_t(value); }
    };
    protocol::chunks::Key first{Id, "flow.rows", Minute, 1, Epoch};
    auto small = first; small.startMs += Hour;
    auto next = first; next.startMs += 2 * Hour;
    recording::FlowChunkService probe(store); probe.beforeEncodeForTest = varySize;
    probe.serve(first); probe.serve(small);
    const auto limit = probe.stats().bytes;
    recording::FlowChunkService service(store, limit); service.beforeEncodeForTest = varySize;
    auto borrowed = service.serve(first).bytes; ASSERT_TRUE(borrowed);
    service.serve(small);
    for (int attempt = 0; attempt < 2; ++attempt) {
        service.serve(next);
        const auto misses = service.stats().misses;
        service.serve(small);
        auto summary = small; summary.channel = "flow.summary"; summary.priceStep = 0;
        service.serve(summary);
        EXPECT_EQ(service.stats().misses, misses); // both retained entries must still hit
        EXPECT_EQ(service.serve(first).bytes, borrowed);
        EXPECT_LE(service.stats().bytes, limit);
    }
}
TEST_F(ChunkStoreTest, WireCacheEvictionSkipsBorrowedLruTail) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const protocol::chunks::Key first{Id, "flow.rows", Minute, 1, Epoch};
    const auto key = [&](int h) { auto k = first; k.startMs += h * Hour; return k; };
    const auto configure = [](recording::FlowChunkService& service) {
        service.beforeEncodeForTest = [](auto& frame) {
            if (frame.key.channel == "flow.rows") { frame.payload.assign(256, 7); return; }
            frame.payload.resize(8192);
            uint32_t value = 17;
            for (auto& byte : frame.payload) {
                value ^= value << 13; value ^= value >> 17; value ^= value << 5;
                byte = uint8_t(value);
            }
        };
    };
    recording::FlowChunkService probe(store, 4096); configure(probe);
    probe.serve(key(0));
    const auto limit = 3 * probe.stats().bytes;
    recording::FlowChunkService service(store, limit); configure(service);
    auto borrowed = service.serve(key(0)).bytes; ASSERT_TRUE(borrowed);
    service.serve(key(1)); service.serve(key(2));
    ASSERT_EQ(service.stats().bytes, limit);

    service.serve(key(3));
    EXPECT_EQ(service.stats().bytes, limit);
    EXPECT_EQ(service.stats().evictions, 1u);
    auto misses = service.stats().misses;
    EXPECT_EQ(service.serve(key(0)).bytes, borrowed);
    service.serve(key(2)); service.serve(key(3));
    EXPECT_EQ(service.stats().misses, misses);
    service.serve(key(1));
    EXPECT_GT(service.stats().misses, misses);
}
TEST_F(ChunkStoreTest, WireCacheRejectedEntriesAreNotCompacted) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const protocol::chunks::Key key{Id, "flow.rows", Minute, 1, Epoch};
    for (size_t limit : {0u, 1u}) {
        recording::FlowChunkService service(store, limit);
        const uint8_t* before = nullptr;
        service.beforeCacheForTest = [&](auto& bytes) {
            bytes.reserve(1 << 20);
            if (protocol::chunks::decode(bytes).key.channel == "flow.rows") before = bytes.data();
        };
        const auto reply = service.serve(key); ASSERT_TRUE(reply.bytes);
        EXPECT_EQ(reply.bytes->data(), before); EXPECT_EQ(reply.bytes->capacity(), 1u << 20);
        EXPECT_EQ(service.stats().bytes, 0u);
    }
}
TEST_F(ChunkStoreTest, WireCacheGaugeIsSharedAcrossServices) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    std::unique_ptr<recording::FlowChunkService> first, second;
    ASSERT_NO_THROW(first = std::make_unique<recording::FlowChunkService>(store, 1 << 20, &metrics));
    ASSERT_NO_THROW(second = std::make_unique<recording::FlowChunkService>(store, 1 << 20, &metrics));
    auto& gauge = metrics.gauge("sentinel_flow_chunk_cache_bytes", "");
    const protocol::chunks::Key key{Id, "flow.rows", Minute, 1, Epoch};
    auto borrowed = first->serve(key).bytes; ASSERT_TRUE(borrowed);
    second->serve(key);
    EXPECT_EQ(gauge.value(), double(first->stats().bytes + second->stats().bytes));
    first->serve(key); EXPECT_EQ(gauge.value(), double(first->stats().bytes + second->stats().bytes));
    const auto secondCharge = second->stats().bytes;
    first.reset(); EXPECT_GT(gauge.value(), double(secondCharge));
    borrowed.reset(); EXPECT_EQ(gauge.value(), double(secondCharge));
    second.reset(); EXPECT_EQ(gauge.value(), 0.0);
}

TEST_F(ChunkStoreTest, NegativeProofRequiresSuccessfulNonemptyInventoryPerProduct) {
    bool fail = false;
    auto o = sourceOptions(); o.afterInventoryFileForTest = [&](std::stop_token) {
        if (fail) throw std::runtime_error("injected inventory failure");
    };
    FlowStore source(o); FlowChunkStore store(source, options());
    recording::FlowChunkService service(store, 4096);
    auto initial = service.availability(Id); ASSERT_TRUE(initial);
    EXPECT_FALSE(initial->source.unrecordedBeforeMs);
    source.archive("BTC-USD");
    EXPECT_FALSE(service.availability(Id)->source.unrecordedBeforeMs); // successful, empty
    { Journal btc(raw); btc.snapshot(3*Hour); btc.close(); }
    { Journal eth(raw, "ETH-USD"); eth.snapshot(2*Day+3*Hour); eth.close(); }
    source.archive("BTC-USD"); source.archive("ETH-USD");
    EXPECT_EQ(service.availability(Id)->source.unrecordedBeforeMs, Epoch);
    EXPECT_EQ(service.availability("coinbase:ETH-USD")->source.unrecordedBeforeMs, Epoch+2*Day);
    fail = true; EXPECT_THROW(source.archive("BTC-USD"), std::runtime_error);
    EXPECT_FALSE(service.availability(Id)->source.unrecordedBeforeMs);
    EXPECT_EQ(service.availability("coinbase:ETH-USD")->source.unrecordedBeforeMs, Epoch+2*Day);
    fail = false; source.archive("BTC-USD");
    EXPECT_EQ(service.availability(Id)->source.unrecordedBeforeMs, Epoch);
}
TEST_F(ChunkStoreTest, EarlierArchiveRepairRetractsCachedProofBeforeAnyChunkRebuild) {
    { Journal j(raw); j.snapshot(2*Day+3*Hour); j.close(); }
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options()); store.initialize();
    recording::FlowChunkService service(store, 4096);
    const auto old = service.availability(Id); ASSERT_TRUE(old);
    EXPECT_EQ(old->source.unrecordedBeforeMs, Epoch+2*Day);
    { Journal earlier(raw); earlier.snapshot(3*Hour); earlier.close(); }
    source.archive("BTC-USD"); // shared FLD1 refresh, no chunk-store pass or index notification
    const auto repaired = service.availability(Id); ASSERT_TRUE(repaired);
    EXPECT_EQ(repaired->serial, old->serial);
    EXPECT_NE(repaired->fingerprint(), old->fingerprint());
    EXPECT_EQ(repaired->source.unrecordedBeforeMs, Epoch);
    EXPECT_TRUE(repaired->levels[0].empty());
}
TEST_F(ChunkStoreTest, NegativeProofRechecksSourceGenerationAfterAvailabilityScan) {
    { Journal j(raw); j.snapshot(2*Day+3*Hour); j.close(); }
    FlowStore source(sourceOptions()); auto o = options(); bool repair = false;
    o.afterAvailabilityReadForTest = [&] {
        if (!repair) return;
        repair = false;
        Journal earlier(raw); earlier.snapshot(3*Hour); earlier.close(); source.archive("BTC-USD");
    };
    FlowChunkStore store(source, o); store.initialize();
    ASSERT_EQ(store.snapshot(Id)->source.unrecordedBeforeMs, Epoch+2*Day);
    repair = true; EXPECT_FALSE(store.snapshot(Id));
    EXPECT_EQ(store.snapshot(Id)->source.unrecordedBeforeMs, Epoch);
}
TEST_F(ChunkStoreTest, NegativeProofProtectsMidnightLateTradesAndReceiveClockRollback) {
    Journal j(raw); j.trades(500, {trade(-100, "late", 100000)}); j.heartbeat(Hour+15000); j.close();
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(store.snapshot(Id)->source.unrecordedBeforeMs, Epoch-Day);
    const auto payload = store.read(Id, Minute, Epoch-Hour); ASSERT_TRUE(payload);
    const auto decoded = c::decode(payload->bytes, Minute, Epoch-Hour, 60, false, uint64_t(1)<<payload->stepExponent);
    ASSERT_EQ(decoded.bars, 1u); EXPECT_EQ(decoded.slot[0], 59);
    // The archive is ordered by capture position, not the minimum receive clock.
    Journal rollback(raw); rollback.snapshot(2*Day+3*Hour); rollback.snapshot(-2*Day+3*Hour); rollback.close();
    source.archive("BTC-USD");
    EXPECT_EQ(store.snapshot(Id)->source.unrecordedBeforeMs, Epoch-2*Day);
}
TEST_F(ChunkStoreTest, SourceChangeWithSameBoundaryStillInvalidatesAvailabilityFingerprint) {
    { Journal j(raw); j.snapshot(3*Hour); j.close(); }
    FlowStore source(sourceOptions()); FlowChunkStore store(source, options()); store.initialize();
    const auto old = store.snapshot(Id); ASSERT_TRUE(old);
    { Journal j(raw); j.snapshot(4*Hour); j.close(); }
    source.archive("BTC-USD");
    const auto fresh = store.snapshot(Id); ASSERT_TRUE(fresh);
    EXPECT_EQ(fresh->source.unrecordedBeforeMs, old->source.unrecordedBeforeMs);
    EXPECT_NE(fresh->fingerprint(), old->fingerprint());
}

TEST_F(ChunkStoreTest, RestartProofDistinguishesContinuousCaptureFromCaptureOutage) {
    for (const bool outage : {false, true}) {
        SCOPED_TRACE(outage);
        // Each case has independent synthetic archives and rebuildable stores.
        const auto caseRoot = base / (outage ? "outage" : "continuous");
        fs::create_directories(caseRoot / "raw"); fs::create_directories(caseRoot / "hmc");
        auto src = sourceOptions(); src.journalRoot = caseRoot / "raw"; src.hmc2Root = caseRoot / "hmc";
        src.root = caseRoot / "fld"; src.symbols = {"BTC-USD"};
        auto opt = options(); opt.root = caseRoot / "flc";
        auto capture = std::make_unique<Journal>(src.journalRoot);
        capture->snapshot(3*Hour-Minute);
        capture->trades(3*Hour-Minute+100, {trade(3*Hour-Minute+100, "0", 100000)});
        capture->trades(3*Hour+1000, {trade(3*Hour+100, "1", 100000)});
        capture->heartbeat(3*Hour+10*Minute); capture->writer.flush();
        std::optional<int64_t> originalBoundary;
        { FlowStore originalSource(src); FlowChunkStore original(originalSource, opt);
          ASSERT_EQ(original.runPass().failed, 0u);
          originalBoundary = original.snapshot(Id)->source.unrecordedBeforeMs; }
        ASSERT_EQ(originalBoundary, Epoch);
        if (outage) { capture->close(); capture = std::make_unique<Journal>(src.journalRoot); capture->snapshot(3*Hour+30*Minute); }
        // Both edges must be bounded. Only the outage fixture loses a trade.
        capture->trades(3*Hour+59*Minute+1000, {trade(3*Hour+59*Minute+100, outage ? "3" : "2", 100001)});
        capture->trades(4*Hour+1000, {trade(4*Hour+100, outage ? "4" : "3", 100001)});
        capture->heartbeat(5*Hour+15000); capture->close();
        FlowStore recoveredSource(src); FlowChunkStore recovered(recoveredSource, opt); recovered.initialize();
        recording::FlowChunkService service(recovered, 4096);
        sentinel::flow::FlowChunkCache cache; sentinel::flow::FlowChunkView view;
        sentinel::flow::FlowChunkWant want{Id, "flow.rows", Hour, Epoch+3*Hour, Epoch+4*Hour};
        auto availability = protocol::chunks::parseAvailability(protocol::flowchunks::availability(Id, *service.availability(Id)));
        EXPECT_EQ(view.compose(cache, want, availability).buckets.at(want.fromMs).status, c::Status::Building);
        ASSERT_EQ(recovered.runPass().failed, 0u);
        const auto snapshot = service.availability(Id); ASSERT_TRUE(snapshot);
        EXPECT_EQ(snapshot->source.unrecordedBeforeMs, originalBoundary);
        availability = protocol::chunks::parseAvailability(protocol::flowchunks::availability(Id, *snapshot));
        protocol::chunks::Key key{Id, "flow.rows", Minute, 1, want.fromMs};
        const auto reply = service.serve(key); ASSERT_TRUE(reply.bytes);
        const auto frame = protocol::chunks::decode(*reply.bytes); ASSERT_EQ(frame.kind, protocol::chunks::Kind::Chunk);
        cache.put(key, std::make_shared<const c::FlowChunk>(c::decode(frame.payload, frame.key, 60, frame.epoch)), frame.epoch, frame.contentHash);
        const auto result = view.compose(cache, want, availability).buckets.at(want.fromMs);
        EXPECT_EQ(result.status, outage ? c::Status::Partial : c::Status::Complete);
        EXPECT_TRUE(result.sealed); ASSERT_TRUE(result.value); EXPECT_EQ(result.value->bar.count, 2u);
        want.fromMs = Epoch-Hour; want.toMs = Epoch;
        EXPECT_EQ(view.compose(cache, want, availability).buckets.at(want.fromMs).status, c::Status::Unrecorded);
    }
}

TEST_F(ChunkStoreTest, RewrittenSourceHeaderRetractsNegativeProof) {
    { Journal j(raw); j.snapshot(3*Hour); j.close(); }
    FlowStore source(sourceOptions()); const auto old = source.archive("BTC-USD");
    ASSERT_EQ(source.archiveProof("BTC-USD").unrecordedBeforeMs, Epoch);
    const auto repairRoot = base / "repair"; fs::create_directory(repairRoot);
    { Journal j(repairRoot); j.snapshot(Hour); j.close(); }
    sentinel::roller::JournalReader repair(repairRoot, "BTC-USD");
    const auto target = old.catalog->files().front().path;
    const auto modified = fs::last_write_time(target);
    fs::copy_file(repair.files().front().path, target, fs::copy_options::overwrite_existing);
    fs::last_write_time(target, modified + std::chrono::seconds(2));
    source.archive("BTC-USD");
    EXPECT_EQ(source.archiveProof("BTC-USD").unrecordedBeforeMs, Epoch-Day);
}
} // namespace

namespace {
TEST_F(ChunkStoreTest, WireCacheBorrowedAllocationsRejectWithoutCompacting) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const protocol::chunks::Key key{Id, "flow.rows", Minute, 1, Epoch};
    auto summaryKey = key; summaryKey.channel = "flow.summary"; summaryKey.priceStep = 0;
    recording::FlowChunkService probe(store); probe.serve(key);
    const auto limit = probe.stats().bytes;
    for (bool detached : {false, true}) {
        recording::FlowChunkService service(store, limit);
        const auto rows = service.serve(key).bytes, summary = service.serve(summaryKey).bytes;
        if (detached) {
            { std::ofstream corrupt(store.filePath(Id, Epoch), std::ios::trunc); corrupt << "damaged"; }
            EXPECT_EQ(protocol::chunks::decode(*service.serve(key).bytes).error, protocol::chunks::Error::Unavailable);
            ASSERT_EQ(store.runPass().failed, 0u); // old senders remain charged after invalidation
        }
        const uint8_t* before = nullptr;
        service.beforeCacheForTest = [&](auto& bytes) {
            bytes.reserve(1 << 20);
            if (protocol::chunks::decode(bytes).key.channel == "flow.rows") before = bytes.data();
        };
        auto next = key; next.startMs += Hour;
        auto reply = service.serve(next); ASSERT_TRUE(reply.bytes);
        EXPECT_EQ(reply.bytes->data(), before); EXPECT_EQ(reply.bytes->capacity(), 1u << 20);
        EXPECT_EQ(service.stats().evictions, 0u); EXPECT_EQ(service.stats().bytes, limit);
        if (!detached) {
            EXPECT_EQ(service.serve(key).bytes, rows); EXPECT_EQ(service.serve(summaryKey).bytes, summary);
        }
    }
}
TEST_F(ChunkStoreTest, WireCacheCompactionAllowsHitsAndPreservesConcurrentPublication) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    recording::FlowChunkService service(store);
    const protocol::chunks::Key first{Id, "flow.rows", Minute, 1, Epoch};
    auto slow = first; slow.startMs += Hour;
    auto other = first; other.startMs += 2 * Hour;
    const auto held = service.serve(first).bytes;
    service.beforeCacheForTest = [&](auto& bytes) {
        if (protocol::chunks::decode(bytes).key.startMs == slow.startMs) bytes.reserve(1 << 20);
    };
    bool once = false;
    std::future<void> concurrent;
    service.beforeCompactForTest = [&] {
        if (std::exchange(once, true)) return;
        concurrent = std::async(std::launch::async, [&] {
            EXPECT_EQ(service.serve(first).bytes, held);
            EXPECT_TRUE(service.serve(other).bytes);
        });
        EXPECT_EQ(concurrent.wait_for(std::chrono::seconds(5)), std::future_status::ready)
            << "cache mutex or store fence held during compaction";
    };
    ASSERT_TRUE(service.serve(slow).bytes); concurrent.get();
    auto summary = slow; summary.channel = "flow.summary"; summary.priceStep = 0;
    const auto misses = service.stats().misses;
    service.serve(summary); // its stale preparation must have bypassed publication
    EXPECT_EQ(service.stats().misses, misses + 1);
}
TEST_F(ChunkStoreTest, WireCacheInvalidationDuringCompactionRetriesCurrentStamp) {
    fixture(); FlowStore source(sourceOptions()); FlowChunkStore store(source, options());
    ASSERT_EQ(store.runPass().failed, 0u);
    recording::FlowChunkService service(store);
    const protocol::chunks::Key key{Id, "flow.rows", Minute, 1, Epoch};
    const auto oldEpoch = store.epoch(Id);
    service.beforeCacheForTest = [](auto& bytes) { bytes.reserve(1 << 20); };
    bool once = false;
    std::future<void> concurrent;
    service.beforeCompactForTest = [&] {
        if (std::exchange(once, true)) return;
        concurrent = std::async(std::launch::async, [&] {
            const auto victim = raw / "BTC-USD" / "2027" / "01" / "01" / "05.rawl2";
            fs::last_write_time(victim, fs::last_write_time(victim) + std::chrono::seconds(2));
            EXPECT_EQ(store.runPass().failed, 0u);
        });
        EXPECT_EQ(concurrent.wait_for(std::chrono::seconds(5)), std::future_status::ready)
            << "store invalidation blocked by compaction";
    };
    const auto reply = service.serve(key); concurrent.get(); ASSERT_TRUE(reply.bytes);
    EXPECT_NE(store.epoch(Id), oldEpoch);
    EXPECT_EQ(protocol::chunks::decode(*reply.bytes).epoch, store.epoch(Id));
    EXPECT_TRUE(service.admit(key, reply, [] {}));
}
} // namespace
