#include "models/DomModel.hpp"
#include "config/TooltipHelp.hpp"
#include "models/DomGrouping.hpp"
#include "mainwindow/AgentApiSnapshots.hpp"
#include "themes/DarkTheme.hpp"
#include "themes/ThemePalette.hpp"
#include "widgets/OrderBookDock.hpp"
#include "widgets/LeanGaugeWidget.hpp"
#include "render/heatmap/HeatmapPalette.hpp"
#include "datasources/IGridDataSource.hpp"
#include "datasources/RemoteGridDataSource.hpp"
#include <QMainWindow>
#include <QWheelEvent>
#include <QAbstractItemModelTester>
#include <QApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFontInfo>
#include <QImage>
#include <QHeaderView>
#include <QLabel>
#include <QMenu>
#include <QLayout>
#include <QPainter>
#include <QPushButton>
#include <QScrollBar>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTableView>
#include <QToolButton>
#include <QTest>
#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <new>
#include <numeric>

// Allocation counter for the pulse publish/step assertions (test binary only).
namespace {
std::atomic<bool> gCounting{false};
std::atomic<size_t> gAllocations{0};
void* counted(std::size_t n) {
    if (gCounting.load(std::memory_order_relaxed)) gAllocations.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
} // namespace
void* operator new(std::size_t n) { return counted(n); }
void* operator new[](std::size_t n) { return counted(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { if (gCounting) gAllocations++; return std::malloc(n ? n : 1); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { if (gCounting) gAllocations++; return std::malloc(n ? n : 1); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

// Qt containers (QString, QArrayData) allocate through malloc, which the operator new counter
// cannot see. On macOS libmalloc calls the exported malloc_logger hook (the one malloc stack
// logging uses) for every allocation and reallocation in the process, whichever image or zone made
// it: Qt frameworks, libc++ and this executable alike. Counted on the main thread only. It does
// not see stack memory or memory a library obtains with mmap/vm_allocate instead of malloc.
#if defined(__APPLE__)
#include <pthread.h>
using MallocLogger = void(uint32_t type, uintptr_t, uintptr_t, uintptr_t, uintptr_t result, uint32_t);
extern "C" MallocLogger* malloc_logger;
namespace {
std::atomic<size_t> gMallocs{0};
void countMallocs(uint32_t type, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t) {
    constexpr uint32_t allocate = 2; // MALLOC_LOG_TYPE_ALLOCATE, also set on realloc
    if ((type & allocate) && gCounting.load(std::memory_order_relaxed) && pthread_main_np())
        gMallocs.fetch_add(1, std::memory_order_relaxed);
}
struct MallocHook {
    MallocHook() { malloc_logger = &countMallocs; }
} gMallocHook;
} // namespace
constexpr bool kMallocCounted = true;
#else
namespace { std::atomic<size_t> gMallocs{0}; }
constexpr bool kMallocCounted = false;
#endif

namespace {
struct LearningMode {
    bool previous = TooltipHelp::instance().explanatory();
    LearningMode() { TooltipHelp::instance().setExplanatory(true); }
    ~LearningMode() { TooltipHelp::instance().setExplanatory(previous); }
};
Trade trade(double price, AggressorSide side, double size = 1) {
    return {std::chrono::system_clock::now(), "BTC-USD", "", side, price, size};
}
Trade tradeAt(qint64 timeMs, double price, AggressorSide side, double size) {
    return {std::chrono::system_clock::time_point(std::chrono::milliseconds(timeMs)), "BTC-USD", "", side, price, size};
}
void apply(LiveOrderBook& book, std::initializer_list<BookLevelUpdate> updates, qint64 receiveMs = 0) {
    const auto at = receiveMs ? std::chrono::system_clock::time_point(std::chrono::milliseconds(receiveMs)) : std::chrono::system_clock::now();
    book.applyUpdates(std::span(updates.begin(), updates.size()), at, nullptr);
}
int rowAt(DomModel& model, qint64 key) {
    for (int r = 0; r < model.rowCount(); ++r)
        if (model.index(r, DomModel::Price).data(DomModel::BucketRole).toLongLong() == key) return r;
    return -1;
}
// Full traded volume (base units) behind a Buy/Sell/Delta cell.
double vol(DomModel& model, int row, int col) { return model.index(row, col).data(DomModel::QuantityRole).toDouble(); }

TEST(DomModel, SameBucketUniqueBestAskStableEmptyRowsAndAlignment) {
    LearningMode learning;
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 4}, {false, 200, 7}, {false, 200.2, 2}});
    DomModel model;
    QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::Fatal);
    model.clear("BTC-USD");
    DomTradeWindow trades;
    model.publish(book, trades, true);
    ASSERT_EQ(model.rowCount(), DomModel::Rows);
    const int row = rowAt(model, 2000);
    ASSERT_GE(row, 0);
    EXPECT_DOUBLE_EQ(model.index(row, DomModel::Bid).data(DomModel::QuantityRole).toDouble(), 4);
    EXPECT_DOUBLE_EQ(model.index(row, DomModel::Ask).data(DomModel::QuantityRole).toDouble(), 7);
    int bestAsks = 0;
    for (int r = 0; r < model.rowCount(); ++r) {
        bestAsks += model.index(r, 0).data(DomModel::BestSideRole).toString().contains("Ask");
        if (r) EXPECT_EQ(model.index(r - 1, 0).data(DomModel::BucketRole).toLongLong() - 1,
                         model.index(r, 0).data(DomModel::BucketRole).toLongLong());
        EXPECT_TRUE(model.index(r, DomModel::Price).data(Qt::TextAlignmentRole).toInt() & Qt::AlignRight);
    }
    EXPECT_EQ(bestAsks, 1);
    EXPECT_EQ(model.index(row - 5, DomModel::Ask).data(DomModel::QuantityRole).toDouble(), 0);
    QSignalSpy reset(&model, &QAbstractItemModel::modelReset);
    apply(book, {{false, 200.2, 0}, {false, 202, 8}});
    model.publish(book, trades, false);
    EXPECT_EQ(rowAt(model, 2000), row);
    EXPECT_EQ(reset.count(), 0);
    EXPECT_TRUE(model.summary().contains("Bucketed spread <0.1 USD")) << model.summary().toStdString();
    EXPECT_EQ(model.summary(DomModel::Summary::Spread), "Spread <0.1 USD");
    EXPECT_EQ(model.summary(DomModel::Summary::Short), "Spr <0.1"); // one bucket, never "0.0"
    EXPECT_TRUE(model.aggregation().contains("0.1 USD"));
    EXPECT_TRUE(model.headerData(DomModel::Bid, Qt::Horizontal, Qt::ToolTipRole).toString().contains("BTC"));
}

TEST(DomModel, EmptyBookAndUnchangedPublicationDoNotInventRowsOrChurn) {
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    DomModel model;
    DomTradeWindow trades;
    trades.ingest(trade(200, AggressorSide::Buy));
    model.publish(book, trades, true);
    EXPECT_EQ(model.rowCount(), 0);
    EXPECT_TRUE(model.aggregation().contains("0.1"));
    EXPECT_TRUE(model.executionSummary().contains("1 trades"));
    apply(book, {{true, 200, 1}, {false, 201, 1}});
    model.publish(book, trades, true);
    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    model.publish(book, trades, true);
    EXPECT_EQ(changed.count(), 0);
    apply(book, {{true, 200, 0}, {false, 201, 0}});
    model.publish(book, trades, false);
    EXPECT_EQ(model.rowCount(), DomModel::Rows);
    EXPECT_EQ(model.index(rowAt(model, 2000), DomModel::Bid).data(DomModel::QuantityRole).toDouble(), 0);
    EXPECT_EQ(vol(model, rowAt(model, 2000), DomModel::Buys), 1);
    EXPECT_TRUE(model.summary().contains("Bid — · Ask —"));
}

TEST(DomModel, TradesAreVolumeOverTheTrailingMinuteByTradeTimeUnknownNeverSells) {
    LearningMode learning;
    const qint64 now = 1'800'000'000'000;
    DomTradeWindow trades;
    for (int i = 0; i < 3; ++i) trades.ingest(tradeAt(now - 10000, 200, AggressorSide::Buy, .5));
    trades.ingest(tradeAt(now - 59000, 200, AggressorSide::Sell, .25));
    trades.ingest(tradeAt(now - 61000, 200, AggressorSide::Sell, 100)); // outside the minute
    trades.ingest(tradeAt(now - 1000, 200, AggressorSide::Unknown, 7));
    trades.ingest(tradeAt(0, 200, AggressorSide::Buy, 9)); // no exchange time: never windowed
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 4}, {false, 200.1, 7}});
    DomModel model;
    model.clear("BTC-USD");
    model.publish(book, trades, true, now);
    const int r = rowAt(model, 2000);
    EXPECT_DOUBLE_EQ(vol(model, r, DomModel::Buys), 1.5);
    EXPECT_DOUBLE_EQ(vol(model, r, DomModel::Sells), .25);
    EXPECT_DOUBLE_EQ(vol(model, r, DomModel::Delta), 1.25);
    EXPECT_EQ(model.index(r, DomModel::Buys).data().toString(), "1.5");
    EXPECT_EQ(model.index(r, DomModel::Sells).data().toString(), "0.25"); // the default Adaptive format
    EXPECT_EQ(model.index(r, DomModel::Delta).data().toString(), "+1.25");
    const auto summary = model.executionSummary();
    EXPECT_TRUE(summary.contains("Traded volume in BTC · last 60 s by trade time · 5 trades")) << summary.toStdString();
    EXPECT_TRUE(summary.contains("unknown side: 1"));
    EXPECT_TRUE(summary.contains("1 without trade time"));
    EXPECT_FALSE(summary.contains("ring-limited"));
    for (int c = DomModel::Buys; c < DomModel::Columns; ++c) {
        EXPECT_TRUE(model.headerData(c, Qt::Horizontal, Qt::ToolTipRole).toString().contains("Traded volume"));
        EXPECT_TRUE(model.headerData(c, Qt::Horizontal, Qt::DisplayRole).toString().contains("vol"));
    }
    // The sell at now-59 s leaves the window first; the model asks to republish then.
    EXPECT_FALSE(model.needsRepublish(now + 900));
    EXPECT_TRUE(model.needsRepublish(now + 1000));
    model.publish(book, trades, true, now + 1000);
    EXPECT_DOUBLE_EQ(vol(model, r, DomModel::Sells), 0);
    EXPECT_EQ(model.index(r, DomModel::Delta).data().toString(), "+1.5");
    model.publish(book, trades, true, now + 51000);
    EXPECT_DOUBLE_EQ(vol(model, r, DomModel::Buys), 0);
    EXPECT_TRUE(model.index(r, DomModel::Delta).data().toString().isEmpty());
}

TEST(DomModel, AboutZeroDeltaIsDimNeutralNotRedOrGreen) {
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 1}, {false, 200.1, 1}});
    DomTradeWindow trades;
    trades.ingest(trade(200, AggressorSide::Buy, 0.3));
    trades.ingest(trade(200, AggressorSide::Sell, 0.1));
    trades.ingest(trade(200, AggressorSide::Sell, 0.2)); // 0.3 - 0.1 - 0.2 is float noise, not a direction
    trades.ingest(trade(200.1, AggressorSide::Buy, 0.5));
    DomModel model;
    model.clear("BTC-USD");
    model.publish(book, trades, true);
    const auto delta = [&](qint64 key) { return model.index(rowAt(model, key), DomModel::Delta); };
    ASSERT_NE(delta(2000).data(DomModel::QuantityRole).toDouble(), 0.0);
    EXPECT_EQ(delta(2000).data().toString(), "≈0");
    EXPECT_EQ(delta(2000).data(Qt::ForegroundRole).value<QColor>(), theme::text3());
    EXPECT_EQ(delta(2001).data().toString(), "+0.5");
    EXPECT_NE(delta(2001).data(Qt::ForegroundRole).value<QColor>(), theme::text3());
}

TEST(DomModel, RingEvictsOldestAndLabelsAWindowItCannotCover) {
    const qint64 now = 1'800'000'000'000;
    DomTradeWindow trades;
    for (int i = 0; i < 100; ++i) trades.ingest(tradeAt(now - 5000, 200, AggressorSide::Buy, 1000));
    for (int i = 0; i < DomTradeWindow::Capacity; ++i) trades.ingest(tradeAt(now - 4000, 200, AggressorSide::Sell, .001));
    EXPECT_EQ(trades.size(), DomTradeWindow::Capacity);
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 4}, {false, 200.1, 7}});
    DomModel model;
    model.publish(book, trades, true, now);
    const int r = rowAt(model, 2000);
    EXPECT_DOUBLE_EQ(vol(model, r, DomModel::Buys), 0);
    EXPECT_NEAR(vol(model, r, DomModel::Sells), DomTradeWindow::Capacity * .001, 1e-9);
    const auto summary = model.executionSummary();
    EXPECT_TRUE(summary.contains("ring-limited: the last 8,192 trades cover only 5.0 s")) << summary.toStdString();
    EXPECT_FALSE(summary.contains("without trade time"));
}

TEST(DomModel, FutureStampedTradesWaitForTheirTimeAndCountOnce) {
    const qint64 now = 1'800'000'000'000;
    DomTradeWindow trades;
    trades.ingest(tradeAt(now + 500, 200, AggressorSide::Buy, 1));        // within the skew tolerance
    trades.ingest(tradeAt(now + 300000, 200, AggressorSide::Sell, 4));    // five minutes ahead
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 4}, {false, 200.1, 7}});
    DomModel model;
    model.clear("BTC-USD");
    model.publish(book, trades, true, now);
    const int r = rowAt(model, 2000);
    EXPECT_DOUBLE_EQ(vol(model, r, DomModel::Buys), 1);
    EXPECT_DOUBLE_EQ(vol(model, r, DomModel::Sells), 0);
    EXPECT_TRUE(model.executionSummary().contains("1 trades"));
    EXPECT_TRUE(model.executionSummary().contains("1 stamped more than 1 s ahead"));
    EXPECT_TRUE(model.needsRepublish(now + 60500)); // the near-future buy leaves 60 s after its stamp
    model.publish(book, trades, true, now + 60500);
    EXPECT_DOUBLE_EQ(vol(model, r, DomModel::Buys), 0);
    EXPECT_FALSE(model.needsRepublish(now + 298000));
    EXPECT_TRUE(model.needsRepublish(now + 299000)); // the far one enters at its stamp minus the tolerance
    model.publish(book, trades, true, now + 299000);
    EXPECT_DOUBLE_EQ(vol(model, r, DomModel::Sells), 4);
    model.publish(book, trades, true, now + 300000 + DomTradeWindow::WindowMs); // and leaves 60 s after its stamp
    EXPECT_DOUBLE_EQ(vol(model, r, DomModel::Sells), 0);
    EXPECT_TRUE(DomTradeWindow::inWindow(now + DomTradeWindow::SkewMs, now));
    EXPECT_FALSE(DomTradeWindow::inWindow(now + DomTradeWindow::SkewMs + 1, now));
    EXPECT_FALSE(DomTradeWindow::inWindow(now - DomTradeWindow::WindowMs, now));
}

TEST(DomModel, RingCoverageWarningSurvivesUntimedAndOutOfOrderHeads) {
    const qint64 now = 1'800'000'000'000;
    for (const qint64 headTime : {qint64(0), now - 3'600'000}) { // untimed head, then an hour-old late arrival
        SCOPED_TRACE(headTime);
        DomTradeWindow trades;
        for (int i = 0; i < 10; ++i) trades.ingest(tradeAt(now - 2000, 200, AggressorSide::Sell, 100)); // evicted below
        trades.ingest(tradeAt(headTime, 200, AggressorSide::Buy, 1));
        for (int i = 0; i < DomTradeWindow::Capacity - 1; ++i) trades.ingest(tradeAt(now - 1000, 200, AggressorSide::Buy, .001));
        // The retained head is now that untimed or late entry; the evicted sells were inside the minute.
        LiveOrderBook book;
        book.initialize(0, 400, 0.1);
        apply(book, {{true, 200, 4}, {false, 200.1, 7}});
        DomModel model;
        model.publish(book, trades, true, now);
        EXPECT_DOUBLE_EQ(vol(model, rowAt(model, 2000), DomModel::Sells), 0); // the evicted sells are gone...
        // ...and the summary says the minute is incomplete back to the newest evicted stamp.
        EXPECT_TRUE(model.executionSummary().contains("ring-limited: the last 8,192 trades cover only 2.0 s"))
            << model.executionSummary().toStdString();
    }
    DomTradeWindow untimedOnly; // evicting only untimed entries loses nothing in the window
    for (int i = 0; i < DomTradeWindow::Capacity + 5; ++i) untimedOnly.ingest(tradeAt(i < 5 ? 0 : now - 1000, 200, AggressorSide::Buy, 1));
    EXPECT_EQ(untimedOnly.evictedMaxMs(), 0);
}

TEST(DomModel, CoverageWarningEndsWhenTheNewestEvictedTradeLeavesTheMinute) {
    const qint64 now = 1'800'000'000'000;
    DomTradeWindow trades;
    trades.ingest(tradeAt(now - 2000, 200, AggressorSide::Sell, 100)); // evicted next
    for (int i = 0; i < DomTradeWindow::Capacity; ++i) trades.ingest(tradeAt(0, 200, AggressorSide::Buy, 1)); // untimed only
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 4}, {false, 200.1, 7}});
    DomModel model;
    model.publish(book, trades, true, now);
    EXPECT_TRUE(model.executionSummary().contains("ring-limited"));
    const qint64 expiry = now - 2000 + DomTradeWindow::WindowMs;
    EXPECT_FALSE(model.needsRepublish(expiry - 1));
    EXPECT_TRUE(model.needsRepublish(expiry));
    model.publish(book, trades, true, expiry);
    EXPECT_FALSE(model.executionSummary().contains("ring-limited"));
    EXPECT_FALSE(model.needsRepublish(expiry + 600000)); // settled
}

TEST(DomModel, PublicationRequestsSettleWhenTheLadderGoesAway) {
    const qint64 now = 1'800'000'000'000;
    DomTradeWindow trades;
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 16}, {true, 195, 400}, {false, 200.1, 9}});
    DomModel model;
    model.clear("TEST-USD");
    const auto decaying = [&] {
        model.publish(book, trades, true, now);
        const int touch = rowAt(model, 2000);
        model.setVisibleRows(touch, touch + 60);
        model.publish(book, trades, true, now + 67);
        model.setVisibleRows(touch - 20, touch + 20);
        model.publish(book, trades, true, now + 134);
        ASSERT_TRUE(model.needsRepublish(now + 134)); // mid-decay
    };
    // 1. Withdrawal (INV-130 empty event clears the replica), then the view reports no rows.
    decaying();
    book.clear();
    model.publish(book, trades, true, now + 201);
    EXPECT_EQ(model.rowCount(), 0);
    model.setVisibleRows(-1, -1);
    EXPECT_TRUE(model.needsRepublish(now + 268));
    model.publish(book, trades, true, now + 268);
    EXPECT_FALSE(model.needsRepublish(now + 335));
    // 2. A coarse product replaces a decaying ladder.
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 16}, {true, 195, 400}, {false, 200.1, 9}});
    model.setVisibleRows(-1, -1);
    decaying();
    book.initialize(0, 200, 5);
    apply(book, {{true, 100, 7}, {false, 105, 9}});
    model.publish(book, trades, true, now + 201);
    EXPECT_EQ(model.rowCount(), 0);
    model.setVisibleRows(-1, -1);
    model.publish(book, trades, true, now + 268);
    EXPECT_FALSE(model.needsRepublish(now + 335));
    // 3. A symbol switch clears the model during decay.
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 16}, {true, 195, 400}, {false, 200.1, 9}});
    model.publish(book, trades, true, now + 400);
    decaying();
    model.clear("OTHER-USD");
    EXPECT_FALSE(model.needsRepublish(now + 201));
}

TEST(DomModel, PinnedCumulativeReadsOnlyTheReplicaAndReusesItsSum) {
    LiveOrderBook book;
    book.initialize(0, 500, 0.1);
    apply(book, {{true, 200, 4}, {false, 200.1, 7}});
    DomModel model;
    DomTradeWindow trades;
    model.publish(book, trades, true);
    const auto top = model.index(0, 0).data(DomModel::BucketRole).toLongLong();
    // A replacement band far above the pinned window: keys 10,000,000+ against a top near 3,000.
    book.initialize(1'000'000, 1'000'050, 0.1);
    apply(book, {{true, 1'000'020, 5}, {true, 1'000'010, 3}, {false, 1'000'020.1, 6}});
    model.publish(book, trades, false);
    ASSERT_EQ(model.index(0, 0).data(DomModel::BucketRole).toLongLong(), top);
    EXPECT_DOUBLE_EQ(model.index(0, DomModel::Bid).data(DomModel::CumulativeRole).toDouble(), 8);
    EXPECT_GT(model.lastDepthSteps(), 0);
    EXPECT_LE(model.lastDepthSteps(), static_cast<qint64>(book.getBids().size())); // never the price distance
    model.publish(book, trades, false); // trade-only or decay publication: no rescan
    EXPECT_EQ(model.lastDepthSteps(), 0);
    EXPECT_DOUBLE_EQ(model.index(0, DomModel::Bid).data(DomModel::CumulativeRole).toDouble(), 8);
    apply(book, {{true, 1'000'030, 2}}); // book change: one bounded rescan
    model.publish(book, trades, false);
    EXPECT_DOUBLE_EQ(model.index(0, DomModel::Bid).data(DomModel::CumulativeRole).toDouble(), 10);
    EXPECT_LE(model.lastDepthSteps(), static_cast<qint64>(book.getBids().size()));
    // A tick change rescales the pinned window and still sums only replica levels.
    book.initialize(999'990, 1'000'050, 0.01);
    apply(book, {{true, 1'000'020, 5}, {false, 1'000'020.01, 6}});
    model.publish(book, trades, false);
    EXPECT_DOUBLE_EQ(model.tick(), 0.01);
    EXPECT_DOUBLE_EQ(model.index(0, DomModel::Bid).data(DomModel::CumulativeRole).toDouble(), 5);
    EXPECT_LE(model.lastDepthSteps(), static_cast<qint64>(book.getBids().size()));
}

TEST(DomModel, DisplayStringsAreFormattedOnceUntilTheirValueChanges) {
    const qint64 now = 1'800'000'000'000;
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 4.5}, {true, 195, 400}, {false, 200.1, 7}});
    DomModel model;
    DomTradeWindow trades;
    model.publish(book, trades, true, now);
    const int r = rowAt(model, 2000);
    const auto text = [&](int col) { return model.index(r, col).data().toString(); };
    const QString bid = text(DomModel::Bid), price = text(DomModel::Price);
    const QString neighbour = model.index(rowAt(model, 2010), DomModel::Price).data().toString();
    const QString deepPrice = model.index(rowAt(model, 1950), DomModel::Price).data().toString();
    const QString deepSize = model.index(rowAt(model, 1950), DomModel::Bid).data().toString();
    EXPECT_EQ(deepSize, "400");
    EXPECT_EQ(bid, "4.5");
    EXPECT_EQ(text(DomModel::Bid).constData(), bid.constData()); // repaint: the same shared string
    // A scale-only publication (the wall scrolls out: decay) repaints without reformatting.
    model.setVisibleRows(r - 20, r + 20);
    model.publish(book, trades, true, now + 67);
    model.setVisibleRows(r, r + 60);
    model.publish(book, trades, true, now + 134);
    model.setVisibleRows(r - 20, r + 20);
    model.publish(book, trades, true, now + 201);
    ASSERT_TRUE(model.needsRepublish(now + 201));
    EXPECT_EQ(text(DomModel::Bid).constData(), bid.constData());
    EXPECT_EQ(text(DomModel::Price).constData(), price.constData());
    apply(book, {{true, 200, 5.5}});
    model.publish(book, trades, true, now + 268);
    EXPECT_EQ(text(DomModel::Bid), "5.5");
    EXPECT_EQ(model.index(rowAt(model, 2010), DomModel::Price).data().toString().constData(), neighbour.constData()); // unchanged rows keep theirs
    // Rows below the touch change only cumulative depth: their price and normal-mode size stay.
    EXPECT_EQ(model.index(rowAt(model, 1950), DomModel::Price).data().toString().constData(), deepPrice.constData());
    EXPECT_EQ(model.index(rowAt(model, 1950), DomModel::Bid).data().toString().constData(), deepSize.constData());
    EXPECT_EQ(text(DomModel::Price).constData(), price.constData()); // touch row: its price did not change either
    model.setCumulative(true);
    EXPECT_EQ(text(DomModel::Bid), "5.5");
    EXPECT_EQ(model.index(rowAt(model, 1950), DomModel::Bid).data().toString(), "406");
}

