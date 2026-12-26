// The heatmap's now column without a GPU: what the feed proves about the replica book, and
// how one book is binned (NowBookFeed, NowColumn).
#include "chart/feeds/NowBookFeed.hpp"
#include "heatmap/HeatmapTiles.hpp"
#include "marketdata/model/TradeData.h"
#include "render/heatmap/MarketTime.hpp"
#include <gtest/gtest.h>

namespace {
using namespace heatmap;
using Updates = std::vector<BookLevelUpdate>;
constexpr double kTick = 0.1;

struct Fixture : testing::Test {
    LiveOrderBook book{"BTC-USD"};
    chart::NowBookFeed feed;
    void apply(const Updates& updates) {
        book.applyUpdates(updates, std::chrono::system_clock::now(), nullptr);
        feed.publish(book);
    }
    void snapshot(const Updates& levels) {
        book.initialize(900, 1100, kTick);
        apply(levels);
    }
    // The $5 bin holding `price`.
    uint32_t cell(double price) {
        std::vector<std::array<double, 2>> sums;
        std::vector<uint32_t> cells;
        gpu::binNowColumn(*feed.take(), 5, int64_t(std::floor(price / 5)), 1, {}, sums, cells);
        return cells.at(0);
    }
    bool unknown(double price) { return tiles::cellState(cell(price)) == tiles::kCellNoData; }
    double size(double price) { return recording::decodeSize(uint16_t(cell(price) & 0x7fffu)); }
    bool ask(double price) { return cell(price) & 0x8000u; }
};
using NowColumn = Fixture;

TEST_F(NowColumn, KnownEmptyIsNotUnknown) {
    EXPECT_TRUE(unknown(1000)) << "nothing published yet";
    snapshot({{true, 950, 1}, {true, 999, 2}, {false, 1001, 3}, {false, 1049.9, 1}});
    EXPECT_FALSE(unknown(970));
    EXPECT_EQ(cell(970), tiles::cellWord(tiles::kCellValid)) << "between received levels: known empty";
    EXPECT_FALSE(unknown(950));
    EXPECT_FALSE(unknown(1045)) << "[1045, 1050) is wholly inside the received levels";
    EXPECT_TRUE(unknown(949)) << "the replica's own band is wider than what was received";
    EXPECT_TRUE(unknown(1050));
}
TEST_F(NowColumn, APartlyKnownBinIsUnknown) {
    snapshot({{true, 952, 1}, {false, 1048, 1}});
    EXPECT_TRUE(unknown(950));
    EXPECT_FALSE(unknown(955));
    EXPECT_FALSE(unknown(1040));
    EXPECT_TRUE(unknown(1045));
}
TEST_F(NowColumn, SumsExactSizesAndDrawsTheLargerSideTiesToBid) {
    snapshot({{true, 950, 1}, {true, 980, 1.5}, {true, 984.9, 2}, {true, 1000, 2}, {false, 1001, 2}, {false, 1021, 4}, {true, 1020, 3}, {false, 1050, 1}});
    EXPECT_NEAR(size(980), 3.5, 0.01);
    EXPECT_FALSE(ask(980));
    EXPECT_FALSE(ask(1000)) << "a tie";
    EXPECT_NEAR(size(1020), 4, 0.01);
    EXPECT_TRUE(ask(1020));
}
TEST_F(NowColumn, APullIsKnownEmptyEvenAtTheEdge) {
    snapshot({{true, 950, 1}, {false, 1020, 9}, {false, 1049.9, 5}});
    EXPECT_GT(size(1020), 8);
    apply({{false, 1020, 0}, {false, 1049.9, 0}});
    EXPECT_EQ(cell(1020), tiles::cellWord(tiles::kCellValid));
    EXPECT_EQ(cell(1045), tiles::cellWord(tiles::kCellValid)) << "the pulled outermost level stays proven";
}
TEST_F(NowColumn, ABurstIsOneCopyOfTheLastBook) {
    snapshot({{true, 950, 1}, {false, 1050, 1}});
    const auto before = feed.take();
    for (int i = 1; i <= 100; ++i) apply({{false, 1020, double(i)}});
    EXPECT_NEAR(size(1020), 100, 0.1);
    EXPECT_EQ(feed.take()->serial, before->serial + 1);
    EXPECT_FALSE(feed.publish(book)) << "nothing changed: no frame";
}
TEST_F(NowColumn, WithdrawalAndResnapshotStartOver) {
    snapshot({{true, 950, 1}, {false, 1050, 1}});
    book.clear();
    feed.publish(book);
    EXPECT_FALSE(feed.take()->available());
    EXPECT_TRUE(unknown(1000));
    snapshot({{true, 990, 1}, {false, 1010, 1}});
    EXPECT_FALSE(unknown(1000));
    EXPECT_TRUE(unknown(960)) << "the old snapshot's extent proves nothing about this one";
    feed.reset();
    EXPECT_FALSE(feed.take()->available());
}
TEST_F(NowColumn, ALevelSeenOnlyBetweenTwoFramesStillProvesItsPrices) {
    // [1010, 1015) is partly known through 1012; 1014.9 arrives and is pulled before a frame.
    const Updates levels{{true, 950, 1}, {false, 1005, 1}, {false, 1012, 8}};
    snapshot(levels);
    EXPECT_TRUE(unknown(1010));
    apply({{false, 1014.9, 5}});
    apply({{false, 1014.9, 0}});
    EXPECT_FALSE(unknown(1010));
    EXPECT_NEAR(size(1010), 8, 0.01);
    snapshot(levels);
    EXPECT_TRUE(unknown(1010)) << "a new snapshot starts over";
}
TEST_F(NowColumn, QueriedLevelsAreTheDrawnCellsWithExactSizes) {
    snapshot({{true, 952, 1}, {true, 980, 1.5}, {true, 984.9, 2}, {true, 1000, 2}, {false, 1001, 2},
              {false, 1021, 4}, {true, 1020, 3}, {false, 1048, 7}});
    apply({{false, 1030, 9}});
    apply({{false, 1030, 0}});
    for (const double tick : {0.1, 0.5, 5., 10.}) {
        const auto first = int64_t(900 / tick);
        const auto rows = uint32_t(200 / tick);
        std::vector<std::array<double, 2>> sums;
        std::vector<uint32_t> cells;
        gpu::binNowColumn(*feed.take(), tick, first, rows, {}, sums, cells);
        const auto levels = gpu::nowLevels(*feed.take(), tick, first, first + rows);
        size_t next = 0;
        for (uint32_t row = 0; row < rows; ++row) {
            const auto word = cells[rows - 1 - row];
            if (!(word & 0x7fffu)) continue;
            ASSERT_LT(next, levels.size());
            const auto& l = levels[next++];
            EXPECT_EQ(l.bin, first + row);
            EXPECT_EQ(word, tiles::cellWord(tiles::kCellValid, recording::encodeSize(l.size), l.ask));
        }
        EXPECT_EQ(next, levels.size());
        EXPECT_GT(next, 0u);
    }
    const auto at980 = gpu::nowLevels(*feed.take(), 5, 196, 197);
    ASSERT_EQ(at980.size(), 1u);
    EXPECT_DOUBLE_EQ(at980[0].size, 3.5);
}
TEST_F(NowColumn, ATickThatIsNoMultipleIsUnknown) {
    snapshot({{true, 950, 1}, {false, 1050, 1}});
    EXPECT_EQ(gpu::nowBins(*feed.take(), 0.25).end, 0);
    EXPECT_EQ(gpu::nowBins(*feed.take(), 0.05).end, 0);
    EXPECT_EQ(gpu::nowBins(*feed.take(), 0.5).group, 5);
}

// ---- which bucket the book belongs to
struct Market : testing::Test {
    static constexpr int64_t minute = 60'000, M = 1'000'000 * minute; // the average is forming M
    int64_t local = M + 30'000;
    gpu::MarketTime time;
    void SetUp() override { time.clock = [this] { return local; }; }
    gpu::NowPlacement place() const { return time.moment().place(M, minute); }
};
TEST_F(Market, NothingSeenIsNotConfirmed) {
    EXPECT_FALSE(place().confirmed);
    time.observe(M + 29'000);
    EXPECT_TRUE(place().confirmed);
    EXPECT_EQ(place().bookMs, M);
    EXPECT_EQ(place().pendingEndMs, 0);
}
TEST_F(Market, TheBoundaryWithdrawsUntilAnEventConfirmsTheNextBucket) {
    local = M + 59'000;
    time.observe(M + 59'000);
    local = M + 59'999;
    EXPECT_EQ(place().bookMs, M);
    local = M + 60'000;
    EXPECT_FALSE(place().confirmed);
    EXPECT_EQ(place().pendingEndMs, M + minute) << "M is over and its average is not finished";
    time.observe(M + 60'000);
    EXPECT_EQ(place().bookMs, M + minute);
    EXPECT_EQ(place().pendingEndMs, M + minute);
}
TEST_F(Market, ASlowLocalClockIsMovedForwardByWhatItSees) {
    local = M + 55'000;
    time.observe(M + 58'000); // 3 s behind
    local = M + 57'500;
    EXPECT_FALSE(place().confirmed) << "really M + 60.5 s";
    time.observe(M + 60'400);
    EXPECT_EQ(place().bookMs, M + minute);
}
TEST_F(Market, AFastLocalClockWithdrawsEarlyAndNeverPlacesAhead) {
    time.observe(M + 57'000);
    local = M + 60'000; // really M + 57 s
    EXPECT_FALSE(place().confirmed);
    EXPECT_EQ(place().bookMs, 0);
}
TEST_F(Market, AnUnbelievableTimeIsIgnored) {
    time.observe(M + 29'000);
    time.observe(M + minute * 60);
    EXPECT_EQ(place().bookMs, M);
}
TEST_F(Market, ALateAverageLeavesItsBucketsPending) {
    local = M + 3 * minute + 100;
    time.observe(local);
    EXPECT_EQ(place().bookMs, M + 3 * minute);
    EXPECT_EQ(place().pendingEndMs, M + 3 * minute);
}
// Below one minute: the bucket open on the corrected clock, for as long as a 1m chart would keep the book.
TEST(OpenBucket, FollowsTheClockWhileAnEventIsAtMostAMinuteOld) {
    constexpr int64_t t = 60'000'000'000;
    EXPECT_FALSE((gpu::MarketMoment{t, 0}.placeOpen(100).confirmed)) << "nothing dated yet";
    const auto p = gpu::MarketMoment{t + 12'345, t + 12'050}.placeOpen(100);
    EXPECT_TRUE(p.confirmed);
    EXPECT_EQ(p.bookMs, t + 12'300) << "the open bucket, not the last trade's";
    EXPECT_EQ(p.pendingEndMs, 0);
    EXPECT_EQ((gpu::MarketMoment{t + 12'345, t + 12'050}.placeOpen(1'000).bookMs), t + 12'000);
    EXPECT_TRUE((gpu::MarketMoment{t + 59'999, t}.placeOpen(1'000).confirmed));
    EXPECT_FALSE((gpu::MarketMoment{t + 60'000, t}.placeOpen(1'000).confirmed));
    EXPECT_TRUE(gpu::bookOnly(100) && gpu::bookOnly(1'000));
    EXPECT_FALSE(gpu::bookOnly(60'000) || gpu::bookOnly(0));
}
} // namespace