TEST(DomModel, BarsScaleToVisibleRowsWithSquareRootAndSmoothedMaximum) {
    const qint64 now = 1'800'000'000'000;
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    // A 400 wall 50 ticks below the touch; 16 at the touch, 4 one tick down.
    apply(book, {{true, 200, 16}, {true, 199.9, 4}, {true, 195, 400}, {false, 200.1, 9}});
    DomModel model;
    DomTradeWindow trades;
    model.publish(book, trades, true, now);
    EXPECT_DOUBLE_EQ(model.scaleMax(true, false), 400); // no view range yet: every row
    const int touch = rowAt(model, 2000);
    model.setVisibleRows(touch - 20, touch + 20);
    EXPECT_TRUE(model.needsRepublish(now));
    model.publish(book, trades, true, now + 67);
    EXPECT_DOUBLE_EQ(model.scaleMax(true, false), 16); // first reported range applies at once
    EXPECT_DOUBLE_EQ(model.barFraction(16, true, false), 1);
    EXPECT_DOUBLE_EQ(model.barFraction(4, true, false), .5); // square root of 1/4
    EXPECT_DOUBLE_EQ(model.scaleMax(false, false), 9);
    EXPECT_DOUBLE_EQ(model.scaleMax(true, true), 20); // cumulative at the lowest visible row
    EXPECT_FALSE(model.needsRepublish(now + 67));
    model.setVisibleRows(touch, touch + 60); // the wall scrolls into view: jump up
    model.publish(book, trades, true, now + 134);
    EXPECT_DOUBLE_EQ(model.scaleMax(true, false), 400);
    model.setVisibleRows(touch - 20, touch + 20); // and out again: decay, no jump
    qint64 t = now + 134;
    model.publish(book, trades, true, t += 67);
    const double afterOneTick = model.scaleMax(true, false);
    EXPECT_GT(afterOneTick, 16);
    EXPECT_LT(afterOneTick, 400);
    EXPECT_TRUE(model.needsRepublish(t));
    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    while (model.needsRepublish(t) && t < now + 5000) model.publish(book, trades, true, t += 67);
    EXPECT_DOUBLE_EQ(model.scaleMax(true, false), 16);
    EXPECT_GE(t - (now + 134), 300); // settles over roughly 300-500 ms of 67 ms ticks
    EXPECT_LE(t - (now + 134), 600);
    EXPECT_GE(changed.count(), 4);
}

TEST(DomModel, CumulativeSumsFromTheTouchOutwardIncludingLevelsBeyondAPinnedWindow) {
    LiveOrderBook book;
    book.initialize(0, 500, 0.1);
    apply(book, {{true, 200, 4}, {true, 199.9, 3}, {true, 199.5, 2}, {false, 200.1, 7}, {false, 200.3, 1}});
    DomModel model;
    DomTradeWindow trades;
    model.publish(book, trades, true);
    const auto cum = [&](qint64 key, int col) { return model.index(rowAt(model, key), col).data(DomModel::CumulativeRole).toDouble(); };
    EXPECT_DOUBLE_EQ(cum(2001, DomModel::Bid), 0);
    EXPECT_DOUBLE_EQ(cum(2000, DomModel::Bid), 4);
    EXPECT_DOUBLE_EQ(cum(1999, DomModel::Bid), 7);
    EXPECT_DOUBLE_EQ(cum(1995, DomModel::Bid), 9);
    EXPECT_DOUBLE_EQ(cum(1500, DomModel::Bid), 9);
    EXPECT_DOUBLE_EQ(cum(2000, DomModel::Ask), 0);
    EXPECT_DOUBLE_EQ(cum(2001, DomModel::Ask), 7);
    EXPECT_DOUBLE_EQ(cum(2003, DomModel::Ask), 8);
    EXPECT_DOUBLE_EQ(cum(2500, DomModel::Ask), 8);
    const int row = rowAt(model, 1995);
    EXPECT_EQ(model.index(row, DomModel::Bid).data().toString(), "2");
    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    model.setCumulative(true);
    EXPECT_EQ(changed.count(), 1);
    EXPECT_EQ(model.index(row, DomModel::Bid).data().toString(), "9");
    EXPECT_DOUBLE_EQ(model.index(row, DomModel::Bid).data(DomModel::QuantityRole).toDouble(), 2); // data keeps per-row size
    EXPECT_EQ(model.headerData(DomModel::Bid, Qt::Horizontal, Qt::DisplayRole).toString(), "Σ Bid");
    // The market leaves the pinned window: levels between the touch and the window still count.
    apply(book, {{false, 200.1, 0}, {false, 200.3, 0}, {true, 350, 5}, {true, 340, 1}, {false, 350.1, 6}});
    const auto top = model.index(0, 0).data(DomModel::BucketRole);
    model.publish(book, trades, false);
    EXPECT_EQ(model.index(0, 0).data(DomModel::BucketRole), top); // window pinned below the touch
    EXPECT_DOUBLE_EQ(cum(2000, DomModel::Bid), 10);
    EXPECT_DOUBLE_EQ(cum(1995, DomModel::Bid), 15);
}

TEST(DomModel, SizesShowThreeSignificantDigitsWithoutFloatNoise) {
    LearningMode learning;
    EXPECT_EQ(DomModel::sizeText(.634), ".634");
    EXPECT_EQ(DomModel::sizeText(5.8712), "5.87");
    EXPECT_EQ(DomModel::sizeText(13.64), "13.6");
    EXPECT_EQ(DomModel::sizeText(136.4), "136");
    EXPECT_EQ(DomModel::sizeText(999.6), "1k");
    EXPECT_EQ(DomModel::sizeText(1364.2), "1.36k");
    EXPECT_EQ(DomModel::sizeText(12345678.9), "12.3m");
    EXPECT_EQ(DomModel::sizeText(.0634), ".0634");
    EXPECT_EQ(DomModel::sizeText(-.25), "-.25");
    EXPECT_EQ(DomModel::sizeText(.000284), ".000284");
    EXPECT_EQ(DomModel::sizeText(2.92e-6), "<.0001"); // dust, never e-notation
    EXPECT_EQ(DomModel::sizeText(1e-4), ".0001");
    // Signed (Δ) values: never "-<.0001"; dust and exact cancellation read as about zero.
    EXPECT_EQ(DomModel::signedSizeText(1.25), "+1.25");
    EXPECT_EQ(DomModel::signedSizeText(-.5), "-.5");
    EXPECT_EQ(DomModel::signedSizeText(1e-4), "+.0001");
    EXPECT_EQ(DomModel::signedSizeText(-1e-4), "-.0001");
    EXPECT_EQ(DomModel::signedSizeText(9.99e-5), "≈0");
    EXPECT_EQ(DomModel::signedSizeText(-1e-7), "≈0");
    EXPECT_EQ(DomModel::signedSizeText(0), "≈0");
    // The server sends float sizes widened to double: 0.0032f is 0.0031999999191612.
    const double noisy = double(0.0032f);
    EXPECT_EQ(DomModel::sizeText(noisy), ".0032");
    EXPECT_EQ(DomModel::fullSizeText(noisy), "0.0032");
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, noisy}, {false, 200.1, double(1.2345678f)}});
    DomModel model;
    model.clear("BTC-USD");
    model.publish(book, {}, true);
    const auto bid = model.index(rowAt(model, 2000), DomModel::Bid);
    EXPECT_EQ(bid.data().toString(), "0.0032"); // the default Adaptive format keeps the leading zero
    EXPECT_DOUBLE_EQ(bid.data(DomModel::QuantityRole).toDouble(), noisy); // full value stays in data
    const auto tip = bid.data(Qt::ToolTipRole).toString();
    EXPECT_TRUE(tip.startsWith("0.0032 BTC resting bid")) << tip.toStdString();
    EXPECT_FALSE(tip.contains("0.00319999"));
    EXPECT_TRUE(model.index(rowAt(model, 2001), DomModel::Ask).data(Qt::ToolTipRole).toString().startsWith("1.234568 BTC"));
    EXPECT_EQ(model.index(rowAt(model, 2001), DomModel::Ask).data().toString(), "1.23");
}

TEST(DomModel, SizeFormatsNeverHideNeverZeroAndNeverUseAnExponent) {
    const DomModel::SizeStyle adaptive{3, true, 1e-8}, four{4, true, 1e-8};
    EXPECT_EQ(DomModel::sizeText(.0642, adaptive), "0.0642");
    EXPECT_EQ(DomModel::sizeText(.000235, adaptive), "0.000235");
    EXPECT_EQ(DomModel::sizeText(2.35e-5, adaptive), "0.0000235"); // compact shows <.0001
    EXPECT_EQ(DomModel::sizeText(2.35e-5), "<.0001");
    EXPECT_EQ(DomModel::sizeText(1.2e-9, adaptive), "<0.00000001");
    EXPECT_EQ(DomModel::sizeText(1.114, adaptive), "1.11");
    EXPECT_EQ(DomModel::sizeText(1.114, four), "1.114");
    EXPECT_EQ(DomModel::sizeText(999.96, four), "1k");
    EXPECT_EQ(DomModel::sizeText(999.94, four), "999.9");
    EXPECT_EQ(DomModel::sizeText(1364.2, four), "1.364k");
    EXPECT_EQ(DomModel::sizeText(7.1e12), "7.1t"); // was 7.1e+03b
    EXPECT_EQ(DomModel::signedSizeText(-2.5e-6, adaptive), "-0.0000025");
    EXPECT_EQ(DomModel::signedSizeText(0.1 + 0.2 - 0.3, adaptive), "≈0"); // float noise is cancellation
    for (double v = 1.37e-8; v < 9e14; v *= 1.37)
        for (const auto& style : {DomModel::SizeStyle{}, adaptive, four}) {
            const QString text = DomModel::sizeText(v, style);
            EXPECT_FALSE(text.contains('e')) << v;
            EXPECT_NE(text, "0") << v;
            EXPECT_FALSE(text.isEmpty()) << v;
        }
    for (const auto format : {DomModel::SizeFormat::Compact, DomModel::SizeFormat::Adaptive, DomModel::SizeFormat::AdaptiveDim})
        EXPECT_EQ(DomModel::sizeFormatFromKey(DomModel::sizeFormatKey(format)), format);
    EXPECT_EQ(DomModel::sizeFormatFromKey("junk"), DomModel::SizeFormat::Adaptive); // the brief's recommendation
}

TEST(DomModel, AdaptiveDigitsTellNeighbouringLevelsApartAndSettleWithoutFlicker) {
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 1.111}, {true, 199.9, 1.114}, {false, 200.1, 5}});
    DomModel model;
    model.clear("BTC-USD");
    ASSERT_EQ(model.sizeFormat(), DomModel::SizeFormat::Adaptive);
    qint64 now = 1'800'000'000'000;
    model.publish(book, {}, true, now);
    const auto text = [&](qint64 key) { return model.index(rowAt(model, key), DomModel::Bid).data().toString(); };
    EXPECT_EQ(model.sizeStyle().digits, 4);
    EXPECT_EQ(text(2000), "1.111");
    EXPECT_EQ(text(1999), "1.114");
    apply(book, {{true, 199.9, 3}}); // no two neighbours read alike at three digits any more
    model.publish(book, {}, true, now += 67);
    EXPECT_EQ(model.sizeStyle().digits, 4) << "held: no flicker on a live book";
    EXPECT_EQ(text(2000), "1.111");
    model.publish(book, {}, true, now += DomModel::SizeDigitsHoldMs);
    EXPECT_EQ(model.sizeStyle().digits, 3);
    EXPECT_EQ(text(2000), "1.11");
    model.setSizeFormat(DomModel::SizeFormat::Compact);
    EXPECT_EQ(text(2000), "1.11");
    EXPECT_EQ(model.index(rowAt(model, 2001), DomModel::Ask).data().toString(), "5");
    // Dimming: AdaptiveDim only, by notional at the row's price (USD quote).
    EXPECT_FALSE(model.dimmed(rowAt(model, 2000), 0.4));
    model.setSizeFormat(DomModel::SizeFormat::AdaptiveDim);
    EXPECT_TRUE(model.dimmed(rowAt(model, 2000), 0.4));  // $80
    EXPECT_FALSE(model.dimmed(rowAt(model, 2000), 0.6)); // $120
}

TEST(DomDelegate, EverySizeInkKeepsTheReadingFloorOnBarsAndBackground) {
    for (const QColor ground : {QColor("#1E1E1E"), QColor("#1B1F24"), QColor("#0F1114")})
        for (const bool bid : {true, false})
            for (double f = 0; f <= 1.0001; f += 0.05) {
                const QColor light = DomBarDelegate::sizeTextColor(bid, f);
                const QColor off = DomBarDelegate::inkOn(ground, light);
                EXPECT_GE(DomBarDelegate::contrast(DomBarDelegate::over(off, ground), ground), DomBarDelegate::ReadingFloor) << bid << f;
                QColor fill = DomBarDelegate::barColor(bid, f);
                fill.setAlpha(150);
                const QColor bar = DomBarDelegate::over(fill, ground);
                const QColor on = DomBarDelegate::inkOn(bar, light);
                EXPECT_GE(DomBarDelegate::contrast(DomBarDelegate::over(on, bar), bar), DomBarDelegate::ReadingFloor) << bid << f;
                const QColor best = DomBarDelegate::bestFill(bid);
                EXPECT_GE(DomBarDelegate::contrast(DomBarDelegate::inkOn(best, light), best), DomBarDelegate::ReadingFloor) << bid;
            }
    EXPECT_GE(DomBarDelegate::contrast(theme::text3(), QColor("#1E1E1E")), DomBarDelegate::ReadingFloor); // dimmed sizes
}

TEST(DomModel, ManualAnchorAndRecenterAcrossRapidBookMoves) {
    LiveOrderBook book;
    book.initialize(0, 500, 0.1);
    apply(book, {{true, 200, 1}, {false, 200.1, 1}});
    DomModel model;
    DomTradeWindow trades;
    model.publish(book, trades, true);
    const auto top = model.index(0, 0).data(DomModel::BucketRole);
    for (int i = 0; i < 100; ++i) {
        apply(book, {{true, 200 + i * 0.1, 0}, {false, 200.1 + i * 0.1, 0},
                     {true, 200.1 + i * 0.1, 1}, {false, 200.2 + i * 0.1, 1}});
        model.publish(book, trades, false);
        EXPECT_EQ(model.index(0, 0).data(DomModel::BucketRole), top);
    }
    model.publish(book, trades, true);
    EXPECT_NE(model.index(0, 0).data(DomModel::BucketRole), top);
    EXPECT_EQ(model.centerRow(), DomModel::Rows / 2);
}

TEST(DomModel, ExecutionsUseContainingBucketAndGridChangesRebucketTheRawRing) {
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 4}, {false, 200.3, 7}});
    DomTradeWindow trades;
    trades.ingest(trade(200.09, AggressorSide::Buy));
    trades.ingest(trade(200.19, AggressorSide::Sell));
    trades.ingest(trade(std::numeric_limits<double>::infinity(), AggressorSide::Sell));
    trades.ingest(trade(std::numeric_limits<double>::quiet_NaN(), AggressorSide::Buy));
    DomModel model;
    model.publish(book, trades, true);
    EXPECT_EQ(vol(model, rowAt(model, 2000), DomModel::Buys), 1);
    EXPECT_EQ(vol(model, rowAt(model, 2001), DomModel::Sells), 1);
    book.initialize(100, 300, 0.2);
    apply(book, {{true, 200, 4}, {false, 200.4, 7}});
    model.publish(book, trades, false);
    EXPECT_EQ(vol(model, rowAt(model, 1000), DomModel::Buys), 1);
    EXPECT_EQ(vol(model, rowAt(model, 1000), DomModel::Sells), 1);
    int buyCount = 0, sellCount = 0;
    for (int r = 0; r < model.rowCount(); ++r) {
        buyCount += vol(model, r, DomModel::Buys);
        sellCount += vol(model, r, DomModel::Sells);
    }
    EXPECT_EQ(buyCount, 1);
    EXPECT_EQ(sellCount, 1);
}

TEST(DomModel, ServerQuantisedSnapshotsNeverAdvertiseFalsePrecision) {
    LearningMode learning; // reads the full aggregation and summary forms
    RemoteGridDataSource source{"127.0.0.1", "1"}; // No network: real production snapshot/delta slots.
    OrderBookDock dock(nullptr, &source);
    dock.resize(650, 600);
    dock.show();
    auto* timer = dock.findChild<QTimer*>("domPublishTimer");
    ASSERT_NE(timer, nullptr);
    timer->stop();
    QSignalSpy updates(&source, &IGridDataSource::liveOrderBookUpdated);
    auto* model = static_cast<DomModel*>(dock.findChild<QTableView*>()->model());
    QAbstractItemModelTester tester(model, QAbstractItemModelTester::FailureReportingMode::Fatal);
    struct Case { const char* symbol; double bid, ask, tick; bool coarse; };
    // Wire prices after the server's 0.1 aggregation, including its zero-price PEPE levels.
    // Alternate valid/coarse products to prove old rows and spread disappear and recover.
    for (const auto& c : {Case{"BTC-USD", 84000, 84001, .1, false},
                          Case{"DOGE-USD", .1, .1, .1, true},
                          Case{"ETH-USD", 2500, 2500.5, .1, false},
                          Case{"FARTCOIN-USD", .7, .8, .1, true},
                          Case{"PEPE-USD", 0, 0, .1, true},
                          Case{"ETH-USD", 6000, 6001, .1, false},
                          Case{"DOGE-USD", .2, .2, .1, true}}) {
        SCOPED_TRACE(c.symbol);
        const QString symbol = c.symbol;
        source.subscribe(symbol);
        dock.onSymbolChanged(symbol);
        updates.clear();
        emit source.streamClient()->snapshotReceived(symbol, {{c.bid, 7}}, {{c.ask, 9}},
            c.tick, source.streamClient()->bookDeliveryGeneration(c.symbol));
        QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        const auto& book = source.getDirectLiveOrderBook(c.symbol);
        EXPECT_DOUBLE_EQ(book.getTickSize(), c.tick);
        // Other consumers still receive a usable replica and nonempty deltas, even for PEPE.
        ASSERT_EQ(updates.count(), 1);
        EXPECT_FALSE(qvariant_cast<std::vector<BookDelta>>(updates[0][1]).empty());
        EXPECT_FALSE(source.isBookSnapshotStale(symbol));
        EXPECT_EQ(book.getBidCount(), 1u);
        EXPECT_EQ(book.getAskCount(), 1u);
        EXPECT_DOUBLE_EQ(book.getBidVolume(), 7);
        EXPECT_DOUBLE_EQ(book.getAskVolume(), 9);
        ASSERT_TRUE(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
        const auto aggregation = dock.findChild<QLabel*>("domAggregation")->toolTip().section('\n', 0, 0);
        const auto summary = dock.findChild<QLabel*>("domBookSummary")->toolTip().section('\n', 0, 0);
        if (c.coarse) {
            EXPECT_EQ(model->rowCount(), 0);
            EXPECT_EQ(aggregation, QString("Server aggregation 0.1 USD is too coarse for %1").arg(symbol));
            EXPECT_TRUE(summary.isEmpty());
            // The coarse reason is live state: quiet tooltips keep it, without the trade window.
            TooltipHelp::instance().setExplanatory(false);
            EXPECT_EQ(dock.findChild<QLabel*>("domAggregation")->toolTip(), aggregation);
            TooltipHelp::instance().setExplanatory(true);
            EXPECT_FALSE(dock.findChild<QLabel*>("domFreshness")->text().contains("Waiting for book"));
        } else {
            EXPECT_EQ(model->rowCount(), DomModel::Rows);
            EXPECT_TRUE(aggregation.startsWith("Aggregation:"));
            EXPECT_TRUE(summary.contains("Bucketed spread"));
        }
        // A subsequent level update keeps using the same replica, without a new snapshot/retry.
        emit source.streamClient()->l2UpdateReceived(symbol, {{true, c.bid, 11}},
            c.tick, source.streamClient()->bookDeliveryGeneration(c.symbol));
        QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        EXPECT_DOUBLE_EQ(book.getBidVolume(), 11);
        EXPECT_DOUBLE_EQ(book.getAskVolume(), 9);
        EXPECT_DOUBLE_EQ(book.getTickSize(), c.tick);
        source.unsubscribe(symbol);
    }
}

TEST(DomModel, CoarseOrUnavailableAggregationExplainsWhyThereIsNoLadder) {
    LiveOrderBook book;
    DomModel model;
    model.clear("TEST-USD");
    QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::Fatal);
    DomTradeWindow trades;
    book.initialize(0, 200, 1);
    apply(book, {{true, 100, 7}, {false, 100, 9}});
    model.publish(book, trades, true);
    EXPECT_EQ(model.rowCount(), DomModel::Rows); // Exactly 1% remains permitted.
    apply(book, {{true, 100, 0}, {false, 100, 0}, {true, 99, 7}, {false, 99, 9}});
    model.publish(book, trades, true);
    EXPECT_EQ(model.rowCount(), 0); // Same product loses rows when its tick becomes too coarse.
    EXPECT_TRUE(model.aggregation().contains("too coarse for TEST-USD"));
    EXPECT_TRUE(model.summary().isEmpty());
    book.initialize(0, .1, .1);
    apply(book, {{true, 0, 7}, {false, 0, 9}});
    model.publish(book, trades, true);
    EXPECT_EQ(model.rowCount(), 0);
    EXPECT_TRUE(model.aggregation().contains("Server aggregation 0.1 USD"));
    book.clear();
    model.publish(book, trades, true);
    EXPECT_TRUE(model.aggregation().contains("unavailable"));
    EXPECT_TRUE(model.summary().isEmpty());
    book.initialize(0, 200, 1);
    apply(book, {{true, 100, 7}, {false, 101, 9}});
    model.publish(book, trades, true);
    EXPECT_EQ(model.rowCount(), DomModel::Rows);
    EXPECT_TRUE(model.summary().contains("Bucketed spread"));
}

TEST(DomModel, EthReplicaPreservesAdjacentServerLevelsAndBookTop) {
    RemoteGridDataSource source{"127.0.0.1", "1"};
    // Adjacent 0.1 levels on each side must survive at both ETH price scales.
    // The chart book-top and Agent API consume this same dense replica view.
    for (const auto& prices : {std::array{2500.3, 2500.4, 2500.8, 2500.9},
                               std::array{6000.0, 6000.1, 6000.5, 6000.6}}) {
        SCOPED_TRACE(prices[1]);
        source.subscribe("ETH-USD");
        const auto generation = source.streamClient()->bookDeliveryGeneration("ETH-USD");
        emit source.streamClient()->snapshotReceived("ETH-USD",
            {{prices[0], 3}, {prices[1], 7}}, {{prices[2], 9}, {prices[3], 5}}, .1, generation);
        QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall);
        const auto& book = source.getDirectLiveOrderBook("ETH-USD");
        EXPECT_DOUBLE_EQ(book.getTickSize(), .1);
        std::vector<std::pair<uint32_t, double>> bids, asks;
        const auto view = book.captureDenseNonZero(bids, asks, 10);
        ASSERT_EQ(view.bidLevels.size(), 2u);
        ASSERT_EQ(view.askLevels.size(), 2u);
        const auto priceAt = [&](uint32_t index) { return view.minPrice + index * view.tickSize; };
        EXPECT_NEAR(priceAt(bids[0].first), prices[1], 1e-9);
        EXPECT_NEAR(priceAt(bids[1].first), prices[0], 1e-9);
        EXPECT_NEAR(priceAt(asks[0].first), prices[2], 1e-9);
        EXPECT_NEAR(priceAt(asks[1].first), prices[3], 1e-9);
        EXPECT_DOUBLE_EQ(bids[0].second, 7);
        EXPECT_DOUBLE_EQ(bids[1].second, 3);
        EXPECT_DOUBLE_EQ(asks[0].second, 9);
        EXPECT_DOUBLE_EQ(asks[1].second, 5);
        const auto api = AgentApi::captureBook(book, 10, 1000, {});
        ASSERT_EQ(api.bids.size(), 2u);
        ASSERT_EQ(api.asks.size(), 2u);
        EXPECT_EQ(api.bestBid, prices[1]);
        EXPECT_EQ(api.bestAsk, prices[2]);
        EXPECT_DOUBLE_EQ(api.bids[1].price, prices[0]);
        EXPECT_DOUBLE_EQ(api.asks[1].price, prices[3]);
        emit source.streamClient()->l2UpdateReceived("ETH-USD", {{true, prices[0], 4}}, .1, generation);
        QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall);
        EXPECT_EQ(book.getBidCount(), 2u);
        EXPECT_DOUBLE_EQ(book.getBidVolume(), 11);
        source.unsubscribe("ETH-USD");
    }
}

TEST(DomModel, BookWireVersionFencesOlderReadyAndUnavailableEvents) {
    RemoteGridDataSource source{"127.0.0.1", "1"};
    source.subscribe("DOGE-USD");
    const auto generation = source.streamClient()->bookDeliveryGeneration("DOGE-USD");
    auto snapshot = [&](double bid, double ask, double tick, uint64_t version,
                        const QString& status = QStringLiteral("ready")) {
        emit source.streamClient()->snapshotReceived("DOGE-USD", {{bid, 1}}, {{ask, 2}},
                                                     tick, generation, status, version);
        QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall);
    };
    emit source.streamClient()->l2UpdateReceived("DOGE-USD", {{true, .20002, 3}},
                                                 .00002, generation, 8);
    QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall);
    snapshot(.20000, .20006, .00002, 7); // Missing delta forbids an earlier snapshot.
    EXPECT_EQ(source.getDirectLiveOrderBook("DOGE-USD").getTickSize(), 0.0);
    snapshot(.20000, .20006, .00002, 8); // Complete snapshot at the fenced version recovers.
    EXPECT_DOUBLE_EQ(source.getDirectLiveOrderBook("DOGE-USD").getBidVolume(), 1.0);
    snapshot(.20000, .20006, .00002, 10);
    const auto& book = source.getDirectLiveOrderBook("DOGE-USD");
    EXPECT_DOUBLE_EQ(book.getTickSize(), .00002);
    DomTradeWindow trades;
    DomModel display;
    display.publish(book, trades, true);
    ASSERT_GT(display.rowCount(), 0);
    int withdrawals = 0;
    QObject::connect(&source, &IGridDataSource::liveOrderBookUpdated, &source,
        [&](const QString& symbol, const std::vector<BookDelta>& deltas) {
            if (symbol != "DOGE-USD") return;
            // Withdrawal can destroy the replica; reacquire as the GUI readers do.
            const auto& current = source.getDirectLiveOrderBook(symbol.toStdString());
            display.publish(current, trades, true);
            if (current.getTickSize() == 0.0) {
                EXPECT_TRUE(deltas.empty());
                EXPECT_EQ(display.rowCount(), 0);
                ++withdrawals;
            }
        });
    snapshot(.1, .2, .1, 9); // Older queued snapshot after the current subscribe snapshot.
    EXPECT_DOUBLE_EQ(book.getTickSize(), .00002);
    snapshot(.1, .2, .1, 10); // Duplicate version cannot replace an already ready book.
    EXPECT_DOUBLE_EQ(book.getTickSize(), .00002);
    emit source.streamClient()->l2UpdateReceived("DOGE-USD", {{true, .20002, 3}},
                                                 .00002, generation, 11);
    QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall);
    EXPECT_EQ(book.getBidCount(), 2u);
    emit source.streamClient()->l2UpdateReceived("DOGE-USD", {{true, .20004, 4}},
                                                 .00002, generation, 10);
    QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall);
    EXPECT_EQ(book.getBidCount(), 2u);
    snapshot(0, 0, 0, 12, QStringLiteral("invalidated"));
    EXPECT_EQ(book.getTickSize(), 0.0);
    EXPECT_EQ(withdrawals, 1);
    snapshot(.20000, .20006, .00002, 11); // Cannot repopulate after invalidation.
    EXPECT_EQ(book.getTickSize(), 0.0);
    snapshot(.20000, .20006, .00002, 13);
    EXPECT_DOUBLE_EQ(book.getTickSize(), .00002);
    emit source.streamClient()->l2UpdateReceived("DOGE-USD", {{true, .20002, 3}},
                                                 .1, generation, 14);
    QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall);
    EXPECT_EQ(book.getTickSize(), 0.0);
    EXPECT_EQ(withdrawals, 2);
    snapshot(.20000, .20006, .00002, 13); // Older ready event cannot restore a cleared book.
    EXPECT_EQ(book.getTickSize(), 0.0);
    snapshot(.20000, .20006, .00002, 14); // Retry at the current version is complete.
    EXPECT_DOUBLE_EQ(book.getBidVolume(), 1.0);
    EXPECT_GT(display.rowCount(), 0);
    emit source.streamClient()->l2UpdateReceived("DOGE-USD", {{true, .20002, 3}},
                                                 .00002, generation, 15);
    QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall);
    EXPECT_EQ(book.getBidCount(), 2u);
    source.unsubscribe("DOGE-USD");
    EXPECT_EQ(withdrawals, 3);
    EXPECT_EQ(display.rowCount(), 0);
}

TEST(DomModel, ExecutionsMatchReplicaTruncationAtDecimalBoundariesWithNonzeroOrigin) {
    LiveOrderBook book;
    book.initialize(90.3, 130, .1);
    const double price = 100.1;
    apply(book, {{true, price, 7}, {false, 100.5, 9}});
    DomTradeWindow trades;
    trades.ingest(trade(price, AggressorSide::Buy));
    trades.ingest(trade(price + .09, AggressorSide::Buy)); // same containing bucket, never rounded up
    DomModel model;
    model.publish(book, trades, true);
    int hits = 0;
    for (int r = 0; r < model.rowCount(); ++r) {
        if (model.index(r, DomModel::Bid).data(DomModel::QuantityRole).toDouble() > 0) {
            ++hits;
            EXPECT_EQ(vol(model, r, DomModel::Buys), 2);
        }
    }
    EXPECT_EQ(hits, 1);
}

TEST(DomModel, LockedAndCrossedBooksRetainUniqueSideRows) {
    for (const double ask : {200., 199.}) {
        LiveOrderBook book;
        book.initialize(0, 400, .1);
        apply(book, {{true, 200, 7}, {false, ask, 9}});
        DomModel model;
        model.publish(book, {}, true);
        int bids = 0, asks = 0;
        for (int r = 0; r < model.rowCount(); ++r) {
            const auto side = model.index(r, 0).data(DomModel::BestSideRole).toString();
            bids += side.contains("Bid"); asks += side.contains("Ask");
        }
        EXPECT_EQ(bids, 1); EXPECT_EQ(asks, 1);
        EXPECT_TRUE(model.summary().contains(ask == 200 ? "spread <0.1" : "spread -1.0")) << model.summary().toStdString();
    }
}

namespace sb = sentinel::book;
// Book, model and the pulse's monotonic clock, stepped like the dock's 67 ms timer.
struct PulseRig {
    LiveOrderBook book;
    DomModel model;
    DomTradeWindow trades;
    qint64 wall = 1'800'000'000'000, t = 1000;
    PulseRig() {
        book.initialize(0, 400, 0.1);
        model.clear("BTC-USD");
        apply(book, {{true, 200, 10}, {true, 199.9, 4}, {true, 199.8, 4}, {true, 199.7, 4},
                     {false, 200.1, 10}, {false, 200.2, 4}, {false, 200.3, 4}, {false, 200.4, 4}});
    }
    // A trade received after the last step: inside the next step's interval.
    sb::Trade received(double price, double size, sb::Aggressor side) const { return {price, size, side, t + 1}; }
    void step(std::span<const sb::Trade> received = {}, bool follow = true) {
        wall += 67;
        t += 67;
        model.publish(book, trades, follow, wall);
        model.pulseStep(t, received);
    }
    int row(qint64 key) { return rowAt(model, key); }
    DomPulseCell cell(qint64 key, bool bid) { return model.pulse(row(key), bid); }
};

TEST(DomPulse, AddedPulledAndEatenFlashOnTheirRowsWithTagsAndSmallChangesHide) {
    PulseRig rig;
    rig.step();
    ASSERT_EQ(rig.model.lastPulseEvents(), 0u); // first step only observes
    const std::array trades{rig.received(200.1, 2.5, sb::Aggressor::Buy)};
    apply(rig.book, {{true, 199.9, 6}, {false, 200.2, 1}, {false, 200.1, 7.5}, {true, 199.8, 4.1}});
    rig.step(trades);
    EXPECT_EQ(rig.model.lastPulseEvents(), 4u); // the classifier sees the 0.1 change too
    const auto added = rig.cell(1999, true), pulled = rig.cell(2002, false), eaten = rig.cell(2001, false);
    EXPECT_DOUBLE_EQ(added.change, 2);
    EXPECT_DOUBLE_EQ(added.changeAlpha, 1);
    EXPECT_LT(added.grow, 1); // the segment grows outward over the first ticks
    EXPECT_EQ(rig.model.pulseTag(rig.row(1999), true, false), "+2");
    EXPECT_DOUBLE_EQ(pulled.change, -3);
    EXPECT_EQ(rig.model.pulseTag(rig.row(2002), false, false), "-3");
    EXPECT_DOUBLE_EQ(eaten.eaten, 2.5);
    EXPECT_DOUBLE_EQ(eaten.change, 0); // the drop was traded, not pulled
    EXPECT_EQ(rig.model.pulseTag(rig.row(2001), false, true), "×2.5");
    // 0.1 is under 5% of the largest visible bid (10): no flash.
    EXPECT_DOUBLE_EQ(rig.model.pulseThreshold(true), 0.5);
    EXPECT_DOUBLE_EQ(rig.cell(1998, true).change, 0);
    for (qint64 key : {1997, 2000, 2003}) {
        EXPECT_EQ(rig.cell(key, true).change + rig.cell(key, false).change, 0) << key;
        EXPECT_EQ(rig.cell(key, true).eaten + rig.cell(key, false).eaten, 0) << key;
    }
}

TEST(DomPulse, FlashesFadeWithinTheFadeTimeAndRepublishSettles) {
    PulseRig rig;
    rig.step();
    apply(rig.book, {{false, 200.2, 1}});
    rig.step();
    const int row = rig.row(2002);
    ASSERT_DOUBLE_EQ(rig.cell(2002, false).change, -3);
    ASSERT_EQ(rig.model.pulseTag(row, false, false), "-3"); // cached while live
    QSignalSpy changed(&rig.model, &QAbstractItemModel::dataChanged);
    double alpha = 1;
    // Unchanged book: the fading row still repaints every tick.
    constexpr qint64 fadeMs = 1200; // owner spec, not the constant under test
    for (qint64 age = 67; age < fadeMs; age += 67) {
        ASSERT_TRUE(rig.model.needsRepublish(rig.wall + 67)) << age;
        const int before = changed.count();
        rig.step();
        ASSERT_EQ(changed.count(), before + 1) << age;
        EXPECT_LE(changed.last().at(0).value<QModelIndex>().row(), row);
        EXPECT_GE(changed.last().at(1).value<QModelIndex>().row(), row);
        const double now = rig.cell(2002, false).changeAlpha;
        EXPECT_LT(now, alpha) << age;
        EXPECT_GT(now, 0) << age;
        alpha = now;
    }
    rig.step(); // 1,206 ms: gone
    EXPECT_DOUBLE_EQ(rig.cell(2002, false).change, 0);
    EXPECT_TRUE(rig.model.pulseTag(row, false, false).isEmpty());
    ASSERT_TRUE(rig.model.needsRepublish(rig.wall + 67)); // repaint the cleared row once
    const int before = changed.count();
    rig.step();
    EXPECT_EQ(changed.count(), before + 1);
    EXPECT_FALSE(rig.model.needsRepublish(rig.wall + 67));
    rig.step();
    EXPECT_FALSE(rig.model.needsRepublish(rig.wall + 67));
}

TEST(DomPulse, ScrollFollowShiftSymbolSwitchAndWithdrawalProduceNoEvents) {
    PulseRig rig;
    apply(rig.book, {{true, 199.6, 4}, {true, 199.5, 4}, {true, 199.4, 4}, {false, 200.5, 4}, {false, 200.6, 4}});
    const auto flashes = [&] {
        int live = 0;
        for (int r = 0; r < rig.model.rowCount(); ++r)
            for (bool bid : {true, false}) live += rig.model.pulse(r, bid).change != 0 || rig.model.pulse(r, bid).eaten != 0;
        return live;
    };
    rig.step();
    const int center = rig.model.centerRow();
    // Scroll: the visible window moves by 12 rows, the book does not.
    rig.model.setVisibleRows(center - 30, center - 6);
    rig.step({}, false);
    EXPECT_EQ(rig.model.lastPulseEvents(), 0u);
    // Follow: the mid falls three ticks; only the five pulled bids are events.
    rig.model.setVisibleRows(center - 12, center + 12);
    rig.step();
    const auto top = rig.model.index(0, 0).data(DomModel::BucketRole).toLongLong();
    apply(rig.book, {{true, 200, 0}, {true, 199.9, 0}, {true, 199.8, 0}, {true, 199.7, 0}, {true, 199.6, 0}});
    rig.step();
    ASSERT_NE(rig.model.index(0, 0).data(DomModel::BucketRole).toLongLong(), top);
    EXPECT_EQ(rig.model.lastPulseEvents(), 5u);
    EXPECT_EQ(flashes(), 5);
    for (qint64 key : {2000, 1999, 1998, 1997, 1996}) EXPECT_LT(rig.cell(key, true).change, 0) << key;
    // Pinned, then Recenter with an unchanged book: a window move alone.
    rig.step({}, false);
    apply(rig.book, {{false, 200.1, 0}, {false, 200.2, 0}, {false, 200.3, 0}});
    rig.step({}, false);
    EXPECT_EQ(rig.model.lastPulseEvents(), 3u);
    const auto pinned = rig.model.index(0, 0).data(DomModel::BucketRole).toLongLong();
    rig.step({}, true);
    ASSERT_NE(rig.model.index(0, 0).data(DomModel::BucketRole).toLongLong(), pinned);
    EXPECT_EQ(rig.model.lastPulseEvents(), 0u);
    // Symbol switch: another product's book at the same prices is a fresh baseline.
    rig.model.clear("ETH-USD");
    EXPECT_EQ(flashes(), 0);
    apply(rig.book, {{true, 199.5, 40}, {true, 199.4, 1}, {false, 200.5, 30}, {false, 200.6, 1}});
    rig.step();
    EXPECT_EQ(rig.model.lastPulseEvents(), 0u);
    EXPECT_EQ(flashes(), 0);
    // Withdrawal (INV-130 empty update clears the replica), then different sizes return.
    rig.book.clear();
    rig.step();
    EXPECT_EQ(rig.model.rowCount(), 0);
    EXPECT_EQ(rig.model.lastPulseEvents(), 0u);
    rig.book.initialize(0, 400, 0.1);
    apply(rig.book, {{true, 199.5, 2}, {true, 199.4, 9}, {false, 200.5, 1}, {false, 200.6, 9}});
    rig.step();
    EXPECT_EQ(rig.model.lastPulseEvents(), 0u);
    EXPECT_EQ(flashes(), 0);
    EXPECT_FALSE(rig.model.needsRepublish(rig.wall + 67));
}

TEST(DomPulse, FooterSumsEachKindPerSideAndNamesTheBiggestPull) {
    PulseRig rig;
    rig.step();
    EXPECT_EQ(rig.model.pulseSummary(), "Ask pull 0 eat 0 · Bid pull 0 eat 0");
    const std::array first{rig.received(200.1, 1.1, sb::Aggressor::Buy), rig.received(200, 2, sb::Aggressor::Sell)};
    apply(rig.book, {{false, 200.1, 8.9}, {true, 200, 8}, {false, 200.3, 0}, {false, 200.4, 1.2}});
    rig.step(first);
    apply(rig.book, {{true, 199.7, 3.6}, {false, 200.2, 4.5}});
    rig.step();
    // Asks pulled 4 + 2.8, bids 0.4; the largest single pull is the 4 at 200.3.
    // One labelled grammar in every form (brief DOM-5).
    EXPECT_EQ(rig.model.pulseSummary(), "Ask pull 6.8 eat 1.1 · Bid pull 0.4 eat 2 · max pull 4 @ 200.3");
    EXPECT_EQ(rig.model.pulseSummary(DomModel::PulseText::NoMax), "Ask pull 6.8 eat 1.1 · Bid pull 0.4 eat 2");
    EXPECT_EQ(rig.model.pulseSummary(DomModel::PulseText::TwoLines), "Ask pull 6.8 eat 1.1\nBid pull 0.4 eat 2");
    EXPECT_DOUBLE_EQ(rig.model.pulseTotals().side[1].added, 0.5);
    const auto version = rig.model.pulseTotalsVersion();
    rig.step();
    EXPECT_EQ(rig.model.pulseTotalsVersion(), version); // unchanged numbers: no footer rebuild
}

TEST(DomPulse, PublishAndStepAllocateNothingAfterWarmUp) {
    PulseRig rig;
    std::array<sb::Trade, 4> received{};
    int tags = 0;
    const auto cycle = [&](int i) {
        received[0] = rig.received(200.1, 0.5, sb::Aggressor::Buy);
        rig.step(std::span(received.data(), 1), i % 7 != 0);
        for (int r = rig.model.centerRow() - 6; r <= rig.model.centerRow() + 6; ++r)
            for (bool bid : {true, false}) {
                const auto cell = rig.model.pulse(r, bid);
                if (cell.change) tags += !rig.model.pulseTag(r, bid, false).isEmpty();
                if (cell.eaten) tags += !rig.model.pulseTag(r, bid, true).isEmpty();
            }
        (void)rig.model.needsRepublish(rig.wall);
        (void)rig.model.pulseTotals();
    };
    for (int i = 0; i < 40; ++i) cycle(i);
    std::vector<std::array<BookLevelUpdate, 2>> changes;
    for (int i = 0; i < 60; ++i) changes.push_back({BookLevelUpdate{false, 200.1, 10.0 - i % 3}, BookLevelUpdate{true, 199.9, 4.0 + i % 5}});
    size_t allocations = 0;
    for (int i = 0; i < 60; ++i) {
        rig.book.applyUpdates(std::span(changes[i]), std::chrono::system_clock::now(), nullptr); // replica work, not counted
        gAllocations = 0;
        gCounting = true;
        cycle(i);
        // Fading frames repaint flashes and tags without new events.
        cycle(i);
        gCounting = false;
        allocations += gAllocations;
    }
    EXPECT_EQ(allocations, 0u); // operator new: classifier, model and std containers
    EXPECT_GT(tags, 200); // the counted cycles read live tags
    // Qt strings allocate through malloc, outside that counter: a fading tag is the same
    // shared string on every repaint, formatted once when its flash starts.
    apply(rig.book, {{true, 199.8, 9}});
    rig.step();
    const int row = rig.row(1998);
    const QChar* tag = rig.model.pulseTag(row, true, false).constData();
    ASSERT_EQ(rig.model.pulseTag(row, true, false), "+5");
    const auto formats = rig.model.pulseTagFormats();
    for (int i = 0; i < 10; ++i) {
        rig.step();
        ASSERT_GT(rig.model.pulse(row, true).changeAlpha, 0);
        EXPECT_EQ(rig.model.pulseTag(row, true, false).constData(), tag) << i;
    }
    EXPECT_EQ(rig.model.pulseTagFormats(), formats); // formatted once, when the flash started
}

TEST(DomFreshness, LiveQuietBookHasChangeAgeButDoesNotBecomeStale) {
    DomFreshness state;
    EXPECT_TRUE(state.text(10000).startsWith("Waiting"));
    state.lastChangeMs = 10000;
    state.connected = true;
    EXPECT_EQ(state.text(13400), "Connected · last change 3.4 s");
    EXPECT_TRUE(state.text(1000000).startsWith("Connected"));
    state.connected = false;
    EXPECT_TRUE(state.text(1000000).startsWith("Disconnected"));
    state.connected = true;
    state.awaitingBook = true;
    EXPECT_TRUE(state.text(1000000).startsWith("Waiting"));
    state.awaitingBook = false;
    state.snapshotStale = true;
    EXPECT_TRUE(state.text(1000000).startsWith("Stale snapshot"));
}

class Source : public IGridDataSource {
public:
    LiveOrderBook book;
    mutable int reads = 0;
    QString staleSymbol;
    bool isBookSnapshotStale(const QString& symbol) const override { return symbol == staleSymbol; }
    Source() { book.initialize(0, 500, 0.1); }
    void update(std::initializer_list<BookLevelUpdate> updates, qint64 at = 0) {
        const auto timestamp = at ? std::chrono::system_clock::time_point(std::chrono::milliseconds(at))
                                  : std::chrono::system_clock::now();
        std::vector<BookDelta> deltas;
        book.applyUpdates(std::span(updates.begin(), updates.size()), timestamp, &deltas);
        if (!deltas.empty()) emit liveOrderBookUpdated("BTC-USD", deltas);
    }
    void send(const Trade& value) { emit tradeReceived(value); }
    const LiveOrderBook& getDirectLiveOrderBook(const std::string&) const override { ++reads; return book; }
    void subscribe(const QString&) override {}
    void unsubscribe(const QString&) override {}
    void setCandleHistoryViewport(const QString&, int64_t, qint64, qint64) override {}
    void sendTradeCommand(const trading::TradeCommand&) override {}
    void sendAlgoCommand(const std::string&, const std::string&, const std::string&, const trading::AlgoParams&,
                         const std::string&) override {}
};

struct DomDock : testing::Test {
    Source source;
    OrderBookDock dock{nullptr, &source};
    QTableView* table = dock.findChild<QTableView*>("domLadder");
    DomModel* model = static_cast<DomModel*>(table->model());
    QLabel* freshness = dock.findChild<QLabel*>("domFreshness");
    // The scripted books are a few levels: native rows unless a test picks a grouping.
    void SetUp() override { dock.setGrouping(OrderBookDock::Grouping::Fixed, 0.1); dock.resize(650, 600); dock.onSymbolChanged("BTC-USD"); }
    void show() { dock.show(); QTest::qWait(90); }
    void flushEvents() { QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall); }
};

TEST_F(DomDock, NarrowLadderFitsWithoutScrollingAndRestoresExecutionColumns) {
    LearningMode learning;
    model->setSizeFormat(DomModel::SizeFormat::Compact); // the compact ladder fits Delta at 260
    show();
    for (int width : {650, 260, 200, 180, 650}) {
        dock.resize(width, 600);
        QCoreApplication::processEvents();
        ASSERT_TRUE(QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection));
        EXPECT_EQ(dock.width(), width);
        EXPECT_EQ(table->horizontalScrollBarPolicy(), Qt::ScrollBarAlwaysOff);
        EXPECT_EQ(table->horizontalScrollBar()->maximum(), 0);
        EXPECT_EQ(table->horizontalScrollBar()->value(), 0);
        EXPECT_LE(table->horizontalHeader()->length(), table->viewport()->width());
        for (int col : {DomModel::Bid, DomModel::Price, DomModel::Ask}) {
            EXPECT_FALSE(table->isColumnHidden(col));
            EXPECT_GE(table->columnViewportPosition(col), 0);
            EXPECT_LE(table->columnViewportPosition(col) + table->columnWidth(col), table->viewport()->width());
        }
        EXPECT_EQ(table->isColumnHidden(DomModel::Buys), width < 300);
        EXPECT_EQ(table->isColumnHidden(DomModel::Delta), width <= 200);
        const auto* aggregation = dock.findChild<QLabel*>("domAggregation");
        const auto* summary = dock.findChild<QLabel*>("domBookSummary");
        EXPECT_FALSE(aggregation->wordWrap());
        EXPECT_EQ(summary->y(), freshness->y());
        EXPECT_LT(table->y() - (dock.findChild<QWidget*>("domLeanStrip")->isVisible() ? dock.findChild<QWidget*>("domLeanStrip")->height() + 2 : 0), 110); // heading + two metadata lines, not a seven-line paragraph.
        EXPECT_TRUE(aggregation->text().contains("USD"));
        EXPECT_TRUE(aggregation->text().contains("BTC"));
        EXPECT_TRUE(table->horizontalHeader()->toolTip().contains("last 60 s by trade time"));
        EXPECT_TRUE(table->horizontalHeader()->toolTip().contains("unknown"));
    }
}

TEST_F(DomDock, MetadataFitsThroughResizesFontChangesAndRegrouping) {
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    show();
    auto* aggregation = dock.findChild<QLabel*>("domAggregation");
    auto* spread = dock.findChild<QLabel*>("domBookSummary");
    auto& help = TooltipHelp::instance();
    help.setExplanatory(false);
    const auto check = [&](const QString& state, const QString& brief) {
        SCOPED_TRACE(state.toStdString());
        flushEvents();
        ASSERT_TRUE(QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection));
        for (int width : {650, 260, 200, 180, 260, 650}) {
            SCOPED_TRACE(width);
            dock.resize(width, 600);
            QCoreApplication::processEvents();
            ASSERT_TRUE(QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection));
            QCoreApplication::processEvents();
            EXPECT_EQ(dock.width(), width);
            for (QLabel* label : {aggregation, spread, freshness}) {
                EXPECT_TRUE(label->isVisible());
                EXPECT_LE(label->fontMetrics().horizontalAdvance(label->text()), label->contentsRect().width())
                    << label->text().toStdString();
                EXPECT_LE(label->mapTo(&dock, QPoint(label->width(), 0)).x(), width);
            }
            const int room = spread->width() + freshness->width();
            const int needed = spread->fontMetrics().horizontalAdvance("Spr 0.1") + freshness->fontMetrics().horizontalAdvance(state);
            EXPECT_EQ(freshness->text(), needed <= room ? state : brief);
            EXPECT_TRUE(freshness->toolTip().startsWith(state + " · last change "));
            EXPECT_TRUE(spread->text() == "Spread 0.1 USD" || spread->text() == "Spr 0.1");
            EXPECT_TRUE(aggregation->text().contains(model->group() == 1 ? "0.1" : "1"));
            EXPECT_TRUE(aggregation->text().contains("USD"));
            EXPECT_TRUE(aggregation->text().contains("BTC"));
            const bool full = aggregation->fontMetrics().horizontalAdvance(model->aggregation(true)) <= aggregation->contentsRect().width();
            if (full) EXPECT_EQ(aggregation->text(), model->aggregation(true));
            EXPECT_EQ(aggregation->toolTip(), full ? QString() : model->aggregation());
            {
                LearningMode learning;
                EXPECT_EQ(aggregation->toolTip(), model->aggregation() + "\n" + model->executionSummary());
            }
        }
    };
    for (int pixels : {10, 13}) {
        SCOPED_TRACE(pixels);
        QFont font("Menlo");
        font.setPixelSize(pixels);
        dock.setFont(font);
        dock.setGrouping(OrderBookDock::Grouping::Fixed, 0.1);
        if (pixels == 10) check("Initializing", "Starting");
        emit source.connectionStatusChanged(false);
        check("Disconnected", "Offline");
        emit source.connectionStatusChanged(true);
        check("Waiting for book", "Wait: book");
        source.update({{true, 200, double(pixels)}});
        check("Live", "Live");
        dock.setGrouping(OrderBookDock::Grouping::Fixed, 1.0);
        ASSERT_EQ(model->group(), 10);
        emit source.bookSnapshotStaleChanged("BTC-USD", true);
        check("Stale", "Stale");
        emit source.bookSnapshotStaleChanged("BTC-USD", false);
    }
    dock.setGrouping(OrderBookDock::Grouping::Fixed, 0.1);
    dock.onSymbolChanged("EQ:AAPL");
    ASSERT_TRUE(QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection));
    EXPECT_EQ(freshness->text(), "Candles only · no order book");
    EXPECT_EQ(freshness->toolTip(), freshness->text());
}

TEST_F(DomDock, NarrowCoarseWarningKeepsTheReasonInBothTooltipModes) {
    dock.resize(180, 600);
    source.update({{true, 0.1, 1}, {false, 0.2, 1}});
    show();
    ASSERT_TRUE(QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection));
    auto* label = dock.findChild<QLabel*>("domAggregation");
    ASSERT_TRUE(label->text().startsWith("Coarse"));
    EXPECT_LE(label->fontMetrics().horizontalAdvance(label->text()), label->contentsRect().width());
    EXPECT_TRUE(dock.findChild<QLabel*>("domBookSummary")->text().isEmpty());
    EXPECT_EQ(label->toolTip(), "Server aggregation 0.1 USD is too coarse for BTC-USD");
    LearningMode learning;
    EXPECT_EQ(label->toolTip(), model->aggregationIssue() + "\n" + model->executionSummary());
}

TEST_F(DomDock, EightPlaceSizesHavePriorityOverExtraColumnsInANarrowBook) {
    QFont font(QStringLiteral("Menlo"));
    font.setPixelSize(10);
    table->setFont(font);
    model->setSizeFormat(DomModel::SizeFormat::Adaptive);
    source.update({{true, 200, 0.00020982}, {false, 200.1, 0.00020982}});
    dock.resize(242, 600);
    show();
    const int digits = QFontMetrics(font).horizontalAdvance("0.00020982");
    ASSERT_GE(model->centerRow(), 0);
    ASSERT_GE(table->viewport()->width(), (digits + 6) * 2 + 54);
    for (int col : {DomModel::Bid, DomModel::Ask})
        EXPECT_GE(table->columnWidth(col), digits + 6);
    EXPECT_LE(table->horizontalHeader()->length(), table->viewport()->width());
    dock.resize(650, 600);
    QCoreApplication::processEvents();
    EXPECT_FALSE(table->isColumnHidden(DomModel::Delta));
    EXPECT_FALSE(table->isColumnHidden(DomModel::Buys));
    EXPECT_FALSE(table->isColumnHidden(DomModel::Sells));
}

TEST_F(DomDock, EveryHeaderTextFitsItsSectionAtTheDefaultFontAndWidths) {
    // W-0155: the 11 px header over 10 px cells clipped "Sell vol" at its left edge.
    const QString previousStyle = qApp->styleSheet();
    qApp->setStyleSheet(DarkTheme{}.stylesheet());
    QFont app = dock.font();
    app.setPixelSize(10); // the GUI's 10 pt application font (FontManager)
    dock.setFont(app);
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    show();
    auto* header = table->horizontalHeader();
    ASSERT_EQ(header->font().pixelSize(), 11);
    const QFontMetrics fm(header->font());
    int volumeColumnsSeen = 0;
    for (int width : {260, 280, 320, 400, 500, 650}) {
        dock.resize(width, 600);
        QCoreApplication::processEvents();
        ASSERT_TRUE(QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection));
        for (int col = 0; col < DomModel::Columns; ++col) {
            if (table->isColumnHidden(col)) continue;
            volumeColumnsSeen += col == DomModel::Sells;
            const QString text = model->headerData(col, Qt::Horizontal, Qt::DisplayRole).toString();
            // QSS padding 0 4px on each side of the text (TableChrome.hpp).
            EXPECT_LE(fm.horizontalAdvance(text) + 8, header->sectionSize(col)) << text.toStdString() << " at " << width;
        }
    }
    EXPECT_GT(volumeColumnsSeen, 0);

    // A larger header font makes "Sell vol" wider than the normal volume sample.
    // It must participate in the shared width even though "Buy vol" is shorter.
    header->setStyleSheet({});
    QFont largeFont(QStringLiteral("Menlo"));
    largeFont.setPixelSize(40);
    header->setFont(largeFont);
    dock.resize(1600, 600);
    QCoreApplication::processEvents();
    ASSERT_TRUE(QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection));
    ASSERT_FALSE(table->isColumnHidden(DomModel::Sells));
    ASSERT_EQ(header->font().pixelSize(), 40);
    ASSERT_TRUE(QFontInfo(header->font()).fixedPitch());
    const QFontMetrics largeHeaderFont(header->font());
    for (int col : {DomModel::Buys, DomModel::Sells, DomModel::Delta}) {
        const QString text = model->headerData(col, Qt::Horizontal, Qt::DisplayRole).toString();
        EXPECT_LE(largeHeaderFont.horizontalAdvance(text) + 8, header->sectionSize(col)) << text.toStdString();
    }

    dock.setFont(QFont());
    qApp->setStyleSheet(previousStyle);
}

TEST(DomDelegate, HeatmapRampPriceDigitsAndSizeTextTint) {
    // The order book samples the same cool and warm ramps as a fresh chart.
    const auto texels = heatmap::gpu::paletteTexels(heatmap::gpu::gradientsFor(heatmap::HeatmapChartSettings{}));
    const auto texel = [&](int i) { return QColor(texels[i * 4], texels[i * 4 + 1], texels[i * 4 + 2]); };
    EXPECT_EQ(DomBarDelegate::barColor(true, 1), texel(255));
    EXPECT_EQ(DomBarDelegate::barColor(false, 1), texel(511));
    EXPECT_EQ(DomBarDelegate::barColor(true, 0), texel(140));
    EXPECT_EQ(DomBarDelegate::barColor(false, 0), texel(396));
    EXPECT_EQ(DomBarDelegate::barColor(false, 1), QColor(255, 174, 120));
    const QColor lowBid = DomBarDelegate::barColor(true, 0), midBid = DomBarDelegate::barColor(true, .5);
    EXPECT_LT(lowBid.red(), lowBid.green());
    EXPECT_GT(lowBid.blue(), lowBid.green()); // navy
    EXPECT_GT(lowBid.blue(), 0);
    EXPECT_LT(lowBid.blue(), midBid.blue());
    EXPECT_LT(midBid.green(), 255);
    const QColor lowAsk = DomBarDelegate::barColor(false, 0);
    EXPECT_GT(lowAsk.red(), lowAsk.green());
    EXPECT_LT(lowAsk.red(), DomBarDelegate::barColor(false, .5).red());
    EXPECT_LT(DomBarDelegate::sizeTextColor(true, .1).alpha(), DomBarDelegate::sizeTextColor(true, .9).alpha());
    EXPECT_GT(DomBarDelegate::sizeTextColor(true, .5).red(), DomBarDelegate::barColor(true, .5).red()); // lighter tint
    EXPECT_EQ(DomBarDelegate::dimPrefixLength("84123.4"), 3);   // 841 | 23.4
    EXPECT_EQ(DomBarDelegate::dimPrefixLength("84123.45"), 4);  // 8412 | 3.45
    EXPECT_EQ(DomBarDelegate::dimPrefixLength("0.20002"), 4);   // 0.20 | 002
    EXPECT_EQ(DomBarDelegate::dimPrefixLength("12"), 0);
}

TEST_F(DomDock, HiddenIngestsAllTradesButDoesNoModelOrReplicaReadWork) {
    LearningMode learning;
    QSignalSpy changed(model, &QAbstractItemModel::dataChanged);
    QSignalSpy reset(model, &QAbstractItemModel::modelReset);
    QSignalSpy inserted(model, &QAbstractItemModel::rowsInserted);
    for (int i = 0; i < 1500; ++i) {
        source.send(trade(200, i < 1400 ? AggressorSide::Buy : AggressorSide::Unknown));
        source.update({{true, 200, double(i + 1)}, {false, 200.1, 1}});
    }
    QTest::qWait(160);
    EXPECT_EQ(source.reads, 0);
    EXPECT_EQ(changed.count() + reset.count() + inserted.count(), 0);
    show();
    EXPECT_EQ(vol(*model, rowAt(*model, 2000), DomModel::Buys), 1400);
    EXPECT_TRUE(table->horizontalHeader()->toolTip().contains("unknown side: 100"));
    const int reads = source.reads;
    dock.hide();
    const int notifications = changed.count() + reset.count() + inserted.count();
    source.send(trade(200, AggressorSide::Sell));
    source.update({{true, 200, 9999}});
    QTest::qWait(160);
    EXPECT_EQ(source.reads, reads);
    EXPECT_EQ(changed.count() + reset.count() + inserted.count(), notifications);
    show();
    EXPECT_EQ(vol(*model, rowAt(*model, 2000), DomModel::Sells), 1);
    EXPECT_DOUBLE_EQ(model->index(rowAt(*model, 2000), DomModel::Bid).data(DomModel::QuantityRole).toDouble(), 9999);
}

TEST_F(DomDock, FollowingAQuietBookRemainsCentredAfterATallViewportOpens) {
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    dock.resize(260, 225);
    show();
    ASSERT_GE(model->centerRow(), 0);
    const auto center = [&] {
        return table->visualRect(model->index(model->centerRow(), DomModel::Price)).center().y();
    };
    ASSERT_NEAR(center(), table->viewport()->height() / 2, 22);
    dock.resize(260, 960);
    QCoreApplication::processEvents();
    EXPECT_NEAR(center(), table->viewport()->height() / 2, 22);
    QTest::qWait(90);
    EXPECT_NEAR(center(), table->viewport()->height() / 2, 22);
}

TEST_F(DomDock, FollowShowsWholePriceLevelsAtEitherEdgeIncludingAfterResize) {
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    show();
    for (int height : {989, 965, 953, 273, 469, 660}) {
        SCOPED_TRACE(height);
        dock.resize(260, height);
        QCoreApplication::processEvents();
        const int pixels = table->viewport()->height();
        const int first = table->rowAt(0), last = table->rowAt(pixels - 1);
        ASSERT_GE(first, 0);
        ASSERT_GT(last, first);
        EXPECT_EQ(table->rowViewportPosition(first), 0);
        EXPECT_EQ(table->rowViewportPosition(last) + table->rowHeight(last), pixels);
        EXPECT_NEAR(table->visualRect(model->index(model->centerRow(), DomModel::Price)).center().y(),
                    pixels / 2, table->rowHeight(first));
    }
}

TEST_F(DomDock, ScrollPinsPriceAndPositionThenButtonRestoresFollow) {
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    show();
    QWheelEvent wheel(QPointF(20, 20), table->viewport()->mapToGlobal(QPoint(20, 20)),
                      QPoint(), QPoint(0, 120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(table->viewport(), &wheel);
    const int scroll = table->verticalScrollBar()->value();
    const auto top = model->index(0, 0).data(DomModel::BucketRole);
    source.update({{true, 200, 0}, {false, 200.1, 0}, {true, 210, 1}, {false, 210.1, 1}});
    QTest::qWait(90);
    EXPECT_EQ(table->verticalScrollBar()->value(), scroll);
    EXPECT_EQ(model->index(0, 0).data(DomModel::BucketRole), top);
    dock.findChild<QPushButton*>("domRecenter")->click();
    EXPECT_NE(model->index(0, 0).data(DomModel::BucketRole), top);
    EXPECT_NEAR(table->visualRect(model->index(model->centerRow(), 0)).center().y(), table->viewport()->height() / 2, 22);
    EXPECT_TRUE(dock.findChild<QPushButton*>("domRecenter")->isChecked());
    EXPECT_EQ(dock.findChild<QPushButton*>("domRecenter")->text(), "Follow");
    const auto recenteredTop = model->index(0, 0).data(DomModel::BucketRole);
    source.update({{true, 210, 0}, {false, 210.1, 0}, {true, 220, 1}, {false, 220.1, 1}});
    QTest::qWait(90);
    EXPECT_NE(model->index(0, 0).data(DomModel::BucketRole), recenteredTop);
}

TEST_F(DomDock, VisibleUpdatesCoalesceAtFifteenHz) {
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    show();
    auto* timer = dock.findChild<QTimer*>("domPublishTimer");
    ASSERT_NE(timer, nullptr);
    EXPECT_EQ(timer->interval(), 67);
    timer->stop(); // Deliver real timeout signals synchronously; no scheduler timing assertions.
    QSignalSpy changed(model, &QAbstractItemModel::dataChanged);
    for (int batch = 0; batch < 25; ++batch) {
        const int before = changed.count();
        for (int i = 0; i < 100; ++i) {
            source.send(trade(200, AggressorSide::Buy));
            source.update({{true, 200, double(batch * 100 + i + 2)}});
        }
        flushEvents();
        EXPECT_EQ(changed.count(), before) << "No publication between timer ticks";
        QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection);
        EXPECT_EQ(changed.count(), before + 1) << "One publication per timer tick";
    }
    EXPECT_EQ(vol(*model, rowAt(*model, 2000), DomModel::Buys), 2500);
}

TEST_F(DomDock, QuietConnectedBookRetainsLastChangeAgeAndDetectsDisconnect) {
    // Connection signal predates symbol switch; the datasource retains its state.
    emit source.connectionStatusChanged(true);
    dock.onSymbolChanged("ETH-USD");
    dock.onSymbolChanged("BTC-USD");
    const qint64 changedAt = QDateTime::currentMSecsSinceEpoch() - 60000;
    source.update({{true, 200, 2}, {false, 200.1, 3}}, changedAt);
    show();
    auto* timer = dock.findChild<QTimer*>("domPublishTimer");
    ASSERT_NE(timer, nullptr);
    flushEvents(); // The datasource sends book and connection changes through queued signals.
    QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection);
    const auto agedLive = [&] {
        const QString status = freshness->toolTip();
        return freshness->isVisible() && freshness->text() == "Live" && status.startsWith("Live · last change ") &&
               status.section("last change ", 1).section(" s", 0, 0).toDouble() >= 60.0;
    };
    ASSERT_TRUE(QTest::qWaitFor([&] { return agedLive(); }, 2000))
        << "the DOM freshness label to show an aged live book (got: "
        << freshness->text().toStdString() << ", " << freshness->toolTip().toStdString() << ")";
    timer->stop();
    for (int i = 0; i < 100; ++i) {
        // Like the real replica: identical updates advance getLastUpdate but
        // produce no deltas / liveOrderBookUpdated signal.
        apply(source.book, {{true, 200, 2}, {false, 200.1, 3}});
        QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection);
    }
    EXPECT_TRUE(agedLive());
    EXPECT_EQ(freshness->toolTip().count("last change"), 1);
    emit source.connectionStatusChanged(false);
    flushEvents();
    QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection);
    EXPECT_EQ(freshness->text(), "Disconnected");
    EXPECT_TRUE(freshness->toolTip().startsWith("Disconnected · last change "));
    emit source.connectionStatusChanged(true);
    flushEvents();
    QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection);
    EXPECT_EQ(freshness->text(), "Waiting for book");
    EXPECT_TRUE(freshness->toolTip().startsWith("Waiting for book · last change "));
    source.update({{true, 200, 3}});
    flushEvents();
    QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection);
    EXPECT_EQ(freshness->text(), "Live");
    EXPECT_TRUE(freshness->toolTip().startsWith("Live · last change "));
}

TEST_F(DomDock, NonUserScrollDoesNotStopFollowingAndSymbolSwitchRereadsStaleSnapshot) {
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    show();
    table->verticalScrollBar()->setValue(table->verticalScrollBar()->value() - 220);
    dock.resize(650, 450);
    const auto top = model->index(0, 0).data(DomModel::BucketRole);
    source.update({{true, 200, 0}, {false, 200.1, 0}, {true, 210, 1}, {false, 210.1, 1}});
    flushEvents();
    QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection);
    EXPECT_NE(model->index(0, 0).data(DomModel::BucketRole), top);
    source.staleSymbol = "ETH-USD";
    dock.onSymbolChanged("ETH-USD");
    QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection);
    EXPECT_EQ(freshness->text(), "Stale");
    EXPECT_TRUE(freshness->toolTip().startsWith("Stale · last change "));
}

TEST(DomWindow, MinimizedMainWindowStopsTimerAndRetainsTradeIngestion) {
    Source source;
    QMainWindow window;
    auto* dock = new OrderBookDock(&window, &source);
    dock->setGrouping(OrderBookDock::Grouping::Fixed, 0.1); // a two-level book: native rows
    window.addDockWidget(Qt::LeftDockWidgetArea, dock);
    dock->onSymbolChanged("BTC-USD");
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    window.resize(650, 600);
    window.show();
    QTest::qWait(90);
    auto* timer = dock->findChild<QTimer*>("domPublishTimer");
    ASSERT_TRUE(timer->isActive());
    window.setWindowState(Qt::WindowMinimized);
    EXPECT_FALSE(timer->isActive());
    const int reads = source.reads;
    source.send(trade(200, AggressorSide::Sell));
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    QMetaObject::invokeMethod(dock, "refreshDisplay", Qt::DirectConnection);
    EXPECT_EQ(source.reads, reads);
    window.setWindowState(Qt::WindowNoState);
    window.show();
    QTest::qWait(90);
    EXPECT_TRUE(timer->isActive());
    auto* model = static_cast<DomModel*>(dock->findChild<QTableView*>("domLadder")->model());
    EXPECT_EQ(vol(*model, rowAt(*model, 2000), DomModel::Sells), 1);
}

TEST_F(DomDock, TabVisibilityStopsPublicationWithoutLosingEvents) {
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    show();
    // QDockWidget emits this when another tab covers it (isVisible stays true).
    emit dock.visibilityChanged(false);
    const int reads = source.reads;
    QSignalSpy changed(model, &QAbstractItemModel::dataChanged);
    source.send(trade(200, AggressorSide::Sell));
    source.update({{true, 200, 91}});
    QTest::qWait(160);
    EXPECT_EQ(source.reads, reads);
    EXPECT_EQ(changed.count(), 0);
    emit dock.visibilityChanged(true);
    QTest::qWait(90);
    EXPECT_EQ(vol(*model, rowAt(*model, 2000), DomModel::Sells), 1);
}

TEST_F(DomDock, SymbolChangeWhileHiddenClearsOldRowsAndCountsOnShow) {
    LearningMode learning;
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    source.send(trade(200, AggressorSide::Buy));
    show();
    dock.hide();
    QSignalSpy reset(model, &QAbstractItemModel::modelReset);
    dock.onSymbolChanged("ETH-USD");
    source.send(trade(200, AggressorSide::Buy));
    QTest::qWait(90);
    EXPECT_EQ(reset.count(), 0);
    show();
    EXPECT_EQ(vol(*model, rowAt(*model, 2000), DomModel::Buys), 0);
    EXPECT_TRUE(model->headerData(DomModel::Bid, Qt::Horizontal, Qt::ToolTipRole).toString().contains("ETH"));
}

TEST_F(DomDock, CumulativeToggleSwitchesTheSizeColumnsAndPersists) {
    source.update({{true, 200, 1}, {true, 199.9, 2}, {false, 200.1, 1}});
    show();
    auto* toggle = dock.findChild<QToolButton*>("domCumulative");
    ASSERT_NE(toggle, nullptr);
    EXPECT_TRUE(toggle->isCheckable());
    EXPECT_FALSE(toggle->isChecked());
    const int row = rowAt(*model, 1999);
    EXPECT_EQ(model->index(row, DomModel::Bid).data().toString(), "2");
    toggle->click();
    EXPECT_TRUE(model->cumulative());
    EXPECT_EQ(model->index(row, DomModel::Bid).data().toString(), "3");
    {
        Source other;
        OrderBookDock reopened{nullptr, &other};
        EXPECT_TRUE(reopened.findChild<QToolButton*>("domCumulative")->isChecked());
        auto* reopenedModel = static_cast<DomModel*>(reopened.findChild<QTableView*>("domLadder")->model());
        EXPECT_TRUE(reopenedModel->cumulative());
    }
    toggle->click();
    EXPECT_FALSE(model->cumulative());
    OrderBookDock reopened{nullptr, &source};
    EXPECT_FALSE(reopened.findChild<QToolButton*>("domCumulative")->isChecked());
}

// visualRect and the delegate use logical pixels. grab() retains the screen's
// device resolution, so sample the centre of the requested logical pixel.
static QColor widgetPixel(const QImage& image, int x, int y) {
    const auto dpr = image.devicePixelRatio();
    return image.pixelColor(int((x + .5) * dpr), int((y + .5) * dpr));
}

TEST_F(DomDock, BestCellsFillInTheSideColourAndBarsUseTheRamp) {
    // An 800 wall 500 ticks down, far outside the viewport, must not shrink the visible bars.
    source.update({{true, 200, 8}, {true, 199.9, 2}, {true, 150, 800}, {false, 200.1, 5}});
    show();
    for (int i = 0; i < 2; ++i) QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection);
    const QImage image = table->viewport()->grab().toImage();
    const auto pixel = [&](int row, int col, double x) {
        const QRect cell = table->visualRect(model->index(row, col));
        return widgetPixel(image, cell.left() + int(cell.width() * x), cell.center().y());
    };
    const int best = rowAt(*model, 2000), next = rowAt(*model, 1999), ask = rowAt(*model, 2001);
    EXPECT_DOUBLE_EQ(model->scaleMax(true, false), 8);
    EXPECT_EQ(pixel(best, DomModel::Bid, .1), DomBarDelegate::bestFill(true));
    EXPECT_EQ(pixel(ask, DomModel::Ask, .1), DomBarDelegate::bestFill(false));
    // A 2 next to an 8 on the visible scale: half-length bar (square root), drawn from the price side.
    const QColor near = pixel(next, DomModel::Bid, .8), far = pixel(next, DomModel::Bid, .2);
    EXPECT_GT(near.blue(), near.red() + 40); // ramp colour, not the neutral cell background
    EXPECT_LT(std::abs(far.blue() - far.red()), 10);
    EXPECT_NE(pixel(next, DomModel::Bid, .45), pixel(next, DomModel::Bid, .55));
}

TEST_F(DomDock, DepthLineRunsUnderTheSizeTextAtThirtyFivePercent) {
    // A deep wall far below keeps the cumulative line near the price side, inside the digits' box.
    source.update({{true, 200, 10}, {true, 199.9, 5.0123}, {true, 199, 1000}, {false, 200.1, 5}});
    // Keep the distant fixture levels visible below the taller Lean plots.
    dock.resize(650, 850);
    show();
    for (int i = 0; i < 2; ++i) QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection);
    const QImage image = table->viewport()->grab().toImage();
    const int row = rowAt(*model, 1999);
    QStyleOptionViewItem opt;
    opt.rect = table->visualRect(model->index(row, DomModel::Bid));
    opt.font = table->font();
    opt.fontMetrics = QFontMetrics(opt.font);
    const QRect text = DomBarDelegate::sizeTextRect(opt, model->index(row, DomModel::Bid).data().toString());
    const QRect area = opt.rect.adjusted(2, 2, -2, -2);
    const int x = area.right() - int(std::lround(model->barFraction(model->size(row, true, true), true, true) * (area.width() - 1)));
    ASSERT_GE(x, text.left() + 1);
    ASSERT_LE(x, text.right() - 1);
    EXPECT_NE(widgetPixel(image, x, opt.rect.top()), widgetPixel(image, x - 2, opt.rect.top())); // drawn above the text
    EXPECT_EQ(widgetPixel(image, x, text.top()), widgetPixel(image, x - 2, text.top()));         // stopped at the digits
    EXPECT_EQ(DomBarDelegate::DepthLineAlpha, 89);
}

TEST_F(DomDock, RowsHaveHorizontalHairlinesAndNoVerticalRules) {
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    show();
    EXPECT_FALSE(table->showGrid());
    const QImage image = table->viewport()->grab().toImage();
    const int row = rowAt(*model, 1997); // an empty row inside the viewport
    const QRect bid = table->visualRect(model->index(row, DomModel::Bid));
    const QRect price = table->visualRect(model->index(row, DomModel::Price));
    ASSERT_TRUE(QRect(QPoint(), table->viewport()->size()).contains(bid));
    const QColor ground = widgetPixel(image, bid.center().x(), bid.center().y());
    // Between two cells of the row: plain background, no vertical rule.
    EXPECT_EQ(widgetPixel(image, bid.right(), bid.center().y()), ground);
    EXPECT_EQ(widgetPixel(image, price.left(), price.center().y()), ground);
    // The row's bottom pixel row: the line token at 50% over the background.
    const QColor rule = widgetPixel(image, bid.center().x(), bid.bottom());
    const QColor expected = DomBarDelegate::over(DomBarDelegate::rowRule(), ground);
    EXPECT_NEAR(rule.red(), expected.red(), 2);
    EXPECT_NEAR(rule.green(), expected.green(), 2);
    EXPECT_NEAR(rule.blue(), expected.blue(), 2);
    EXPECT_EQ(DomBarDelegate::rowRule().alpha(), 128);
    EXPECT_EQ(DomBarDelegate::rowRule().rgb(), theme::line().rgb());
}

TEST_F(DomDock, TradesLeaveTheWindowWithoutAnyNewEvent) {
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    source.send(tradeAt(QDateTime::currentMSecsSinceEpoch() - DomTradeWindow::WindowMs + 300, 200, AggressorSide::Buy, 2));
    show();
    EXPECT_DOUBLE_EQ(vol(*model, rowAt(*model, 2000), DomModel::Buys), 2);
    QTest::qWait(600); // the dock's own 67 ms timer, no book or trade event
    EXPECT_DOUBLE_EQ(vol(*model, rowAt(*model, 2000), DomModel::Buys), 0);
}

struct DomPulseDock : DomDock {
    qint64 clock = 5000;
    QTimer* timer = nullptr;
    void SetUp() override {
        DomDock::SetUp();
        dock.setPulseClock([this] { return clock; });
        source.update({{true, 200, 10}, {true, 199.9, 5}, {false, 200.1, 10}, {false, 200.2, 4}});
        show();
        timer = dock.findChild<QTimer*>("domPublishTimer");
        timer->stop();
        tick();
    }
    void tick(qint64 ms = 67) {
        flushEvents();
        clock += ms;
        QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection);
    }
    QToolButton* toggle() { return dock.findChild<QToolButton*>("domPulse"); }
    DomPulseCell cell(qint64 key, bool bid) { return model->pulse(rowAt(*model, key), bid); }
};

TEST_F(DomPulseDock, QuietBookTotalsExpireOnScheduleFedEveryTick) {
    ASSERT_TRUE(toggle()->isChecked()); // default on
    source.update({{true, 199.9, 0}});
    tick();
    const auto footer = dock.findChild<QLabel*>("domPulseFooter");
    ASSERT_TRUE(footer->isVisible());
    EXPECT_EQ(footer->text(), "Ask pull 0 eat 0 · Bid pull 5 eat 0 · max pull 5 @ 199.9");
    {
        LearningMode learning;
        EXPECT_TRUE(footer->toolTip().contains("last 10 s"));
    }
    // The bar scale decays in wall time: let it settle so only the pulse clock moves.
    QTest::qWait(700);
    // No book change for ten seconds: the totals still move, from the timer alone.
    for (int i = 1; i < 149; ++i) tick();
    EXPECT_EQ(footer->text(), "Ask pull 0 eat 0 · Bid pull 5 eat 0 · max pull 5 @ 199.9");
    tick(); // 9,983 ms after the pull
    EXPECT_TRUE(footer->text().contains("Bid pull 5"));
    tick(); // 10,050 ms
    EXPECT_EQ(footer->text(), "Ask pull 0 eat 0 · Bid pull 0 eat 0");
}

TEST_F(DomPulseDock, TradesAreStampedOnReceiptAndEatTheNextSnapshot) {
    // Received in the same millisecond as the last snapshot, carrying an old exchange time.
    source.send(tradeAt(1000, 200.1, AggressorSide::Buy, 2));
    source.update({{false, 200.1, 8}});
    tick();
    EXPECT_DOUBLE_EQ(cell(2001, false).eaten, 2);
    EXPECT_DOUBLE_EQ(cell(2001, false).change, 0);
    for (int i = 0; i < 20; ++i) {
        source.send(trade(200, AggressorSide::Sell, 0.5));
        source.update({{true, 200, 10.0 - 0.5 * (i + 1)}});
        tick(i % 3 ? 67 : 0); // also a tick in the same millisecond
        EXPECT_DOUBLE_EQ(cell(2000, true).eaten, 0.5) << i;
    }
    EXPECT_EQ(model->pulseOutOfIntervalTotal(), 0u);
}

TEST_F(DomPulseDock, HiddenOrDisabledPulseDoesNoWorkAndStartsFromAFreshBaseline) {
    const auto noFlashes = [&] {
        for (qint64 key : {1999, 2000, 2001, 2002})
            for (bool bid : {true, false}) EXPECT_EQ(cell(key, bid).change + cell(key, bid).eaten, 0) << key << bid;
    };
    dock.hide();
    const auto steps = model->pulseSteps();
    source.update({{true, 199.9, 0}, {false, 200.2, 40}});
    source.send(trade(200.1, AggressorSide::Buy, 3));
    source.update({{false, 200.1, 7}});
    tick();
    QTest::qWait(160);
    EXPECT_EQ(model->pulseSteps(), steps);
    show();
    timer->stop();
    tick();
    EXPECT_EQ(model->lastPulseEvents(), 0u); // no burst of what changed while hidden
    noFlashes();
    toggle()->click();
    EXPECT_FALSE(dock.findChild<QLabel*>("domPulseFooter")->isVisible());
    const auto off = model->pulseSteps();
    source.update({{true, 199.9, 6}, {false, 200.2, 1}});
    for (int i = 0; i < 5; ++i) tick();
    EXPECT_EQ(model->pulseSteps(), off);
    noFlashes();
    toggle()->click();
    tick();
    EXPECT_EQ(model->lastPulseEvents(), 0u);
    noFlashes();
    source.update({{true, 199.9, 9}});
    tick();
    EXPECT_DOUBLE_EQ(cell(1999, true).change, 3);
}

TEST_F(DomPulseDock, PulseTogglePersistsAndRestores) {
    ASSERT_TRUE(toggle()->isChecked());
    toggle()->click();
    {
        Source other;
        OrderBookDock reopened{nullptr, &other};
        EXPECT_FALSE(reopened.findChild<QToolButton*>("domPulse")->isChecked());
    }
    toggle()->click();
    Source other;
    OrderBookDock reopened{nullptr, &other};
    EXPECT_TRUE(reopened.findChild<QToolButton*>("domPulse")->isChecked());
}

TEST_F(DomPulseDock, FlashesPaintInTheirColours) {
    // Keep the distant fixture levels visible below the taller Lean plots.
    dock.resize(650, 850); QCoreApplication::processEvents();
    source.send(trade(200.1, AggressorSide::Buy, 3));
    source.update({{false, 200.1, 7}, {true, 199.9, 0}});
    tick();
    const QImage image = table->viewport()->grab().toImage();
    const auto pixel = [&](qint64 key, int col, double x, double y = 0.5) {
        const QRect cell = table->visualRect(model->index(rowAt(*model, key), col));
        return widgetPixel(image, cell.left() + int(cell.width() * x), cell.top() + int(cell.height() * y));
    };
    // Eaten ask row: a buyer's flash (up green at 25%, brief DOM-12) across the row, the price cell included.
    const QColor eaten = pixel(2001, DomModel::Price, 0.1);
    const QColor expected = DomBarDelegate::over(DomBarDelegate::eatenColor(false, 1), pixel(1990, DomModel::Price, 0.1));
    EXPECT_NEAR(eaten.red(), expected.red(), 2);
    EXPECT_NEAR(eaten.green(), expected.green(), 2);
    EXPECT_NEAR(eaten.blue(), expected.blue(), 2);
    EXPECT_EQ(DomBarDelegate::eatenColor(false, 1).rgb(), theme::positive().rgb()); // buyers: up
    EXPECT_EQ(DomBarDelegate::eatenColor(true, 1).rgb(), theme::negative().rgb());  // sellers: down
    EXPECT_EQ(DomBarDelegate::eatenColor(true, 1).alpha(), 64);
    // Pulled bid (5 of a visible 10): a grey dashed outline where the bar was, nothing inside.
    const QColor inside = pixel(1999, DomModel::Bid, 0.85);
    EXPECT_LT(std::abs(inside.blue() - inside.red()), 12);
    // Its top edge is dashed grey; the same pixels of an untouched row are plain background.
    const QRect cell = table->visualRect(model->index(rowAt(*model, 1999), DomModel::Bid));
    const QRect plain = table->visualRect(model->index(rowAt(*model, 1990), DomModel::Bid));
    ASSERT_TRUE(QRectF(QPointF(), image.deviceIndependentSize()).contains(plain));
    int dashes = 0;
    for (int x = cell.right() - 6; x > cell.right() - 60; --x) {
        const QColor c = widgetPixel(image, x, cell.top() + 2);
        dashes += c != widgetPixel(image, x, plain.top() + 2) && std::abs(c.red() - c.blue()) < 20 && c.red() > 90;
    }
    EXPECT_GT(dashes, 15);
    EXPECT_LT(dashes, 45);
    // Its "-5" tag sits at the cell's outer (left) edge in grey glyphs from the tag strip.
    int ink = 0;
    for (int x = cell.left() + 3; x < cell.left() + 30; ++x)
        for (int y = cell.top() + 4; y < cell.bottom() - 4; ++y) {
            const QColor c = widgetPixel(image, x, y);
            ink += c != widgetPixel(image, x, plain.top() + (y - cell.top())) && std::abs(c.red() - c.blue()) < 20;
        }
    EXPECT_GT(ink, 8);
}

TEST_F(DomPulseDock, BestTradeTagsKeepContrastThenFadeWithNoResidualBacking) {
    source.send(trade(200, AggressorSide::Sell, 2.5));
    source.send(trade(200.1, AggressorSide::Buy, 2.8));
    source.update({{true, 200, 7.5}, {false, 200.1, 7.2}});
    tick();
    QStyleOptionViewItem opt;
    opt.initFrom(table->viewport());
    opt.widget = table;
    opt.rect = QRect(0, 0, 120, 22);
    opt.font = table->font();
    opt.fontMetrics = QFontMetrics(opt.font);
    // Sample at 3x so even a thin face has fully covered pixels inside the digits.
    constexpr int scale = 3;
    const auto paint = [&](bool bid) {
        QImage image(opt.rect.size() * scale, QImage::Format_ARGB32_Premultiplied);
        image.setDevicePixelRatio(scale);
        image.fill(Qt::white);
        QPainter painter(&image);
        const int row = rowAt(*model, bid ? 2000 : 2001);
        table->itemDelegate()->paint(&painter, opt, model->index(row, bid ? DomModel::Bid : DomModel::Ask));
        painter.end();
        return image;
    };
    const auto expectColor = [](QColor actual, QColor expected) {
        EXPECT_NEAR(actual.red(), expected.red(), 2);
        EXPECT_NEAR(actual.green(), expected.green(), 2);
        EXPECT_NEAR(actual.blue(), expected.blue(), 2);
    };
    const QColor backing = DomBarDelegate::textBacking();
    std::array<QPoint, 2> ink;
    int previous = 0;
    for (int elapsed : {0, 600, 900, 1199, 1200}) {
        SCOPED_TRACE(elapsed);
        if (elapsed) tick(elapsed - previous);
        previous = elapsed;
        for (bool bid : {true, false}) {
            SCOPED_TRACE(bid);
            const int row = rowAt(*model, bid ? 2000 : 2001);
            ASSERT_TRUE(model->isBest(row, bid));
            const QString tag = bid ? "×2.5" : "×2.8";
            const double alpha = 1 - elapsed / 1200.0;
            EXPECT_DOUBLE_EQ(model->pulse(row, bid).eatenAlpha, alpha);
            if (alpha > 0) EXPECT_EQ(model->pulseTag(row, bid, true), tag);
            int advance = 0;
            for (QChar c : tag) advance += opt.fontMetrics.horizontalAdvance(c);
            const QImage image = paint(bid);
            const QColor fill = DomBarDelegate::bestFill(bid);
            const QColor under = widgetPixel(image, 2, 2);
            QColor shade = backing;
            shade.setAlphaF(std::min(1.0, 2 * alpha));
            expectColor(under, DomBarDelegate::over(shade, fill));
            EXPECT_EQ(widgetPixel(image, advance + 5, 2), fill); // just past the tag padding
            if (elapsed == 0) {
                double peak = 0;
                for (int x = 3 * scale; x < (3 + advance) * scale; ++x)
                    for (int y = 2 * scale; y < 20 * scale; ++y) {
                        const double contrast = DomBarDelegate::contrast(image.pixelColor(x, y), under);
                        if (contrast > peak) { peak = contrast; ink[bid] = QPoint(x, y); }
                    }
                EXPECT_GE(peak, DomBarDelegate::ReadingFloor);
            }
            QColor tradeInk = bid ? theme::negative() : theme::positive();
            tradeInk.setAlphaF(alpha);
            expectColor(image.pixelColor(ink[bid]), DomBarDelegate::over(tradeInk, under));
            if (elapsed == 1200) {
                for (int x = 2 * scale; x < (advance + 5) * scale; ++x)
                    for (int y = 2 * scale; y < 20 * scale; ++y)
                        ASSERT_EQ(image.pixelColor(x, y), fill);
            }
        }
    }
    // Ordinary best-row adds and pulls still paint directly on the bar.
    source.update({{true, 200, 9}, {false, 200.1, 6}});
    tick();
    ASSERT_GT(cell(2000, true).change, 0);
    ASSERT_LT(cell(2001, false).change, 0);
    for (bool bid : {true, false}) EXPECT_NE(widgetPixel(paint(bid), 2, 2), backing);
}

TEST_F(DomPulseDock, SizeTextWinsOverPulseMarks) {
    dock.resize(650, 700); QCoreApplication::processEvents();
    source.update({{false, 200.2, 10.1}}); // +6.1: the added segment reaches the ask cell's outer end
    for (int i = 0; i < 4; ++i) tick();     // fully grown, still bright
    const int row = rowAt(*model, 2002);
    ASSERT_GT(cell(2002, false).change, 0);
    ASSERT_GT(cell(2002, false).changeAlpha, 0.5);
    const QImage image = table->viewport()->grab().toImage();
    QStyleOptionViewItem opt;
    opt.rect = table->visualRect(model->index(row, DomModel::Ask));
    opt.font = table->font();
    opt.fontMetrics = QFontMetrics(opt.font);
    const QRect text = DomBarDelegate::sizeTextRect(opt, model->index(row, DomModel::Ask).data().toString());
    ASSERT_FALSE(text.isEmpty());
    // Above the digits, inside the text box: the dark backing, not the bright segment.
    EXPECT_EQ(widgetPixel(image, text.center().x(), text.top()), DomBarDelegate::textBacking());
    // Beside the box the segment still shows: the mark is kept, only the digits win.
    const QColor segment = widgetPixel(image, text.left() - 5, text.top());
    EXPECT_NE(segment, DomBarDelegate::textBacking());
    EXPECT_GT(segment.lightness(), 100);
    // An unflashed size of the same column has no backing.
    const QRect plain = DomBarDelegate::sizeTextRect(QStyleOptionViewItem([&] {
        QStyleOptionViewItem o(opt); o.rect = table->visualRect(model->index(rowAt(*model, 2001), DomModel::Ask)); return o; }()),
        model->index(rowAt(*model, 2001), DomModel::Ask).data().toString());
    EXPECT_NE(widgetPixel(image, plain.center().x(), plain.top()), DomBarDelegate::textBacking());
    const QString directory = qEnvironmentVariable("DOM_LEAN_SHOT_DIR"); // optional diagnostic artifact
    if (!directory.isEmpty()) EXPECT_TRUE(dock.grab().save(directory + "/dom-pulse-synthetic.png"));
}

TEST(DomPulse, InPlaceTagDigitsMatchTheLadderSizeText) {
    for (double v : {0.0, 0.00005, 0.0001, 0.000123, 0.0032, 0.4, 0.634, 1.0, 2.5, 2.8, 6.8, 13.6, 100.0, 999.4,
                     999.5, 1360.0, 12345.0, 999'500.0, 2.5e9, 7.1e12}) {
        char buffer[DomModel::PulseTagCapacity];
        const int n = DomModel::formatSize(buffer, DomModel::PulseTagCapacity, v);
        EXPECT_EQ(QString::fromLatin1(buffer, n), DomModel::sizeText(v)) << v;
    }
}

TEST(DomPulse, TagAlphabetCoversEverythingFormatSizeEmits) {
    const std::string alphabet = DomModel::TagAlphabet;
    std::vector<double> values{0, 1e-5, 0.0001, 7.1e12, -7.1e12, 9.99e14, 1e300, -2.5};
    for (double v = 1e-4; v < 1e18; v *= 1.37) values.push_back(v);
    for (double v : values) {
        char buffer[DomModel::PulseTagCapacity];
        const int n = DomModel::formatSize(buffer, DomModel::PulseTagCapacity - 1, v);
        ASSERT_GT(n + (v == 0 ? 1 : 0), 0) << v;
        for (int i = 0; i < n; ++i) EXPECT_NE(alphabet.find(buffer[i]), std::string::npos) << v << " '" << buffer[i] << "'";
    }
    for (char prefix : {'+', '-', '\xD7'}) EXPECT_NE(alphabet.find(prefix), std::string::npos);
}

TEST_F(DomPulseDock, ExponentTagsRenderEveryGlyph) {
    // Keep the distant fixture levels visible below the taller Lean plots.
    dock.resize(650, 850); QCoreApplication::processEvents();
    source.update({{true, 199.9, 7.1e15}}); // beyond 999t: the one exponent form
    for (int i = 0; i < 20; ++i) tick(); // the add fades
    source.update({{true, 199.9, 0}});
    tick();
    const int row = rowAt(*model, 1999);
    ASSERT_EQ(model->pulseTag(row, true, false), "-7.1e+03t");
    const QImage image = table->viewport()->grab().toImage();
    const QRect cell = table->visualRect(model->index(row, DomModel::Bid));
    const QRect plain = table->visualRect(model->index(rowAt(*model, 1990), DomModel::Bid));
    ASSERT_TRUE(QRectF(QPointF(), image.deviceIndependentSize()).contains(plain));
    const int expected = QFontMetrics(table->font()).horizontalAdvance(model->pulseTag(row, true, false));
    int right = -1;
    for (int x = cell.left() + 3; x < std::min(cell.right(), cell.left() + 3 + expected + 12); ++x)
        for (int y = cell.top() + 4; y < cell.bottom() - 4; ++y)
            if (widgetPixel(image, x, y) != widgetPixel(image, x, plain.top() + (y - cell.top()))) right = x;
    const int glyph = QFontMetrics(table->font()).horizontalAdvance(QLatin1Char('e'));
    // Inked to within half a glyph of the full text: a dropped character would end a glyph short.
    EXPECT_GT(right - (cell.left() + 3) + 1, expected - glyph / 2);
}

TEST_F(DomPulseDock, FreshFlashesAndTheirPaintAllocateNothingAfterWarmUp) {
    // The dock's own model and delegate, driven directly (the dock tick also refreshes labels).
    // Every frame changes four rows. Pulse frames classify them (fresh added, pulled and eaten
    // flashes with new tags each frame); plain frames paint the same book cycle with no pulse.
    QImage image(table->viewport()->size(), QImage::Format_ARGB32_Premultiplied);
    QPainter painter(&image);
    auto* delegate = table->itemDelegate();
    QStyleOptionViewItem option;
    option.initFrom(table->viewport());
    option.font = table->font();
    option.fontMetrics = QFontMetrics(option.font);
    option.widget = table;
    DomTradeWindow none;
    qint64 wall = QDateTime::currentMSecsSinceEpoch(), t = 100000;
    std::array<sb::Trade, 1> received{};
    std::vector<QModelIndex> cells;
    std::vector<QRect> rects;
    for (int r = rowAt(*model, 2004); r <= rowAt(*model, 1995); ++r)
        for (int c : {int(DomModel::Bid), int(DomModel::Price), int(DomModel::Ask)}) {
            cells.push_back(model->index(r, c));
            rects.push_back(table->visualRect(cells.back()));
            if (c != DomModel::Price) ASSERT_GT(rects.back().width(), 90); // room for a tag beside the size
        }
    struct Count { size_t news = 0, mallocs = 0; };
    std::array<Count, 2> paint{}; // [plain, pulse]
    Count model_{};
    size_t freshTags = 0;
    const auto frame = [&](int i, bool counted, bool pulse) {
        const double k = 1 + i % 4;
        source.update({{true, 200, 10 + k}, {true, 199.9, 5 - k}, {false, 200.1, 10 - k}, {false, 200.2, 4 + k}});
        flushEvents();
        received[0] = {200.1, 0.5, sb::Aggressor::Buy, t + 1};
        wall += 67;
        t += 67;
        gAllocations = 0;
        gMallocs = 0;
        gCounting = counted;
        model->publish(source.book, none, true, wall);
        if (pulse) model->pulseStep(t, received);
        model_.news += gAllocations;
        model_.mallocs += gMallocs;
        gAllocations = 0;
        gMallocs = 0;
        for (size_t c = 0; c < cells.size(); ++c) {
            option.rect = rects[c];
            delegate->paint(&painter, option, cells[c]);
        }
        gCounting = false;
        paint[pulse].news += gAllocations;
        paint[pulse].mallocs += gMallocs;
        if (pulse && counted)
            for (const auto& cell : cells)
                for (bool bid : {true, false})
                    freshTags += cell.column() == DomModel::Price && model->pulse(cell.row(), bid).changeAlpha == 1;
    };
    for (int i = 0; i < 64; ++i) frame(i, false, true);
    if (kMallocCounted) { // the instrument sees Qt's own string allocations
        gMallocs = 0;
        gCounting = true;
        const QString probe = QString::number(1.25);
        gCounting = false;
        ASSERT_GT(gMallocs.load(), 0u);
    } else {
        std::cout << "malloc hook unavailable on this platform: Qt allocations unchecked\n";
    }
    model_ = {};
    paint = {};
    for (int i = 64; i < 96; ++i) frame(i, true, true);
    EXPECT_GE(freshTags, 32u * 3); // three or more fresh flashes in each pulse frame
    model->resetPulse();
    for (int i = 96; i < 128; ++i) frame(i, false, false); // warm the plain path too
    for (int i = 128; i < 160; ++i) frame(i, true, false);
    EXPECT_EQ(model_.news, 0u);
    EXPECT_EQ(model_.mallocs, 0u);
    // Delegate painting allocates inside Qt's style code on every frame (OB0 path); the pulse's
    // fills, outlines and tags must add nothing to it.
    EXPECT_EQ(paint[1].news, paint[0].news);
    EXPECT_EQ(paint[1].mallocs, paint[0].mallocs);
    std::cout << "PULSE_ALLOC per 32 frames: plain paint news=" << paint[0].news << " mallocs=" << paint[0].mallocs
              << " · pulse paint news=" << paint[1].news << " mallocs=" << paint[1].mallocs << '\n';
}

// Opt-in measurement: sustained wall-clock 10,000 books + 10,000 trades/s,
// queued through the real dock slots, ~15 Hz model + QWidget raster painting.
TEST_F(DomDock, DISABLED_SustainedUpdateAndRasterPaintBenchmark) {
    const QString previousStyle = qApp->styleSheet();
    qApp->setStyleSheet(DarkTheme{}.stylesheet());
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    show();
    QImage image(dock.size(), QImage::Format_ARGB32_Premultiplied);
    std::vector<double> timings;
    QElapsedTimer elapsed;
    elapsed.start();
    int events = 0;
    qint64 nextFrame = 67;
    while (elapsed.elapsed() < 5000) {
        const int target = int(elapsed.elapsed() * 10);
        while (events < target) {
            source.send(trade(200 + (events % 20) * 0.1, events % 3 == 0 ? AggressorSide::Sell : AggressorSide::Buy));
            source.update({{true, 200, double(events % 1000 + 1)}, {false, 200.1, double(events % 997 + 1)}});
            ++events;
        }
        flushEvents(); // ingests every queued event; no model publication here
        if (elapsed.elapsed() >= nextFrame) {
            QElapsedTimer cost;
            cost.start();
            QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection);
            QPainter painter(&image);
            dock.render(&painter);
            painter.end();
            timings.push_back(cost.nsecsElapsed() / 1e6);
            nextFrame += 67;
        }
        QThread::msleep(1);
    }
    double total = 0;
    for (int r = 0; r < model->rowCount(); ++r) total += vol(*model, r, DomModel::Buys) + vol(*model, r, DomModel::Sells);
    EXPECT_EQ(total, DomTradeWindow::Capacity);
    std::sort(timings.begin(), timings.end());
    ASSERT_GT(timings.size(), 60u);
    std::cout << "DOM_BENCH platform=" << QGuiApplication::platformName().toStdString()
              << " events_per_kind=" << events << " duration_ms=" << elapsed.elapsed()
              << " frames=" << timings.size() << " update_plus_raster_paint_ms mean="
              << std::accumulate(timings.begin(), timings.end(), 0.0) / timings.size()
              << " p50=" << timings[timings.size()/2] << " p95=" << timings[timings.size()*95/100]
              << " max=" << timings.back() << '\n';
    qApp->setStyleSheet(previousStyle);
}

TEST_F(DomDock, LeanChartsUseFullWidthAndSeparateCaptionsAt320) {
    const QString previousStyle = qApp->styleSheet();
    qApp->setStyleSheet(DarkTheme{}.stylesheet());
    QFont app = dock.font();
    app.setPixelSize(10); // the GUI's 10 pt application font
    dock.setFont(app);
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    dock.resize(320, 700);
    show();
    QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection);
    QCoreApplication::processEvents();
    auto* lean = static_cast<LeanGaugeWidget*>(dock.findChild<QWidget*>("domLeanStrip"));
    ASSERT_TRUE(lean->isVisible());
    ASSERT_EQ(lean->width(), 312);
    EXPECT_EQ(lean->depthRect().width(), 312);
    EXPECT_EQ(lean->historyRect().width(), 312);
    EXPECT_GE(lean->depthRect().height(), 44);
    EXPECT_GE(lean->historyRect().height(), 44);
    EXPECT_GT(lean->historyRect().top() - lean->depthRect().bottom(), lean->fontMetrics().height());
    EXPECT_LT(lean->historyRect().bottom(), lean->height());
    EXPECT_LE(lean->height(), 200);
    // Aggregation and spread/state stay two lines, as on base.
    EXPECT_LT(dock.findChild<QLabel*>("domAggregation")->y(), dock.findChild<QLabel*>("domBookSummary")->y());
    const QString directory = qEnvironmentVariable("DOM_LEAN_SHOT_DIR"); // optional diagnostic artifact
    if (!directory.isEmpty()) EXPECT_TRUE(dock.grab().save(directory + "/dom-320-synthetic.png"));
    qApp->setStyleSheet(previousStyle);
}

TEST_F(DomDock, NarrowDockMovesSigmaAndFollowIntoTheMetaMenuAndMarksLeanHidden) {
    LearningMode learning;
    const QString previousStyle = qApp->styleSheet();
    qApp->setStyleSheet(DarkTheme{}.stylesheet());
    source.update({{true, 200, 1}, {true, 199.9, 2}, {false, 200.1, 1}});
    show();
    auto* lean = dock.findChild<QToolButton*>("domLean");
    auto* cumulative = dock.findChild<QToolButton*>("domCumulative");
    auto* follow = dock.findChild<QPushButton*>("domRecenter");
    ASSERT_TRUE(lean->isChecked());
    const QImage wideOn = lean->grab().toImage();
    EXPECT_FALSE(lean->property("hiddenByWidth").toBool());
    dock.resize(260, 600); // the default layout's width today (brief DOM-4)
    QCoreApplication::processEvents();
    QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection);
    QCoreApplication::processEvents();
    EXPECT_TRUE(cumulative->isHidden());
    EXPECT_TRUE(follow->isHidden());
    // The symbol keeps its whole name.
    auto* symbol = dock.findChild<QLabel*>("domSymbol");
    EXPECT_TRUE(symbol->isVisible());
    EXPECT_GE(symbol->width(), symbol->fontMetrics().horizontalAdvance(symbol->text()));
    // B-20: Lean on but hidden by the width says so and looks different from on-and-shown.
    EXPECT_TRUE(dock.findChild<QWidget*>("domLeanStrip")->isHidden());
    EXPECT_TRUE(lean->property("hiddenByWidth").toBool());
    EXPECT_TRUE(lean->toolTip().contains("on, hidden at this width")) << lean->toolTip().toStdString();
    EXPECT_NE(widgetPixel(lean->grab().toImage(), 3, lean->height() / 2), widgetPixel(wideOn, 3, lean->height() / 2));
    // Σ and Follow are in the meta row's menu while narrow.
    auto* menu = dock.findChild<QMenu*>("domGroupingMenu");
    emit menu->aboutToShow();
    auto* menuCumulative = dock.findChild<QAction*>("domMenuCumulative");
    auto* menuFollow = dock.findChild<QAction*>("domMenuFollow");
    ASSERT_NE(menuCumulative, nullptr);
    ASSERT_NE(menuFollow, nullptr);
    EXPECT_TRUE(menuFollow->isChecked());
    menuCumulative->trigger();
    EXPECT_TRUE(model->cumulative());
    EXPECT_TRUE(cumulative->isChecked()); // one state, persisted as before
    menuCumulative->trigger();
    EXPECT_FALSE(model->cumulative());
    menuFollow->trigger();
    EXPECT_FALSE(follow->isChecked());
    emit menu->aboutToShow();
    dock.findChild<QAction*>("domMenuFollow")->trigger();
    EXPECT_TRUE(follow->isChecked());
    dock.resize(320, 600);
    QCoreApplication::processEvents();
    EXPECT_FALSE(cumulative->isHidden());
    EXPECT_FALSE(follow->isHidden());
    EXPECT_FALSE(lean->property("hiddenByWidth").toBool());
    emit menu->aboutToShow();
    EXPECT_EQ(dock.findChild<QAction*>("domMenuCumulative"), nullptr);
    qApp->setStyleSheet(previousStyle);
}

TEST_F(DomDock, LeanTogglePersistsAndCollapsesAt180) {
    auto* toggle = dock.findChild<QToolButton*>("domLean");
    auto* strip = dock.findChild<QWidget*>("domLeanStrip");
    ASSERT_TRUE(toggle->isChecked());
    show(); EXPECT_TRUE(strip->isVisible()); EXPECT_EQ(strip->height(), strip->sizeHint().height());
    toggle->setChecked(false); EXPECT_TRUE(strip->isHidden());
    { OrderBookDock reopened(nullptr, &source); EXPECT_FALSE(reopened.findChild<QToolButton*>("domLean")->isChecked()); }
    toggle->setChecked(true);
    { OrderBookDock reopened(nullptr, &source); EXPECT_TRUE(reopened.findChild<QToolButton*>("domLean")->isChecked()); }
    dock.resize(180, 600); QCoreApplication::processEvents();
    EXPECT_EQ(dock.width(), 180); EXPECT_TRUE(strip->isHidden());
    const auto narrowSteps = dock.leanSteps(); QTest::qWait(90); EXPECT_EQ(dock.leanSteps(), narrowSteps);
    EXPECT_EQ(table->horizontalScrollBar()->maximum(), 0);
    for (const char* name : {"domLean", "domPulse", "domCumulative", "domRecenter"}) {
        auto* button = dock.findChild<QWidget*>(name);
        if (button->isHidden()) continue; // Σ and Follow are in the meta menu below 300 px
        EXPECT_GE(button->mapTo(&dock, QPoint()).x(), 0);
        EXPECT_LE(button->mapTo(&dock, QPoint(button->width(), 0)).x(), 180);
    }
    EXPECT_TRUE(dock.findChild<QLabel*>("domSymbol")->isVisible());
    dock.resize(650, 600); QCoreApplication::processEvents(); EXPECT_TRUE(strip->isVisible());
    for (const char* name : {"domLean", "domPulse", "domCumulative", "domRecenter"})
        EXPECT_TRUE(dock.findChild<QWidget*>(name)->styleSheet().isEmpty());
    EXPECT_GT(dock.findChild<QLabel*>("domSymbol")->parentWidget()->layout()->spacing(), 0);
}

TEST_F(DomDock, LeanDarkThemeLayoutAndOptionalSnapshots) {
    const QString previousStyle = qApp->styleSheet();
    qApp->setStyleSheet(DarkTheme{}.stylesheet());
    source.update({{true, 200, 3}, {false, 200, 1}, {true, 195, 5}, {false, 300, 50}});
    dock.resize(400, 600); show();
    auto* strip = dock.findChild<QWidget*>("domLeanStrip");
    EXPECT_TRUE(strip->isVisible()); EXPECT_EQ(dock.width(), 400);
    // Optional diagnostic artifacts stay outside the checkout's tracked sources.
    const QString directory = qEnvironmentVariable("DOM_LEAN_SHOT_DIR");
    if (!directory.isEmpty()) EXPECT_TRUE(dock.grab().save(directory + "/lean-wide-synthetic.png"));
    EXPECT_EQ(dock.leanGauge().state(), sentinel::book::LeanGauge::State::TwoSided);
    source.update({{true, 200.1, 7}}); flushEvents();
    QMetaObject::invokeMethod(dock.findChild<QTimer*>("domPublishTimer"), "timeout", Qt::DirectConnection);
    EXPECT_EQ(dock.leanGauge().state(), sentinel::book::LeanGauge::State::Crossed);
    if (!directory.isEmpty()) EXPECT_TRUE(dock.grab().save(directory + "/lean-crossed-synthetic.png"));
    dock.resize(180, 600); QCoreApplication::processEvents();
    EXPECT_EQ(dock.width(), 180); EXPECT_TRUE(strip->isHidden());
    EXPECT_EQ(table->horizontalScrollBar()->maximum(), 0);
    if (!directory.isEmpty()) EXPECT_TRUE(dock.grab().save(directory + "/lean-narrow-synthetic.png"));
    dock.resize(600, 600);
    source.update({{true, 200.1, 0}}); flushEvents();
    const QFont previousFont = qApp->font();
    QFont large = previousFont; large.setPixelSize(18); qApp->setFont(large);
    qApp->setStyleSheet(qApp->styleSheet()); // FontManager refreshes the stylesheet after changing the app font.
    QCoreApplication::processEvents();
    QMetaObject::invokeMethod(dock.findChild<QTimer*>("domPublishTimer"), "timeout", Qt::DirectConnection);
    EXPECT_EQ(strip->font().pixelSize(), 18);
    if (!directory.isEmpty()) EXPECT_TRUE(dock.grab().save(directory + "/lean-large-synthetic.png"));
    qApp->setFont(previousFont);
    qApp->setStyleSheet(previousStyle);
}

TEST_F(DomDock, LeanOnlyWorksOnExposedTicksAndResets) {
    source.update({{true, 199, 3}, {false, 201, 1}});
    flushEvents(); EXPECT_EQ(dock.leanSteps(), 0u);
    show(); ASSERT_GT(dock.leanSteps(), 0u);
    EXPECT_NEAR(dock.leanGauge().bands()[0].imbalance, .5, 1e-12);
    auto steps = dock.leanSteps();
    dock.findChild<QPushButton*>("domRecenter")->click();
    EXPECT_EQ(dock.leanSteps(), steps); // Recenter is not a Lean sample tick.
    source.update({{true, 199, 7}}); flushEvents(); EXPECT_EQ(dock.leanSteps(), steps);
    dock.hide(); QTest::qWait(100);
    QMetaObject::invokeMethod(dock.findChild<QTimer*>("domPublishTimer"), "timeout", Qt::DirectConnection);
    EXPECT_EQ(dock.leanSteps(), steps);
    EXPECT_EQ(dock.leanGauge().historySize(), 0u);
    show(); auto* toggle = dock.findChild<QToolButton*>("domLean"); toggle->setChecked(false);
    steps = dock.leanSteps(); QTest::qWait(100); EXPECT_EQ(dock.leanSteps(), steps);
    toggle->setChecked(true); QTest::qWait(90); EXPECT_GT(dock.leanSteps(), steps);
    dock.onSymbolChanged("ETH-USD"); EXPECT_EQ(dock.leanGauge().historySize(), 0u);
    dock.onSymbolChanged("BTC-USD"); QTest::qWait(90);
    source.book.clear(); emit source.liveOrderBookUpdated("BTC-USD", {}); flushEvents();
    EXPECT_EQ(dock.leanGauge().historySize(), 0u);
    QTest::qWait(90); EXPECT_EQ(dock.leanGauge().state(), sentinel::book::LeanGauge::State::Empty);
}

TEST_F(DomDock, LeanStatesItsQuoteUnitOnce) {
    EXPECT_TRUE(static_cast<LeanGaugeWidget*>(dock.findChild<QWidget*>("domLeanStrip"))->depthCaption().contains("USD"));
    dock.onSymbolChanged("ETH-BTC");
    EXPECT_TRUE(static_cast<LeanGaugeWidget*>(dock.findChild<QWidget*>("domLeanStrip"))->depthCaption().contains("BTC"));
}

TEST_F(DomDock, LeanIgnoresPinnedLadderAndUsesNativeTick) {
    source.update({{true, 199, 3}, {false, 201, 1}, {true, 195, 5}, {false, 300, 50}});
    show();
    QWheelEvent wheel(QPointF(20, 20), table->viewport()->mapToGlobal(QPoint(20, 20)),
                      QPoint(), QPoint(0, 120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(table->viewport(), &wheel);
    table->verticalScrollBar()->setValue(0);
    const auto steps = dock.leanSteps();
    source.update({{true, 195, 11}, {false, 300, 80}});
    flushEvents();
    QMetaObject::invokeMethod(dock.findChild<QTimer*>("domPublishTimer"), "timeout", Qt::DirectConnection);
    EXPECT_EQ(dock.leanSteps(), steps + 1);
    EXPECT_DOUBLE_EQ(dock.leanGauge().bands()[0].bid, 14);
    EXPECT_DOUBLE_EQ(dock.leanGauge().bands()[3].ask, 81);
    EXPECT_TRUE(dock.leanGauge().disagreement());
}

TEST(DomLean, ChangingDataAndPaintAllocateNothingAfterWarmup) {
    std::array<double, 401> bids{}, asks{};
    sentinel::book::LeanGauge gauge;
    LeanGaugeWidget widget(gauge); widget.resize(400, widget.sizeHint().height());
    const QFont originalFont = widget.font();
    for (int pixelSize : {0, 20}) {
        QFont selected = originalFont;
        if (pixelSize) selected.setPixelSize(pixelSize);
        widget.setFont(selected);
        QImage image(widget.size(), QImage::Format_ARGB32_Premultiplied);
        QPainter painter(&image);
        const auto frame = [&](int i) {
            bids[199] = 1 + i % 37; asks[201] = 1 + i % 11;
            bids[100] = 30; asks[300] = 40;
            gauge.update({bids, asks, 0, 1, 199, 201}, 0, i * 500);
            widget.paint(painter);
        };
        for (int i = 0; i < 300; ++i) frame(i);
        gAllocations = 0; gMallocs = 0; gCounting = true;
        for (int i = 300; i < 332; ++i) frame(i);
        gCounting = false;
        EXPECT_EQ(gAllocations, 0u); EXPECT_EQ(gMallocs, 0u);
        std::cout << "LEAN_ALLOC 32 changed frames: new=" << gAllocations << " malloc=" << gMallocs << '\n';
    }
    if (kMallocCounted) {
        gMallocs = 0; gCounting = true;
        QString probe(1000, QLatin1Char('x'));
        gCounting = false; EXPECT_GT(gMallocs, 0u); EXPECT_EQ(probe.size(), 1000);
    }
}

TEST(DomLean, InheritsLargeFontAndMarksCrossedValuesStale) {
    std::array<double, 401> bids{}, asks{};
    bids[199] = 3; asks[201] = 1; asks[300] = 10;
    sentinel::book::LeanGauge gauge;
    gauge.update({bids, asks, 0, 1, 199, 201}, 0, 0);
    QWidget parent;
    QFont large = parent.font(); large.setPixelSize(20); parent.setFont(large);
    LeanGaugeWidget widget(gauge, &parent); widget.resize(500, widget.sizeHint().height());
    widget.grab(); // Deliver the pending resize before painting the hidden child directly.
    EXPECT_EQ(widget.font(), parent.font());
    const auto render = [&] {
        QImage image(widget.size(), QImage::Format_ARGB32_Premultiplied); image.fill(Qt::black);
        QPainter painter(&image); widget.paint(painter); return image;
    };
    const QImage fresh = render();
    const QFontMetrics fm(large);
    const int left = 125 - fm.horizontalAdvance("-100%") - 4;
    int first = fm.height(), last = -1;
    for (int y = 0; y < fm.height(); ++y)
        for (int x = left; x < 125; ++x)
            if (fresh.pixelColor(x, y).lightness() > 150) { first = std::min(first, y); last = y; }
    EXPECT_GE(last - first + 1, fm.capHeight() - 2);
    EXPECT_GT(widget.height(), 78);
    gauge.update({bids, asks, 0, 1, 202, 201}, 0, 500);
    ASSERT_EQ(gauge.state(), sentinel::book::LeanGauge::State::Crossed);
    const QImage stale = render();
    const QRect status(2, widget.depthRect().top() - fm.height() - 3, 496, fm.height());
    EXPECT_NE(fresh.copy(status), stale.copy(status)); // stale must override near/far disagreement
    EXPECT_EQ(fresh.copy(0, 0, 500, status.top()), stale.copy(0, 0, 500, status.top()));
}

TEST(DomLean, NearBandsLeftFarBandsRightInTheDimTokenWithTheUnitOnce) {
    std::array<double, 401> bids{}, asks{};
    bids[199] = 3; asks[201] = 1; asks[230] = 10; // inside ±50 only: ±5 and ±15 lean bid, ±50 and ±100 ask
    sentinel::book::LeanGauge gauge;
    gauge.update({bids, asks, 0, 1, 199, 201}, 0, 0);
    ASSERT_GT(gauge.bands()[1].imbalance, 0);
    ASSERT_LT(gauge.bands()[2].imbalance, 0);
    LeanGaugeWidget widget(gauge);
    widget.setUnit("USD");
    EXPECT_EQ(widget.depthCaption(), QString::fromUtf8("Depth ±100 USD")); // the unit, once
    EXPECT_EQ(widget.caption(), QString::fromUtf8("Lean ±15 · 2m"));
    widget.resize(400, widget.sizeHint().height());
    QImage image(widget.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(QColor("#1E1E1E"));
    QPainter painter(&image); widget.paint(painter); painter.end();
    const QFontMetrics fm(widget.font());
    const int row = std::max(14, fm.height());
    const int label = fm.horizontalAdvance("±100") + 4;
    EXPECT_EQ(image.pixelColor(150 - 4, row + 5), DomBarDelegate::barColor(true, 1));
    EXPECT_EQ(image.pixelColor(250 + 4, row + 5), DomBarDelegate::barColor(false, 1));
    // Labels read in the dim text token, not the 3.6:1 disabled grey.
    int brightest = 0;
    for (int y = 0; y < row; ++y)
        for (int x = 2; x < label; ++x) brightest = std::max(brightest, image.pixelColor(x, y).lightness());
    EXPECT_GE(brightest, theme::text3().lightness() - 8);
    EXPECT_GE(DomBarDelegate::contrast(theme::text3(), QColor("#1E1E1E")), 4.5);
}

TEST(DomLean, HistoryUsesBothSidesOfZeroAtDockWidth) {
    std::array<double, 401> bids{}, asks{};
    sentinel::book::LeanGauge gauge;
    for (int k = 1; k <= 100; ++k) {
        bids[200 - k] = 1 + k % 4;
        asks[200 + k] = 1 + k % 3;
    }
    for (int i = 0; i <= 240; ++i) {
        const double swing = 35 * std::sin(i * .09) + 12 * std::sin(i * .43);
        bids[199] = 50 + swing;
        asks[201] = 50 - swing;
        gauge.update({bids, asks, 0, 1, 199, 201}, 0, i * 500);
    }
    LeanGaugeWidget widget(gauge);
    widget.setUnit("USD");
    QFont font = widget.font();
    font.setPixelSize(12);
    widget.setFont(font);
    widget.resize(360, widget.sizeHint().height());
    QImage image(widget.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(QColor("#090b0e"));
    QPainter painter(&image);
    widget.paint(painter);
    painter.end();
    const QRect history = widget.historyRect();
    int above = 0, below = 0;
    for (int y = history.top(); y <= history.bottom(); ++y)
        for (int x = 0; x < image.width(); ++x) {
            if (y < history.center().y() - 10 && image.pixelColor(x, y) == DomBarDelegate::barColor(true, 1)) ++above;
            if (y > history.center().y() + 10 && image.pixelColor(x, y) == DomBarDelegate::barColor(false, 1)) ++below;
        }
    EXPECT_GT(above, 30);
    EXPECT_GT(below, 30);
    const QString directory = qEnvironmentVariable("DOM_LEAN_SHOT_DIR");
    if (!directory.isEmpty()) EXPECT_TRUE(image.save(directory + "/lean-history-synthetic.png"));
}

TEST(DomLean, PaintMirrorsBidLeftAskRightAndDrawsHistory) {
    std::array<double, 401> bids{}, asks{};
    bids[199] = 3; asks[201] = 1; asks[220] = 10;
    sentinel::book::LeanGauge gauge;
    for (int i = 0; i < 241; ++i) gauge.update({bids, asks, 0, 1, 199, 201}, 0, i * 500);
    LeanGaugeWidget widget(gauge); widget.resize(400, widget.sizeHint().height());
    QImage image(widget.size(), QImage::Format_ARGB32_Premultiplied); image.fill(Qt::black);
    QPainter painter(&image); widget.paint(painter); painter.end();
    const QColor bid = DomBarDelegate::barColor(true, 1), ask = DomBarDelegate::barColor(false, 1);
    int brightDigits = 0;
    for (int y = 0; y < widget.fontMetrics().height(); ++y)
        for (int x = 40; x < 100; ++x) brightDigits += image.pixelColor(x, y).lightness() > 150;
    EXPECT_GT(brightDigits, 10);
    const auto countColour = [&](const QRect& area, const QColor& colour) {
        int count = 0;
        for (int y = area.top(); y <= area.bottom(); ++y)
            for (int x = area.left(); x <= area.right(); ++x) count += image.pixelColor(x, y) == colour;
        return count;
    };
    const QRect depth = widget.depthRect(), history = widget.historyRect();
    EXPECT_GT(countColour(depth.intersected(QRect(0, 0, 200, image.height())), bid), 100);
    EXPECT_EQ(countColour(depth.intersected(QRect(200, 0, 200, image.height())), bid), 0);
    EXPECT_GT(countColour(QRect(200, depth.top(), 200, 3), ask), 100);
    // The constant +50% trace belongs halfway from zero to the top across the full plot.
    EXPECT_GT(countColour(QRect(0, history.top() + history.height() / 4 - 1, 400, 3), bid), 370);
}

// ---- Row grouping (client side) ----
// Native 0.1 levels 199.9, 200.0, 200.9, 201.0 sit in $1 rows 199, 200, 200, 201:
// absolute bins [k, k+1), lower inclusive, never rounded across a boundary.
TEST(DomGroup, AbsoluteGridBinsVolumesCumulativeAndLabels) {
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 199.9, 1}, {true, 200.0, 2}, {true, 199.5, 4}, {false, 200.9, 8}, {false, 201.0, 16}, {false, 200.1, 32}});
    DomTradeWindow trades;
    trades.ingest(trade(200.05, AggressorSide::Buy));
    trades.ingest(trade(200.95, AggressorSide::Buy, 2));
    trades.ingest(trade(201.0, AggressorSide::Sell, 4));
    DomModel model;
    model.clear("BTC-USD");
    model.setGroup(10);
    model.publish(book, trades, true);
    ASSERT_EQ(model.group(), 10);
    EXPECT_DOUBLE_EQ(model.tick(), 1.0);
    const auto q = [&](qint64 key, int col) { return model.index(rowAt(model, key), col).data(DomModel::QuantityRole).toDouble(); };
    EXPECT_DOUBLE_EQ(q(199, DomModel::Bid), 5);  // 199.5 + 199.9
    EXPECT_DOUBLE_EQ(q(200, DomModel::Bid), 2);  // 200.0 opens row 200
    EXPECT_DOUBLE_EQ(q(200, DomModel::Ask), 40); // 200.1 + 200.9
    EXPECT_DOUBLE_EQ(q(201, DomModel::Ask), 16); // 201.0 opens row 201
    EXPECT_DOUBLE_EQ(q(200, DomModel::Buys), 3); // 200.05 and 200.95
    EXPECT_DOUBLE_EQ(q(201, DomModel::Sells), 4);
    EXPECT_DOUBLE_EQ(q(200, DomModel::Sells), 0);
    // Σ over grouped rows from the touch outward.
    const auto cum = [&](qint64 key, int col) { return model.index(rowAt(model, key), col).data(DomModel::CumulativeRole).toDouble(); };
    EXPECT_DOUBLE_EQ(cum(200, DomModel::Bid), 2);
    EXPECT_DOUBLE_EQ(cum(199, DomModel::Bid), 7);
    EXPECT_DOUBLE_EQ(cum(200, DomModel::Ask), 40);
    EXPECT_DOUBLE_EQ(cum(201, DomModel::Ask), 56);
    // The price column shows each row's lower edge at the row precision.
    EXPECT_EQ(model.index(rowAt(model, 200), DomModel::Price).data().toString(), "200");
    model.setGroup(25); // $2.5 rows: one decimal
    model.publish(book, trades, true);
    EXPECT_EQ(model.index(rowAt(model, 80), DomModel::Price).data().toString(), "200.0");
    EXPECT_DOUBLE_EQ(q(80, DomModel::Bid), 2);
    EXPECT_DOUBLE_EQ(q(79, DomModel::Bid), 5);
    // Best cells keep their filled marking in whichever row holds the touch.
    EXPECT_EQ(model.index(rowAt(model, 80), 0).data(DomModel::BestSideRole).toString(), "Bid / Ask");
}

TEST(DomGroup, PanningAnUnchangedBookKeepsTheBinsAndCostStaysNearTheView) {
    // Prices high enough that a $10 window does not touch zero (the window top is at least row 2000).
    LiveOrderBook book;
    book.initialize(19000, 21000, 0.1);
    for (int i = 1; i <= 300; ++i) apply(book, {{true, 20000 - i * 0.1, double(i)}, {false, 20000 + i * 0.1, double(i)}});
    DomModel model;
    DomTradeWindow trades;
    model.setGroup(10);
    model.publish(book, trades, true);
    const int touch = rowAt(model, 19999);
    model.setVisibleRows(touch - 20, touch + 20);
    model.publish(book, trades, false);
    std::vector<double> before;
    for (qint64 key = 19975; key <= 20025; ++key) before.push_back(model.index(rowAt(model, key), DomModel::Bid).data(DomModel::QuantityRole).toDouble()
                                                               + model.index(rowAt(model, key), DomModel::Ask).data(DomModel::QuantityRole).toDouble());
    model.setVisibleRows(touch - 16, touch + 24); // scroll four rows
    model.publish(book, trades, false);
    for (qint64 key = 19975; key <= 20025; ++key)
        EXPECT_DOUBLE_EQ(model.index(rowAt(model, key), DomModel::Bid).data(DomModel::QuantityRole).toDouble()
                         + model.index(rowAt(model, key), DomModel::Ask).data(DomModel::QuantityRole).toDouble(), before[size_t(key - 19975)]) << key;
    // $10 rows read the rows on screen plus a margin, not the 2,001-row window.
    model.setGroup(100);
    model.publish(book, trades, true);
    const int c = model.centerRow();
    model.setVisibleRows(c - 20, c + 20);
    model.publish(book, trades, true);
    EXPECT_LT(model.filledLast() - model.filledFirst() + 1, 200);
    EXPECT_LE(model.filledFirst(), c - 20 - 8);
    EXPECT_GE(model.filledLast(), c + 20 + 8);
    EXPECT_LE(model.lastGroupLevels(), qint64(model.filledLast() - model.filledFirst() + 1) * 100);
    EXPECT_LT(model.lastGroupLevels(), 20000);
}

TEST(DomGroup, PinnedLevelsAboveTheFilledRowsStillCountInTheSum) {
    LiveOrderBook book;
    book.initialize(0, 5000, 0.1);
    apply(book, {{true, 3000, 5}, {true, 2900, 3}, {true, 2000, 7}, {false, 3000.1, 1}});
    DomModel model;
    DomTradeWindow trades;
    model.setGroup(100);
    model.publish(book, trades, true);
    // Scroll 80 $10 rows below the touch: the filled rows no longer reach it.
    const int row = rowAt(model, 220);
    model.setVisibleRows(row - 10, row + 10);
    model.publish(book, trades, false);
    ASSERT_GT(rowAt(model, 300), -1);
    ASSERT_LT(rowAt(model, 300), model.filledFirst());
    EXPECT_DOUBLE_EQ(model.index(row, DomModel::Bid).data(DomModel::CumulativeRole).toDouble(), 8);
    EXPECT_DOUBLE_EQ(model.index(rowAt(model, 200), DomModel::Bid).data(DomModel::CumulativeRole).toDouble(), 15);
}

TEST(DomGroup, FarPinnedCumulativeCostIsBoundedOnEveryBookChange) {
    // A 1,000,001-slot band with every level resting: bids below 50,000, asks above.
    LiveOrderBook book;
    book.initialize(0, 100000, 0.1);
    std::vector<BookLevelUpdate> levels;
    for (int i = 1; i <= 499'990; ++i) levels.push_back({true, 50000 - i * 0.1, 1.0});
    for (int i = 1; i <= 499'990; ++i) levels.push_back({false, 50000 + i * 0.1, 1.0});
    levels.push_back({true, 50000, 1.0});
    book.applyUpdates(levels, std::chrono::system_clock::now(), nullptr);
    DomModel model;
    DomTradeWindow trades;
    model.setGroup(1000); // $100 rows
    model.publish(book, trades, true);
    // Pinned on $5,000: about 420,000 native levels between the filled rows and the touch.
    const int row = rowAt(model, 50);
    ASSERT_GE(row, 0);
    model.setVisibleRows(row - 10, row + 10);
    model.publish(book, trades, false);
    ASSERT_LT(model.filledFirst(), row);
    const auto expected = [&](int r) { // bids at or above the row's lower edge: (50000 - edge) / 0.1 + 1
        const double edge = double(model.index(r, 0).data(DomModel::BucketRole).toLongLong()) * 100;
        return std::round((50000 - edge) / 0.1) + 1;
    };
    EXPECT_DOUBLE_EQ(model.index(row, DomModel::Bid).data(DomModel::CumulativeRole).toDouble(), expected(row));
    qint64 worst = 0;
    QElapsedTimer cost;
    qint64 worstNs = 0;
    for (int i = 0; i < 20; ++i) {
        apply(book, {{true, 49999.9 - i * 0.1, 2.0 + i}}); // a change near the touch, every publication
        cost.start();
        model.publish(book, trades, false);
        worstNs = std::max(worstNs, cost.nsecsElapsed());
        worst = std::max(worst, model.lastDepthSteps());
    }
    EXPECT_DOUBLE_EQ(model.index(row, DomModel::Bid).data(DomModel::CumulativeRole).toDouble(),
                     expected(row) + 20 * 1.0 + (19 * 20) / 2.0); // the 20 changes each added 1 + i
    EXPECT_GT(worst, 0);
    EXPECT_LT(worst, 8000) << "edges plus one read per 64-slot block, never the 420,000 levels";
    std::cout << "DOM_FAR_PINNED depthReads_max=" << worst << " publish_us_max=" << worstNs / 1000.0 << '\n';
}

TEST(DomGroup, CoarseLinkedRowsStayBoundedAndExact) {
    // $250 rows on a 0.1 book (2,500 levels a row), every level resting.
    LiveOrderBook book;
    book.initialize(0, 100000, 0.1);
    std::vector<BookLevelUpdate> levels;
    for (int i = 0; i <= 499'990; ++i) levels.push_back({true, 50000 - i * 0.1, 1.0});
    for (int i = 1; i <= 499'990; ++i) levels.push_back({false, 50000 + i * 0.1, 1.0});
    book.applyUpdates(levels, std::chrono::system_clock::now(), nullptr);
    DomModel model;
    model.setGroup(2500);
    model.publish(book, {}, true);
    ASSERT_EQ(model.group(), 2500);
    const int c = model.centerRow();
    model.setVisibleRows(c - 20, c + 20);
    QElapsedTimer cost;
    cost.start();
    model.publish(book, {}, true);
    const qint64 ns = cost.nsecsElapsed();
    // Row 199 ($49,750..$50,000): 2,500 bids; row 200 holds the bid at 50,000 and 2,499 asks.
    const auto q = [&](qint64 key, int col) { return model.index(rowAt(model, key), col).data(DomModel::QuantityRole).toDouble(); };
    EXPECT_DOUBLE_EQ(q(199, DomModel::Bid), 2500);
    EXPECT_DOUBLE_EQ(q(200, DomModel::Bid), 1);
    EXPECT_DOUBLE_EQ(q(200, DomModel::Ask), 2499);
    EXPECT_EQ(model.index(rowAt(model, 200), DomModel::Price).data().toString(), "50000");
    const int rows = model.filledLast() - model.filledFirst() + 1;
    EXPECT_LE(rows, 41 + 2 * DomModel::GroupMarginRows);
    // Per row: two partial edge blocks plus one read per 64-level block, never 2,500 levels.
    EXPECT_LT(model.lastGroupLevels(), qint64(rows) * (2 * 64 + 2500 / 64 + 2));
    std::cout << "DOM_COARSE_LINK rows=" << rows << " levels=" << model.lastGroupLevels() << " (direct: "
              << qint64(rows) * 2500 << ") publish_us=" << ns / 1000.0 << '\n';
}

TEST(DomGroup, AGroupCoarserThanTheBandShowsTheWholeBookInOneRow) {
    LiveOrderBook book;
    book.initialize(0, 100000, 0.1);
    apply(book, {{true, 50000, 2}, {true, 100, 3}, {false, 50000.1, 5}, {false, 99000, 7}});
    DomModel model;
    model.setGroup(2'000'000'000); // $200,000,000 rows on a 1,000,001-level band
    model.publish(book, {}, true);
    ASSERT_EQ(model.group(), 1'000'001) << "never coarser than the band: the same whole book";
    EXPECT_FALSE(model.needsRepublish(QDateTime::currentMSecsSinceEpoch())) << "a bounded request settles";
    const int row = rowAt(model, 0);
    ASSERT_GE(row, 0);
    EXPECT_DOUBLE_EQ(model.index(row, DomModel::Bid).data(DomModel::QuantityRole).toDouble(), 5);
    EXPECT_DOUBLE_EQ(model.index(row, DomModel::Ask).data(DomModel::QuantityRole).toDouble(), 12);
    EXPECT_EQ(model.index(row, 0).data(DomModel::BestSideRole).toString(), "Bid / Ask");
    EXPECT_LT(model.lastGroupLevels(), 100000) << "block sums, not 1,000,001 levels a row";
}

TEST(DomGroup, RegroupsPinsAndTickChangesNeverDriftTheWindowPastTheBand) {
    // A low-priced book (the window top is clamped up at coarse rows): alternating $100 and
    // native rows with pinned anchors, viewport moves, a server tick change and Pulse steps.
    PulseRig rig;
    const auto limit = [&] {
        const int64_t g = rig.model.group();
        return dom::floorDiv(int64_t(rig.book.getBids().size()) - 1, g) + DomModel::Rows;
    };
    rig.step();
    std::vector<qint64> fineTops;
    for (int i = 0; i < 16; ++i) {
        rig.model.setGroup(i % 2 ? 1000 : 1);
        const int c = rig.model.centerRow();
        rig.model.setVisibleRows(std::clamp(c - 40 + 13 * i, 0, DomModel::Rows - 41), std::clamp(c + 13 * i, 40, DomModel::Rows - 1));
        if (i == 8) { // the server tick changes
            rig.book.initialize(0, 400, 0.05);
            apply(rig.book, {{true, 200, 10}, {true, 199.95, 4}, {false, 200.05, 10}, {false, 200.1, 4}});
        }
        rig.step({}, false);
        const qint64 top = rig.model.index(0, 0).data(DomModel::BucketRole).toLongLong();
        EXPECT_LE(top, limit()) << i;
        EXPECT_GE(top, DomModel::Rows - 1) << i;
        EXPECT_EQ(rig.model.lastPulseEvents(), 0u) << i; // each new grid is a fresh baseline
        if (i % 2 == 0) fineTops.push_back(top);
    }
    // No growth across regroups: the last native-row top is no higher than the band allows.
    EXPECT_LE(fineTops.back(), qint64(rig.book.getBids().size()) - 1 + DomModel::Rows);
    rig.step({}, false); // Pulse keeps classifying on the final grid
    EXPECT_GE(rig.model.pulseSteps(), 18);
}

TEST(DomGroup, ServerTickChangeKeepsTheMiddleVisiblePrice) {
    LiveOrderBook book;
    book.initialize(19000, 21000, 0.1);
    apply(book, {{true, 20000, 1}, {false, 20000.1, 1}});
    DomModel model;
    model.publish(book, {}, true);
    const int center = model.centerRow();
    model.setVisibleRows(center + 100, center + 140); // pinned 120 ticks below the touch
    model.publish(book, {}, false);
    const int middle = center + 120;
    const double before = model.index(middle, 0).data(DomModel::BucketRole).toLongLong() * model.tick();
    book.initialize(19000, 21000, 0.05); // the server tick changes
    apply(book, {{true, 20000, 1}, {false, 20000.05, 1}});
    model.publish(book, {}, false);
    ASSERT_DOUBLE_EQ(model.tick(), 0.05);
    const double after = model.index(middle, 0).data(DomModel::BucketRole).toLongLong() * model.tick();
    EXPECT_NEAR(after, before, 1e-6) << "the middle visible row keeps its price";
}

// Opt-in measurement: LiveOrderBook::applyUpdates cost per level change (block flagging included).
TEST(DomGroup, DISABLED_BookUpdateCostBenchmark) {
    LiveOrderBook book;
    book.initialize(0, 100000, 0.1);
    std::vector<BookLevelUpdate> updates;
    uint32_t x = 12345;
    for (int i = 0; i < 2'000'000; ++i) {
        x = x * 1664525u + 1013904223u;
        updates.push_back({(x >> 31) != 0, 40000 + (x % 200000) * 0.1, double(1 + (x >> 8) % 50)});
    }
    double best = 1e18;
    for (int round = 0; round < 5; ++round) {
        QElapsedTimer t;
        t.start();
        for (size_t i = 0; i < updates.size(); i += 50)
            book.applyUpdates(std::span(updates.data() + i, 50), std::chrono::system_clock::now(), nullptr);
        best = std::min(best, double(t.nsecsElapsed()) / updates.size());
    }
    std::cout << "BOOK_UPDATE_NS_PER_LEVEL best_of_5=" << best << '\n';
}

TEST(DomGroup, ChoicesAreTheHeatmapPresetsThatAreWholeMultiples) {
    const auto list = [](const dom::GroupChoices& c) { return std::vector<int64_t>(c.list().begin(), c.list().end()); };
    EXPECT_EQ(list(dom::groupChoices(0.1, 110000)), (std::vector<int64_t>{1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000}));
    EXPECT_EQ(list(dom::groupChoices(0.1, 200)), (std::vector<int64_t>{1, 2, 5, 10, 20})); // 1% of the mid
    EXPECT_EQ(list(dom::groupChoices(0.3, 1000)), (std::vector<int64_t>{1}));
    EXPECT_EQ(list(dom::groupChoices(0.01, 4000)), (std::vector<int64_t>{1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000}));
    const auto choices = dom::groupChoices(0.1, 110000);
    // Heatmap ticks arrive as integer price units at the heatmap's price scale (100: cents).
    const auto link = [&](int64_t units, double scale, double native) { return dom::linkGroup(units, scale, native, choices); };
    EXPECT_EQ(link(100, 100, 0.1).group, 10);
    EXPECT_TRUE(link(100, 100, 0.1).exact);
    EXPECT_EQ(link(15, 100, 0.1).group, 2); // not a whole multiple: nearest
    EXPECT_FALSE(link(15, 100, 0.1).exact);
    EXPECT_EQ(link(15, 100, 0.1).fallback, dom::LinkGroup::Fallback::NotMultiple);
    // Link follows any whole multiple exactly, beyond the menu's list and caps (owner 2026-10-25).
    EXPECT_EQ(link(30, 100, 0.1).group, 3);
    EXPECT_TRUE(link(30, 100, 0.1).exact);
    EXPECT_EQ(link(25'000, 100, 0.1).group, 2500); // $250
    EXPECT_EQ(link(20'000'000'000, 100, 0.1).group, 2'000'000'000); // $200,000,000 (the dock bounds it by the band)
    EXPECT_TRUE(link(20'000'000'000, 100, 0.1).exact);
    // Integer test, not a double quotient: 250000 / 0.00001 is 24999999999.999996 in binary64.
    EXPECT_EQ(link(25'000'000'000, 1e5, 0.00001).group, 25'000'000'000);
    EXPECT_TRUE(link(25'000'000'000, 1e5, 0.00001).exact);
    EXPECT_EQ(link(250'000'000'000, 1e6, 0.00001).group, 25'000'000'000); // the same tick at another scale
    // 250000.000001 next to it is a genuine non-multiple of 0.00001.
    EXPECT_EQ(link(250'000'000'001, 1e6, 0.00001).fallback, dom::LinkGroup::Fallback::NotMultiple);
    // Ordinary server ticks are exact decimals.
    EXPECT_EQ(link(1, 100, 0.01).group, 1);
    EXPECT_EQ(link(1, 100'000, 0.00001).group, 1);
    EXPECT_EQ(link(100, 100'000'000, 1e-8).group, 100);
    EXPECT_TRUE(link(100, 100'000'000, 1e-8).exact);
    EXPECT_EQ(link(100, 1e9, 1e-9).group, 100); // the largest price scale
    // Outside Link's input space: Unsupported, never exact, no overflow (checked arithmetic).
    const auto unsupported = [&](int64_t units, double scale, double native) {
        const auto r = link(units, scale, native);
        return !r.exact && r.fallback == dom::LinkGroup::Fallback::Unsupported;
    };
    EXPECT_TRUE(unsupported(25'000, 100, 1.0000000001)); // not a decimal of at most 9 digits
    EXPECT_TRUE(unsupported(100, 1'000'000'000'001.0, 1e-9)); // coprime scale above 1e9
    EXPECT_TRUE(unsupported(10'000'000'000, 1e10, 0.1)); // integer scale, but above 1e9
    EXPECT_TRUE(unsupported(100, 100.5, 0.1)); // not an integer scale
    EXPECT_TRUE(unsupported(std::numeric_limits<int64_t>::max() / 2, 1, 0.00001)); // units overflow on the common scale
    EXPECT_EQ(link(0, 100, 0.1).fallback, dom::LinkGroup::Fallback::NoTick);
}

TEST(DomGroup, AutoPicksTheSmallestFilledSizeOnScriptedBooks) {
    const auto choices = dom::groupChoices(0.1, 110000);
    std::vector<double> bids(20000), asks(20000);
    const auto target = [&](std::ptrdiff_t bidTop, std::ptrdiff_t askTop) {
        return dom::AutoGroupRule::target({bids, asks, 1'000'000, bidTop, askTop}, choices);
    };
    // Thick: every native level on both sides.
    for (int i = 0; i < 2000; ++i) { bids[10000 - i] = 1; asks[10001 + i] = 1; }
    EXPECT_EQ(target(10000, 10001), 1);
    // Thin: a level every 0.5 -> $0.5 rows are the first that are 60% full.
    std::fill(bids.begin(), bids.end(), 0); std::fill(asks.begin(), asks.end(), 0);
    for (int i = 0; i < 2000; i += 5) { bids[10000 - i] = 1; asks[10000 + i] = 1; }
    EXPECT_EQ(target(10000, 10000), 5);
    // Per side: thick bids, asks every $1 -> the asks decide ($1).
    for (int i = 0; i < 2000; ++i) bids[10000 - i] = 1;
    std::fill(asks.begin(), asks.end(), 0);
    for (int i = 0; i < 4000; i += 10) asks[10001 + i] = 1;
    EXPECT_EQ(target(10000, 10001), 10);
    // One-sided: only the present side counts.
    EXPECT_EQ(target(10000, -1), 1);
    // Exactly 12 of 20 rows is enough; 11 is not.
    std::fill(bids.begin(), bids.end(), 0);
    for (int j = 0; j < 12; ++j) bids[10000 - j] = 1;
    EXPECT_EQ(dom::AutoGroupRule::filledRows({bids, asks, 1'000'000, 10000, -1}, true, 1), 12);
    EXPECT_EQ(target(10000, -1), 1);
    bids[10000 - 11] = 0;
    EXPECT_GT(target(10000, -1), 1);
    // Hysteresis: 13 of every 20 levels (65%). From $0.2 rows the native size needs 14 (70%).
    std::fill(bids.begin(), bids.end(), 0);
    for (int j = 0; j < 2000; ++j) bids[10000 - j] = j % 20 < 13 ? 1 : 0;
    EXPECT_EQ(dom::AutoGroupRule::target({bids, asks, 1'000'000, 10000, -1}, choices, 1), 1);
    EXPECT_EQ(dom::AutoGroupRule::target({bids, asks, 1'000'000, 10000, -1}, choices, 2), 2);
    bids[10000 - 13] = 1;
    EXPECT_EQ(dom::AutoGroupRule::target({bids, asks, 1'000'000, 10000, -1}, choices, 2), 1);
    // Nothing anywhere near: the coarsest; an empty book has no target.
    std::fill(bids.begin(), bids.end(), 0);
    bids[100] = 1;
    EXPECT_EQ(target(100, -1), 1000);
    EXPECT_EQ(target(-1, -1), 0);
}

TEST(DomGroup, HoldStopsFlipFlopAndAppliesASteadyChange) {
    dom::GroupHold hold;
    EXPECT_EQ(hold.step(5, 0), 5); // first target at once
    for (qint64 t = 300; t <= 10000; t += 300) EXPECT_EQ(hold.step((t / 300) % 2 ? 10 : 5, t), 5) << t;
    EXPECT_EQ(hold.changes(), 0u);
    EXPECT_EQ(hold.step(5, 10100), 5);
    EXPECT_EQ(hold.step(10, 20000), 5);
    EXPECT_EQ(hold.step(10, 20000 + dom::GroupHold::HoldMs - 1), 5);
    EXPECT_EQ(hold.step(10, 20000 + dom::GroupHold::HoldMs), 10);
    EXPECT_EQ(hold.changes(), 1u);
    EXPECT_EQ(hold.step(0, 30000), 10); // no evidence keeps the size
}

TEST(DomGroup, GroupingChangeKeepsThePinnedPriceAndRebaselinesPulse) {
    PulseRig rig;
    rig.book.initialize(19000, 21000, 0.1); // a $1 window must not reach zero
    // Every level from 19990 to 20010 rests, with sizes that differ level to level.
    for (int i = 0; i < 100; ++i)
        apply(rig.book, {{true, 20000 - i * 0.1, 1.0 + i % 3}, {false, 20000.1 + i * 0.1, 1.0 + i % 4}});
    rig.step();
    const int center = rig.model.centerRow();
    rig.model.setVisibleRows(center - 40, center + 40); // pinned on the touch
    rig.step({}, false);
    const int middle = center;
    const double before = rig.model.index(middle, 0).data(DomModel::BucketRole).toLongLong() * rig.model.tick();
    // $0.2 rows: the grouped rows overlap the native prices, so a classifier fed them as
    // if nothing changed would see different sizes at the same prices.
    rig.model.setGroup(2);
    ASSERT_TRUE(rig.model.needsRepublish(rig.wall + 67));
    rig.step({}, false);
    ASSERT_EQ(rig.model.group(), 2);
    EXPECT_EQ(rig.model.lastPulseEvents(), 0u) << "a new grid is a fresh baseline";
    const double after = rig.model.index(middle, 0).data(DomModel::BucketRole).toLongLong() * rig.model.tick();
    EXPECT_LE(after, before + 1e-9);
    EXPECT_GT(after, before - 0.2 - 1e-9); // the same price, now its row's lower edge
    rig.model.setGroup(10);
    rig.step({}, false);
    EXPECT_EQ(rig.model.lastPulseEvents(), 0u);
    const double ten = rig.model.index(middle, 0).data(DomModel::BucketRole).toLongLong() * rig.model.tick();
    EXPECT_LE(ten, before + 1e-9);
    EXPECT_GT(ten, before - 1.0);
    EXPECT_EQ(rig.model.lastPulseEvents(), 0u) << "a new grid is a fresh baseline";
    rig.step({}, false);
    EXPECT_EQ(rig.model.lastPulseEvents(), 0u);
    apply(rig.book, {{true, 19999.8, 9}}); // a real change on the grouped rows still classifies
    rig.step({}, false);
    EXPECT_EQ(rig.model.lastPulseEvents(), 1u);
}

TEST(DomGroup, HeaderSpreadIsTheNativeSpreadUnderGrouping) {
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 4}, {false, 200.1, 7}});
    DomModel model;
    model.clear("BTC-USD");
    model.setGroup(100);
    model.publish(book, {}, true);
    EXPECT_TRUE(model.summary().contains("Bid 200.0 · Ask 200.1 · Bucketed spread 0.1 USD")) << model.summary().toStdString();
    EXPECT_EQ(model.summary(DomModel::Summary::Spread), "Spread 0.1 USD");
    EXPECT_TRUE(model.aggregation(true).startsWith("Rows 10 USD · tick 0.1")) << model.aggregation(true).toStdString();
}

TEST(DomGroup, GroupedPublishAndStepAllocateNothingAfterWarmUp) {
    PulseRig rig;
    std::array<sb::Trade, 1> received{};
    std::vector<std::pair<uint32_t, double>> topBids, topAsks;
    topBids.reserve(1); topAsks.reserve(1);
    dom::GroupHold hold;
    int64_t group = 10;
    const auto cycle = [&](int i) {
        const auto top = rig.book.captureDenseNonZero(topBids, topAsks, 1);
        const auto choices = dom::groupChoices(top.tickSize, 200);
        const dom::AutoBook view{rig.book.getBids(), rig.book.getAsks(), 0,
            topBids.empty() ? -1 : std::ptrdiff_t(topBids.front().first), topAsks.empty() ? -1 : std::ptrdiff_t(topAsks.front().first)};
        (void)hold.step(dom::AutoGroupRule::target(view, choices), rig.t);
        rig.model.setGroup(i % 9 == 0 ? (group = group == 10 ? 20 : 10) : group);
        received[0] = rig.received(200.1, 0.5, sb::Aggressor::Buy);
        rig.step(std::span(received.data(), 1), i % 7 != 0);
        (void)rig.model.needsRepublish(rig.wall);
    };
    const int c = rig.model.centerRow();
    rig.model.setVisibleRows(c - 20, c + 20);
    for (int i = 0; i < 60; ++i) cycle(i);
    std::vector<std::array<BookLevelUpdate, 2>> changes;
    for (int i = 0; i < 60; ++i) changes.push_back({BookLevelUpdate{false, 200.1, 10.0 - i % 3}, BookLevelUpdate{true, 199.9, 4.0 + i % 5}});
    size_t news = 0, mallocs = 0;
    for (int i = 0; i < 60; ++i) {
        rig.book.applyUpdates(std::span(changes[i]), std::chrono::system_clock::now(), nullptr);
        gAllocations = 0; gMallocs = 0; gCounting = true;
        cycle(i);
        gCounting = false;
        news += gAllocations; mallocs += gMallocs;
    }
    EXPECT_EQ(news, 0u);
    EXPECT_EQ(mallocs, 0u);
}

TEST_F(DomDock, GroupingMenuFixedPersistsAndLinkFollowsTheHeatmapTick) {
    LearningMode learning;
    qint64 clock = 1000;
    dock.setPulseClock([&] { return clock; });
    source.update({{true, 200, 1}, {true, 199.9, 2}, {false, 200.1, 1}});
    show();
    auto* timer = dock.findChild<QTimer*>("domPublishTimer");
    timer->stop();
    const auto tick = [&](qint64 ms = 67) { flushEvents(); clock += ms; QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection); };
    auto* button = dock.findChild<QToolButton*>("domGrouping");
    ASSERT_NE(button, nullptr);
    auto* menu = dock.findChild<QMenu*>("domGroupingMenu");
    emit menu->aboutToShow();
    QAction* dollar = nullptr;
    for (QAction* a : menu->actions()) if (a->text() == "1") dollar = a;
    ASSERT_NE(dollar, nullptr);
    dollar->trigger();
    tick();
    EXPECT_EQ(dock.grouping(), OrderBookDock::Grouping::Fixed);
    EXPECT_EQ(model->group(), 10);
    EXPECT_EQ(button->text(), "Fixed ▾");
    EXPECT_TRUE(dock.findChild<QLabel*>("domAggregation")->text().startsWith("Rows 1 USD"));
    {
        Source other;
        OrderBookDock reopened{nullptr, &other};
        EXPECT_EQ(reopened.grouping(), OrderBookDock::Grouping::Fixed);
        EXPECT_DOUBLE_EQ(reopened.fixedGroupTick(), 1.0);
    }
    dock.setGrouping(OrderBookDock::Grouping::Link);
    dock.setHeatmapTick(100, 100); // $1 in cents
    tick();
    EXPECT_EQ(model->group(), 10);
    dock.setHeatmapTick(200, 100); // a locked heatmap tick applies at once
    tick();
    EXPECT_EQ(model->group(), 20);
    EXPECT_EQ(button->text(), "Link ▾");
    EXPECT_TRUE(dock.findChild<QLabel*>("domAggregation")->text().startsWith("Rows 2 USD"));
    EXPECT_FALSE(button->toolTip().contains("Row size 2")) << button->toolTip().toStdString(); // said once, by the label
    dock.setHeatmapTick(50, 100); // finer Manual ticks also apply immediately
    tick();
    EXPECT_EQ(model->group(), 5);
    dock.setHeatmapTick(25'000, 100); // $250: 2,500 levels, inside the 5,001-level band: exact
    tick();
    EXPECT_EQ(model->group(), 2500);
    EXPECT_TRUE(button->toolTip().contains("Linked to the heatmap tick.")) << button->toolTip().toStdString();
    dock.setHeatmapTick(20'000'000'000, 100); // $200,000,000: coarser than the whole book
    tick();
    EXPECT_EQ(model->group(), 5001);
    EXPECT_TRUE(button->toolTip().contains("coarser than the whole book (5001 server ticks): one row"))
        << button->toolTip().toStdString();
    EXPECT_FALSE(button->toolTip().contains("not a whole multiple"));
    dock.setHeatmapTick(15, 100); // not a whole multiple (heatmap layer off): nearest, said in the tooltip
    tick();
    EXPECT_EQ(model->group(), 2);
    EXPECT_TRUE(button->toolTip().contains("not a whole multiple")) << button->toolTip().toStdString();
    EXPECT_TRUE(button->toolTip().contains("0.15"));
    dock.setHeatmapTick(16, 100); // the same fallback size: the tooltip names the new tick
    tick();
    EXPECT_EQ(model->group(), 2);
    EXPECT_TRUE(button->toolTip().contains("0.16")) << button->toolTip().toStdString();
    dock.setGrouping(OrderBookDock::Grouping::Auto);
    tick();
    EXPECT_EQ(dock.grouping(), OrderBookDock::Grouping::Auto);
    EXPECT_EQ(button->text(), "Auto ▾");
}

TEST_F(DomDock, QuietGroupingKeepsEveryLinkFallbackState) {
    auto& help = TooltipHelp::instance();
    help.setExplanatory(false);
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    show();
    auto* timer = dock.findChild<QTimer*>("domPublishTimer");
    timer->stop();
    auto* button = dock.findChild<QToolButton*>("domGrouping");
    const QString suffix = "\nClick to choose Auto, Link to heatmap, or a fixed size; "
                           "the row size is shown beside. The spread is the server's, whatever the row size.";
    const auto check = [&](const QString& shortForm, const QString& longForm) {
        flushEvents();
        QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection);
        EXPECT_EQ(button->toolTip(), shortForm);
        EXPECT_FALSE(button->toolTip().contains('\n'));
        help.setExplanatory(true);
        EXPECT_EQ(button->toolTip().toUtf8(), ("Row grouping. " + longForm + suffix).toUtf8());
        help.setExplanatory(false);
        EXPECT_EQ(button->toolTip(), shortForm);
    };
    check("Row grouping", "Fixed.");
    dock.setGrouping(OrderBookDock::Grouping::Link);
    dock.setHeatmapTick(0, 100);
    check("Row grouping · Linked: no heatmap tick yet",
          "Linked: no heatmap tick yet; the nearest offered size is used.");
    dock.setHeatmapTick(15, 100);
    check("Row grouping · Linked: tick 0.15 is not a server-tick multiple",
          "Linked: the heatmap tick 0.15 is not a whole multiple of the server tick "
          "(heatmap layer off?); the nearest offered size is used.");
    dock.setHeatmapTick(16, 100); // Same fallback group; the live tick must still refresh.
    check("Row grouping · Linked: tick 0.16 is not a server-tick multiple",
          "Linked: the heatmap tick 0.16 is not a whole multiple of the server tick "
          "(heatmap layer off?); the nearest offered size is used.");
    dock.setHeatmapTick(100, 0.5);
    check("Row grouping · Linked: ticks cannot be compared exactly",
          "Linked: the heatmap tick 200 (price scale 0.5) and the server tick 0.1 cannot be "
          "compared exactly (a server tick with more than 9 decimals or a price scale "
          "above 1e+09); the nearest offered size is used.");
    dock.setHeatmapTick(20'000'000'000, 100);
    check("Row grouping · Linked: tick 200000000 exceeds book; one row",
          "Linked: the heatmap tick 200000000 is coarser than the whole book (5001 server ticks): one row.");
    dock.setHeatmapTick(100, 100);
    check("Row grouping", "Linked to the heatmap tick.");
    dock.setGrouping(OrderBookDock::Grouping::Auto);
    check("Row grouping", "Auto: the smallest size at which 60% of the 20 rows each side of the touch hold size; changes after 0.75 s.");
}

TEST(DomModel, AdaptiveDigitsFollowSigmaAndTheHeldDropWithoutMarketEvents) {
    // Codex F1: Σ and the 2 s drop back must reach the cells with no further book change.
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 1.111}, {true, 199.9, 0.003}, {false, 200.1, 5}});
    DomModel model;
    model.clear("BTC-USD");
    qint64 now = 1'800'000'000'000;
    const auto tickOnce = [&](qint64 ms) { // the dock's 67 ms loop: publish only when asked
        now += ms;
        if (model.needsRepublish(now)) model.publish(book, {}, true, now);
    };
    model.publish(book, {}, true, now);
    for (int i = 0; i < 10; ++i) tickOnce(67); // settle the bar scale
    ASSERT_EQ(model.sizeStyle().digits, 3);
    const auto text = [&](qint64 key) { return model.index(rowAt(model, key), DomModel::Bid).data().toString(); };
    model.setCumulative(true);                  // 1.111 and 1.114: alike at three digits
    tickOnce(67);
    EXPECT_EQ(model.sizeStyle().digits, 4);
    EXPECT_EQ(text(2000), "1.111");
    EXPECT_EQ(text(1999), "1.114");
    model.setCumulative(false);                 // 1.111 and 0.003: three digits will do, after the hold
    tickOnce(67);
    EXPECT_EQ(model.sizeStyle().digits, 4);
    for (int i = 0; i < 40 && model.sizeStyle().digits == 4; ++i) tickOnce(67);
    EXPECT_EQ(model.sizeStyle().digits, 3) << "the held drop republishes by itself";
    EXPECT_EQ(text(2000), "1.11");
    for (int i = 0; i < 5; ++i) EXPECT_FALSE(model.needsRepublish(now += 67)) << "then it settles";
}

TEST(DomModel, AdaptiveDigitsSeparateNeighboursAtTheDustFloor) {
    // Codex F2: 1.0001e-8 and 1.0049e-8 must not both read 0.00000001.
    EXPECT_EQ(DomModel::sizeText(1.0049e-8, {5, true, 1e-8}), "0.000000010049");
    LiveOrderBook book;
    book.initialize(0, 400, 0.1);
    apply(book, {{true, 200, 1.0001e-8}, {true, 199.9, 1.0049e-8}, {false, 200.1, 5}});
    DomModel model;
    model.clear("BTC-USD");
    model.publish(book, {}, true);
    const auto text = [&](qint64 key) { return model.index(rowAt(model, key), DomModel::Bid).data().toString(); };
    EXPECT_NE(text(2000), text(1999)) << text(2000).toStdString();
}

TEST_F(DomDock, SizeFormatIsOneSettingInTheDockMenuAndPersists) {
    source.update({{true, 200, 1.111}, {true, 199.9, 1.114}, {false, 200.1, 2.35e-5}});
    show();
    ASSERT_EQ(dock.sizeFormat(), DomModel::SizeFormat::Adaptive); // the brief's recommendation by default
    auto* menu = dock.findChild<QMenu*>("domGroupingMenu");
    emit menu->aboutToShow();
    emit menu->aboutToShow(); // reopening keeps one submenu
    EXPECT_EQ(dock.findChildren<QMenu*>("domSizeFormatMenu").size(), 1);
    auto* compact = dock.findChild<QAction*>("domSizeFormat-compact");
    ASSERT_NE(compact, nullptr);
    EXPECT_FALSE(compact->isChecked());
    EXPECT_TRUE(dock.findChild<QAction*>("domSizeFormat-adaptive")->isChecked());
    const auto text = [&](qint64 key, int col) { return model->index(rowAt(*model, key), col).data().toString(); };
    EXPECT_EQ(text(2001, DomModel::Ask), "0.0000235");
    EXPECT_EQ(text(2000, DomModel::Bid), "1.111");
    compact->trigger();
    EXPECT_EQ(model->sizeFormat(), DomModel::SizeFormat::Compact);
    EXPECT_EQ(text(2001, DomModel::Ask), "<.0001");
    EXPECT_EQ(text(2000, DomModel::Bid), "1.11");
    {
        Source other;
        OrderBookDock reopened{nullptr, &other};
        EXPECT_EQ(reopened.sizeFormat(), DomModel::SizeFormat::Compact);
    }
    dock.findChild<QAction*>("domSizeFormat-adaptiveDim")->trigger();
    EXPECT_EQ(model->sizeFormat(), DomModel::SizeFormat::AdaptiveDim);
    dock.setSizeFormat(DomModel::SizeFormat::Adaptive); // later tests read the default
}

TEST_F(DomDock, RowSizeIsSaidOnceSoATooltipNeverContradictsTheLabel) {
    LearningMode learning;
    // B-13: "Rows 1 USD" beside a tooltip still reading "Row size 2 (20 server ticks)".
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    dock.setGrouping(OrderBookDock::Grouping::Fixed, 2.0);
    show();
    QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection);
    auto* button = dock.findChild<QToolButton*>("domGrouping");
    auto* label = dock.findChild<QLabel*>("domAggregation");
    ASSERT_TRUE(label->text().startsWith("Rows 2 USD")) << label->text().toStdString();
    const QString tip = button->toolTip();
    dock.setGrouping(OrderBookDock::Grouping::Fixed, 1.0);
    QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection);
    EXPECT_TRUE(label->text().startsWith("Rows 1 USD")) << label->text().toStdString();
    EXPECT_EQ(button->toolTip(), tip); // a tooltip open across the regroup still agrees with the label
    dock.setGrouping(OrderBookDock::Grouping::Fixed, 0.1);
}

TEST_F(DomDock, PageScrollAndScrollbarJumpFillExposedGroupedRowsBeforePaint) {
    source.update({{true, 200, 1}, {false, 200.1, 1}, {false, 480.5, 7}, {true, 50.3, 3}});
    dock.setGrouping(OrderBookDock::Grouping::Fixed, 1.0); // $1 rows: about 409 rows filled
    show();
    auto* timer = dock.findChild<QTimer*>("domPublishTimer");
    timer->stop();
    QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection);
    ASSERT_EQ(model->group(), 10);
    QWheelEvent wheel(QPointF(20, 20), table->viewport()->mapToGlobal(QPoint(20, 20)),
                      QPoint(), QPoint(0, 120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(table->viewport(), &wheel); // the user scrolls: follow stops
    const auto q = [&](qint64 key, int col, int role) { return model->index(rowAt(*model, key), col).data(role).toDouble(); };
    // A scrollbar jump 280 rows up: no timer tick before the check.
    const int far = rowAt(*model, 480);
    ASSERT_LT(far, model->filledFirst());
    table->verticalScrollBar()->setValue(table->rowViewportPosition(far) + table->verticalScrollBar()->value());
    EXPECT_TRUE(model->fillsVisibleRows());
    EXPECT_DOUBLE_EQ(q(480, DomModel::Ask, DomModel::QuantityRole), 7);
    EXPECT_DOUBLE_EQ(q(480, DomModel::Ask, DomModel::CumulativeRole), 8);
    // Page steps back down past the filled rows of the new view.
    const int target = rowAt(*model, 50);
    for (int i = 0; i < 200 && table->rowAt(table->viewport()->height() / 2) < target; ++i) {
        table->verticalScrollBar()->triggerAction(QAbstractSlider::SliderPageStepAdd);
        EXPECT_TRUE(model->fillsVisibleRows()) << i;
    }
    EXPECT_DOUBLE_EQ(q(50, DomModel::Bid, DomModel::QuantityRole), 3);
    EXPECT_DOUBLE_EQ(q(50, DomModel::Bid, DomModel::CumulativeRole), 4);
}

TEST_F(DomDock, CheckedTogglesLookDifferentInTheDarkTheme) {
    const QString previousStyle = qApp->styleSheet();
    qApp->setStyleSheet(DarkTheme{}.stylesheet());
    show();
    // All four heading buttons in the one toggle style (brief DOM-10, WIN-3).
    std::vector<QColor> offBorders, onFills;
    for (const char* name : {"domPulse", "domLean", "domCumulative", "domRecenter"}) {
        auto* button = dock.findChild<QAbstractButton*>(name);
        ASSERT_NE(button, nullptr) << name;
        ASSERT_TRUE(button->isCheckable()) << name;
        const bool was = button->isChecked(); // persisted: restore it for later tests
        button->setChecked(false);
        const QImage off = button->grab().toImage();
        button->setChecked(true);
        const QImage on = button->grab().toImage();
        const QPoint corner(3, button->height() / 2); // background beside the text
        EXPECT_NE(widgetPixel(off, corner.x(), corner.y()), widgetPixel(on, corner.x(), corner.y())) << name;
        EXPECT_EQ(widgetPixel(on, corner.x(), corner.y()), theme::sel()) << name;
        offBorders.push_back(widgetPixel(off, button->width() / 2, 0));
        onFills.push_back(widgetPixel(on, corner.x(), corner.y()));
        button->setChecked(was);
    }
    for (size_t i = 1; i < offBorders.size(); ++i) {
        EXPECT_EQ(offBorders[i], offBorders[0]) << i;
        EXPECT_EQ(onFills[i], onFills[0]) << i;
    }
    EXPECT_EQ(dock.findChild<QPushButton*>("domRecenter")->text(), "Follow");
    qApp->setStyleSheet(previousStyle);
}

TEST_F(DomDock, HeadingRestylesOnlyWhenCompactModeFlips) {
    const QString previousStyle = qApp->styleSheet();
    qApp->setStyleSheet(DarkTheme{}.stylesheet());
    show();
    struct Counter : QObject {
        int styles = 0;
        bool eventFilter(QObject*, QEvent* e) override { styles += e->type() == QEvent::StyleChange; return false; }
    } counter;
    auto* pulse = dock.findChild<QToolButton*>("domPulse");
    pulse->installEventFilter(&counter);
    for (int width : {640, 600, 520, 450}) { dock.resize(width, 600); QCoreApplication::processEvents(); }
    EXPECT_EQ(counter.styles, 0) << "wide resizes keep the styles";
    // Four buttons wider than the dock just above the 300 px menu threshold: the heading
    // restyles once on the flip to compact, then not again while it stays compact.
    auto* follow = dock.findChild<QPushButton*>("domRecenter");
    follow->setText("Follow the market now"); // a long label stands in for a large font
    QEvent restyled(QEvent::StyleChange);      // the heading measures again after a style change
    QApplication::sendEvent(&dock, &restyled);
    QCoreApplication::processEvents();
    dock.resize(300, 600); QCoreApplication::processEvents();
    EXPECT_GT(counter.styles, 0) << dock.width() << " " << pulse->sizeHint().width() << " " << follow->sizeHint().width();
    EXPECT_FALSE(pulse->styleSheet().isEmpty());
    const int compact = counter.styles;
    for (int width : {305, 310, 302}) { dock.resize(width, 600); QCoreApplication::processEvents(); }
    EXPECT_EQ(counter.styles, compact);
    qApp->setStyleSheet(previousStyle);
}

TEST_F(DomDock, HeadingButtonsKeepTheirWholeTextFrom180To650) {
    LearningMode learning;
    const QString previousStyle = qApp->styleSheet();
    qApp->setStyleSheet(DarkTheme{}.stylesheet());
    source.update({{true, 200, 1}, {false, 200.1, 1}});
    show();
    for (const auto& [mode, tick] : {std::pair{OrderBookDock::Grouping::Fixed, 0.1}, std::pair{OrderBookDock::Grouping::Fixed, 1.0},
                                     std::pair{OrderBookDock::Grouping::Auto, 0.0}}) {
        dock.setGrouping(mode, tick);
        for (int width : {650, 400, 260, 220, 180}) {
            dock.resize(width, 600);
            QCoreApplication::processEvents();
            ASSERT_TRUE(QMetaObject::invokeMethod(&dock, "refreshDisplay", Qt::DirectConnection));
            QCoreApplication::processEvents();
            for (const char* name : {"domGrouping", "domPulse", "domLean", "domCumulative", "domRecenter", "domSymbol"}) {
                if (QString(name) == "domSymbol") continue; // the symbol yields its width
                auto* button = dock.findChild<QWidget*>(name);
                if (button->isHidden()) continue; // in the meta menu at this width
                EXPECT_GE(button->width(), button->sizeHint().width()) << name << " at " << width;
                EXPECT_LE(button->mapTo(&dock, QPoint(button->width(), 0)).x(), width) << name << " at " << width;
            }
            EXPECT_TRUE(dock.findChild<QToolButton*>("domGrouping")->toolTip().startsWith("Row grouping."))
                << dock.findChild<QToolButton*>("domGrouping")->toolTip().toStdString();
        }
    }
    qApp->setStyleSheet(previousStyle);
}

TEST_F(DomPulseDock, FooterWithLongFractionalTotalsNeverCutsANumber) {
    // Codex F3: "Ask pull 0.00000001 eat 0.00000001" is wider than a 180 px dock's footer.
    source.update({{false, 200.3, 1.23456e-7}, {true, 199.8, 2.34567e-7}});
    tick();
    source.update({{false, 200.3, 0}, {true, 199.8, 0}});
    tick();
    auto* footer = dock.findChild<QLabel*>("domPulseFooter");
    ASSERT_TRUE(footer->toolTip().contains("0.000000123")) << footer->toolTip().toStdString();
    for (int width : {180, 260, 320}) {
        dock.resize(width, 600);
        QCoreApplication::processEvents();
        tick();
        const QString text = footer->text();
        ASSERT_FALSE(text.isEmpty()) << width;
        for (const QString& line : text.split('\n')) {
            EXPECT_LE(footer->fontMetrics().horizontalAdvance(line), footer->width()) << width << " " << line.toStdString();
            EXPECT_TRUE(line.startsWith("Ask ") || line.startsWith("Bid ")) << line.toStdString(); // labelled fields only
        }
        if (width == 180) EXPECT_GE(text.count('\n'), 1) << text.toStdString();
    }
}

TEST_F(DomPulseDock, QuietTooltipsKeepLiveValuesAndDropExplanations) {
    // W-0188: off, a tooltip keeps live state the label hides and drops the explanation;
    // it is empty when it would repeat the label. On restores the explanatory text.
    auto& help = TooltipHelp::instance();
    help.setExplanatory(false);
    source.update({{true, 199.9, 0}});
    tick();
    auto* footer = dock.findChild<QLabel*>("domPulseFooter");
    auto* aggregation = dock.findChild<QLabel*>("domAggregation");
    auto* summary = dock.findChild<QLabel*>("domBookSummary");
    auto* strip = dock.findChild<QWidget*>("domLeanStrip");
    ASSERT_TRUE(footer && aggregation && summary && strip);
    ASSERT_EQ(footer->text(), "Ask pull 0 eat 0 · Bid pull 5 eat 0 · max pull 5 @ 199.9");
    EXPECT_EQ(footer->toolTip(), "Added: asks 0 · bids 0 BTC"); // the footer never shows additions
    EXPECT_TRUE(aggregation->toolTip().isEmpty()) << aggregation->toolTip().toStdString(); // the label says it
    ASSERT_EQ(summary->text(), "Spread 0.1 USD");
    EXPECT_EQ(summary->toolTip(), "Bid 200.0 · Ask 200.1 · Bucketed spread 0.1 USD"); // behind the narrow form
    EXPECT_TRUE(table->toolTip().isEmpty()); // "Order book price ladder" repeated the dock
    EXPECT_TRUE(strip->toolTip().isEmpty()) << strip->toolTip().toStdString();
    auto* menu = dock.findChild<QMenu*>("domGroupingMenu");
    ASSERT_NE(menu, nullptr);
    const auto autoTip = [&] {
        emit menu->aboutToShow();
        for (QAction* action : menu->actions())
            if (action->text() == "Auto") return action->toolTip();
        return QStringLiteral("<missing>");
    };
    EXPECT_EQ(autoTip(), "Auto"); // Qt falls back to the action text
    // A narrow dock drops the biggest pull from the footer: quiet keeps every value.
    dock.resize(330, 600);
    QCoreApplication::processEvents();
    tick();
    if (footer->text() != "Ask pull 0 eat 0 · Bid pull 5 eat 0 · max pull 5 @ 199.9")
        EXPECT_EQ(footer->toolTip(), "Ask pull 0 eat 0 · Bid pull 5 eat 0 · max pull 5 @ 199.9\nAdded: asks 0 · bids 0 BTC");
    dock.resize(650, 600);
    QCoreApplication::processEvents();
    tick();
    {
        LearningMode learning;
        EXPECT_TRUE(footer->toolTip().startsWith("Book changes over the last 10 s")) << footer->toolTip().toStdString();
        EXPECT_TRUE(footer->toolTip().contains("Added: asks 0 · bids 0 BTC. Pulled = cancelled"));
        EXPECT_TRUE(aggregation->toolTip().startsWith("Aggregation: 0.1 USD")) << aggregation->toolTip().toStdString();
        EXPECT_TRUE(aggregation->toolTip().contains("Traded volume in BTC"));
        EXPECT_TRUE(summary->toolTip().startsWith("Bid 200.0 · Ask 200.1 · Bucketed spread 0.1 USD\nTraded volume"));
        EXPECT_TRUE(table->toolTip().startsWith("2,001 contiguous price buckets"));
        EXPECT_TRUE(strip->toolTip().startsWith("Lean: (bid size")) << strip->toolTip().toStdString();
        EXPECT_TRUE(autoTip().startsWith("The smallest row size at which")) << autoTip().toStdString();
    }
    EXPECT_EQ(footer->toolTip(), "Added: asks 0 · bids 0 BTC");
    EXPECT_TRUE(strip->toolTip().isEmpty());
    EXPECT_TRUE(table->toolTip().isEmpty());
}

TEST_F(DomPulseDock, FooterNeverCutsANumberAt180To400) {
    source.update({{true, 199.9, 0}, {false, 200.2, 1364.2}}); // a pull and a large add
    tick();
    source.update({{false, 200.2, 0}});
    tick();
    auto* footer = dock.findChild<QLabel*>("domPulseFooter");
    bool twoLines = false;
    for (int width = 180; width <= 400; width += 20) {
        dock.resize(width, 600);
        QCoreApplication::processEvents();
        tick();
        const QString text = footer->text();
        ASSERT_FALSE(text.isEmpty());
        // Every line fits whole and keeps the labelled grammar: no "/" pairs, no "…".
        const QStringList lines = text.split('\n');
        for (const QString& line : lines)
            EXPECT_LE(footer->fontMetrics().horizontalAdvance(line), footer->width()) << width << " " << line.toStdString();
        EXPECT_TRUE(text.contains("Ask pull ") && text.contains(" eat ") && text.contains("Bid pull ")) << text.toStdString();
        EXPECT_FALSE(text.contains('/') || text.contains(QString::fromUtf8("…"))) << text.toStdString();
        if (lines.size() == 2) {
            twoLines = true;
            EXPECT_GE(footer->height(), 2 * footer->fontMetrics().lineSpacing() - 1) << width;
        }
    }
    EXPECT_TRUE(twoLines) << "narrow docks break the footer into one line per side";
}

} // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    QTemporaryDir settings; // never the owner's settings
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
