#include <gtest/gtest.h>

#include "datasources/CandleSeriesBuffer.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/FrameProducer.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "chart/layers/PriceLineLayer.hpp"
#include "chart/shell/CandleBufferSource.hpp"
#include "datasources/RemoteGridDataSource.hpp"
#include "datasources/CandleBackfillState.hpp"
#include <QCoreApplication>
#include <QEvent>

#include <algorithm>
#include <vector>
#include "marketdata/rest/CoinbaseRestClient.hpp"

namespace {

using Bar = CandleSeriesBuffer::CandleBar;
const QString kSym = QStringLiteral("BTC-USD");
constexpr int64_t kTfMs = 60000;

Bar bar(qint64 minute, double close, bool closed) {
    Bar b;
    b.timeStartMs = minute * 60'000;
    b.timeEndMs = b.timeStartMs + 60'000;
    b.open = b.high = b.low = b.close = close;
    b.isClosed = closed;
    return b;
}

std::vector<Bar> visible(const CandleSeriesBuffer& buffer) {
    std::vector<Bar> out;
    buffer.getVisibleSlice(kSym, kTfMs, 0, 1'000 * 60'000, out);
    return out;
}

bool sortedByStart(const std::vector<Bar>& bars) {
    for (size_t i = 1; i < bars.size(); ++i) {
        if (bars[i - 1].timeStartMs >= bars[i].timeStartMs) return false;
    }
    return true;
}

} // namespace

// The live forming bar can arrive before the history reply. History must merge
// in time order and must not advance the live seq, or later live updates are
// dropped as stale (the bug: history used seq 1..N and was appended after live).
TEST(CandleSeriesBuffer, HistoryAfterLiveStaysSortedAndLiveKeepsFlowing) {
    CandleSeriesBuffer buffer;
    buffer.applyUpdate(kSym, kTfMs, bar(100, 1.0, false), 1, false);

    std::vector<Bar> history;
    for (int m = 10; m < 100; ++m) history.push_back(bar(m, 0.5, true));
    buffer.applyHistory(kSym, kTfMs, history);

    auto bars = visible(buffer);
    ASSERT_EQ(bars.size(), 91u);
    EXPECT_TRUE(sortedByStart(bars));
    EXPECT_EQ(bars.back().timeStartMs, 100 * 60'000);

    buffer.applyUpdate(kSym, kTfMs, bar(100, 2.0, false), 2, false);
    bars = visible(buffer);
    EXPECT_DOUBLE_EQ(bars.back().close, 2.0);
}

TEST(CandleSeriesBuffer, RestFetchedBeforeBoundaryCannotCloseOrRegressNewerLiveBar) {
    CandleSeriesBuffer buffer;
    auto snapshot = bar(5, 11.0, true); // fetched while open, labelled closed after fetch
    snapshot.high = 12.0;
    snapshot.low = 9.0;
    snapshot.volume = 10.0;
    auto live = bar(5, 13.0, false);
    live.high = 15.0;
    live.low = 8.0;
    live.volume = 20.0;
    buffer.applyUpdate(kSym, kTfMs, bar(5, 10.0, false), 1, false);
    buffer.applyUpdate(kSym, kTfMs, live, 2, false); // arrives while REST is in flight
    buffer.applyHistory(kSym, kTfMs, {snapshot});
    auto actual = visible(buffer).back();
    EXPECT_FALSE(actual.isClosed);
    EXPECT_DOUBLE_EQ(actual.close, 13.0);
    EXPECT_DOUBLE_EQ(actual.high, 15.0);
    EXPECT_DOUBLE_EQ(actual.low, 8.0);
    EXPECT_DOUBLE_EQ(actual.volume, 20.0);
    EXPECT_EQ(actual.seq, 2);

    live.close = 14.0;
    live.high = 16.0;
    live.low = 7.0;
    live.volume = 25.0;
    buffer.applyUpdate(kSym, kTfMs, live, 3, true); // real live final still takes effect
    actual = visible(buffer).back();
    EXPECT_TRUE(actual.isClosed);
    EXPECT_DOUBLE_EQ(actual.close, 14.0);
    EXPECT_DOUBLE_EQ(actual.high, 16.0);
    EXPECT_DOUBLE_EQ(actual.low, 7.0);
    EXPECT_DOUBLE_EQ(actual.volume, 25.0);
    buffer.applyHistory(kSym, kTfMs, {snapshot});
    EXPECT_DOUBLE_EQ(visible(buffer).back().volume, 25.0);
}

TEST(CandleSeriesBuffer, LiveTakesOwnershipOfPreviouslyClosedHistorySnapshot) {
    CandleSeriesBuffer buffer;
    buffer.applyHistory(kSym, kTfMs, {bar(5, 3.0, true)});
    buffer.applyUpdate(kSym, kTfMs, bar(5, 9.0, false), 1, false);
    EXPECT_DOUBLE_EQ(visible(buffer).back().close, 9.0);
    EXPECT_FALSE(visible(buffer).back().isClosed);
    buffer.applyHistory(kSym, kTfMs, {bar(5, 4.0, true)});
    EXPECT_DOUBLE_EQ(visible(buffer).back().close, 9.0);
}

TEST(CandleSeriesBuffer, NewServerSessionSeqIsAcceptedAfterReset) {
    CandleSeriesBuffer buffer;
    buffer.applyUpdate(kSym, kTfMs, bar(1, 1.0, false), 50, false);
    buffer.applyUpdate(kSym, kTfMs, bar(2, 2.0, false), 3, false);  // stale within a session
    EXPECT_EQ(visible(buffer).size(), 1u);

    buffer.resetSequences();                                        // reconnect: seq restarts
    buffer.applyUpdate(kSym, kTfMs, bar(2, 2.0, false), 3, false);
    EXPECT_EQ(visible(buffer).size(), 2u);
}

TEST(CandleSeriesBuffer, LateLiveBarIsInsertedInOrder) {
    CandleSeriesBuffer buffer;
    buffer.applyUpdate(kSym, kTfMs, bar(10, 1.0, true), 1, true);
    buffer.applyUpdate(kSym, kTfMs, bar(12, 1.0, false), 2, false);
    buffer.applyUpdate(kSym, kTfMs, bar(11, 1.0, true), 3, true);
    const auto bars = visible(buffer);
    ASSERT_EQ(bars.size(), 3u);
    EXPECT_TRUE(sortedByStart(bars));
}

TEST(CandleSeriesBuffer, OverlappingUnsortedDuplicatePagesPreserveLiveAndOrder) {
    CandleSeriesBuffer buffer;
    buffer.applyUpdate(kSym, kTfMs, bar(100, 9.0, false), 1, false);
    buffer.applyHistory(kSym, kTfMs, {bar(99, 5.0, true), bar(98, 4.0, true), bar(100, 1.0, false)});
    buffer.applyHistory(kSym, kTfMs, {bar(98, 0.0, true), bar(96, 2.0, true),
                                     bar(97, 3.0, true), bar(96, 0.0, true), bar(0, 0.0, true)});
    auto bars = visible(buffer);
    ASSERT_EQ(bars.size(), 5u);
    EXPECT_TRUE(sortedByStart(bars));
    EXPECT_EQ(buffer.oldestTimeMs(kSym, kTfMs), 96 * 60'000);
    EXPECT_DOUBLE_EQ(bars[0].close, 2.0);
    EXPECT_DOUBLE_EQ(bars[2].close, 4.0);
    EXPECT_DOUBLE_EQ(bars.back().close, 9.0);
    buffer.applyUpdate(kSym, kTfMs, bar(100, 10.0, false), 2, false);
    EXPECT_DOUBLE_EQ(visible(buffer).back().close, 10.0);
    EXPECT_FALSE(buffer.historyCapacityReached(kSym, kTfMs));
    EXPECT_EQ(buffer.oldestTimeMs("ETH-USD", kTfMs), 0);
}

TEST(CandleSeriesBuffer, CapacityGuardStopsBackfillThatWouldBeImmediatelyEvicted) {
    CandleSeriesBuffer buffer;
    std::vector<Bar> page;
    for (int m = 1; m <= 20000; ++m) page.push_back(bar(m, 1.0, true));
    buffer.applyHistory(kSym, kTfMs, page);
    EXPECT_TRUE(buffer.historyCapacityReached(kSym, kTfMs));
    EXPECT_EQ(buffer.oldestTimeMs(kSym, kTfMs), 60'000);
    buffer.applyUpdate(kSym, kTfMs, bar(20001, 2.0, false), 1, false);
    EXPECT_EQ(buffer.oldestTimeMs(kSym, kTfMs), 120'000);
}


TEST(CandleSeriesBuffer, ReconnectRevokesAllCachedOwnershipAndAllowsHistoryCorrection) {
    int argc = 1;
    char name[] = "candle-reconnect";
    char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    RemoteGridDataSource source("127.0.0.1", "1");
    auto* buffer = qobject_cast<CandleSeriesBuffer*>(source.candleBuffer());
    ASSERT_NE(buffer, nullptr);
    buffer->applyUpdate(kSym, kTfMs, bar(4, 1.0, true), 49, true);
    buffer->applyUpdate(kSym, kTfMs, bar(5, 2.0, true), 50, true);
    // Exercise the actual queued reconnect hook without opening a connection.
    source.streamClient()->connected();
    QCoreApplication::sendPostedEvents(&source, QEvent::MetaCall);
    for (const auto& cached : visible(*buffer)) EXPECT_EQ(cached.seq, 0);
    buffer->applyHistory(kSym, kTfMs, {bar(4, 3.0, true), bar(5, 4.0, true)});
    EXPECT_DOUBLE_EQ(visible(*buffer).front().close, 3.0);
    EXPECT_DOUBLE_EQ(visible(*buffer).back().close, 4.0);
    buffer->applyUpdate(kSym, kTfMs, bar(5, 5.0, false), 1, false);
    EXPECT_DOUBLE_EQ(visible(*buffer).back().close, 5.0);
    EXPECT_EQ(visible(*buffer).back().seq, 1);
    buffer->applyHistory(kSym, kTfMs, {bar(5, 1.0, true)});
    EXPECT_DOUBLE_EQ(visible(*buffer).back().close, 5.0); // current-session ownership restored
}

TEST(CandleSeriesBuffer, SelectionReentryRevokesCachedOwnershipButOrdinaryViewportChangesDoNot) {
    int argc = 1;
    char name[] = "candle-selection";
    char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    RemoteGridDataSource source("127.0.0.1", "1");
    auto* buffer = qobject_cast<CandleSeriesBuffer*>(source.candleBuffer());
    ASSERT_NE(buffer, nullptr);
    source.setCandleHistoryViewport(kSym, kTfMs, 0, 0);
    buffer->applyUpdate(kSym, kTfMs, bar(5, 2.0, true), 50, true);
    source.setCandleHistoryViewport("ETH-USD", kTfMs, 0, 0);
    source.setCandleHistoryViewport(kSym, kTfMs, 0, 0);
    EXPECT_EQ(visible(*buffer).back().seq, 0);
    buffer->applyHistory(kSym, kTfMs, {bar(5, 3.0, true)});
    EXPECT_DOUBLE_EQ(visible(*buffer).back().close, 3.0);
    buffer->applyUpdate(kSym, kTfMs, bar(5, 4.0, false), 1, false);
    source.setCandleHistoryViewport(kSym, kTfMs, 0, 1); // same selection, no valid history request
    EXPECT_EQ(visible(*buffer).back().seq, 1);
    buffer->applyHistory(kSym, kTfMs, {bar(5, 1.0, true)});
    EXPECT_DOUBLE_EQ(visible(*buffer).back().close, 4.0);
    source.setCandleHistoryViewport(kSym, 300000, 0, 0);
    source.setCandleHistoryViewport(kSym, kTfMs, 0, 0);
    EXPECT_EQ(visible(*buffer).back().seq, 0); // timeframe reentry also revokes ownership
    buffer->applyUpdate(kSym, kTfMs, bar(5, 6.0, true), 1, true);
    EXPECT_DOUBLE_EQ(visible(*buffer).back().close, 6.0);
}

TEST(CandleSeriesBuffer, NativeHistoryAndLiveAggregatorMeetWithoutGapOrOverlapInEitherArrivalOrder) {
    constexpr int64_t tfSec = 900, tfMs = tfSec * 1000, seam = 100 * tfMs;
    for (bool historyFirst : {false, true}) {
        CandleHistoryCache cache;
        const auto history = cache.fetch("BTC-USD", tfSec, (seam - 2 * tfMs) / 1000,
            (seam + tfMs) / 1000, (seam + 1000) / 1000,
            [](int64_t start, int64_t end, const std::string&) {
                CandleFetchResult result{true, {}, {}};
                for (auto t = start; t <= end; t += tfSec)
                    result.candles.push_back({t * 1000, 10, 10, 10, 10, 1});
                return result; // inclusive provider end must not leak a forming bar
            });
        ASSERT_TRUE(history.ok);
        ASSERT_EQ(history.candles.size(), 2u);
        CandleSeriesBuffer buffer;
        TimeframeAggregator aggregator({60'000, tfMs});
        uint64_t seq = 0;
        const auto convert = [](const OHLCVBar& b) {
            Bar out;
            out.timeStartMs = b.timestamp_ms;
            out.timeEndMs = b.timestamp_ms + tfMs;
            out.open = b.open; out.high = b.high; out.low = b.low;
            out.close = b.close; out.volume = b.volume; out.isClosed = b.is_closed;
            return out;
        };
        QObject::connect(&aggregator, &TimeframeAggregator::barUpdated, &buffer,
            [&](const QString& symbol, int64_t tf, const OHLCVBar& b) {
                if (tf == tfMs) buffer.applyUpdate(symbol, tfMs, convert(b), ++seq, false);
            });
        QObject::connect(&aggregator, &TimeframeAggregator::barClosed, &buffer,
            [&](const QString& symbol, int64_t tf, const OHLCVBar& b) {
                if (tf == tfMs) buffer.applyUpdate(symbol, tfMs, convert(b), ++seq, true);
            });
        const auto merge = [&] {
            std::vector<Bar> bars;
            for (const auto& b : history.candles) bars.push_back(convert(b));
            buffer.applyHistory(kSym, tfMs, bars);
        };
        if (historyFirst) merge();
        Trade trade{};
        trade.product_id = "BTC-USD"; trade.price = 20; trade.size = 2;
        trade.timestamp = std::chrono::system_clock::time_point(std::chrono::milliseconds(seam + 1000));
        aggregator.onTrade(trade);
        aggregator.advance("BTC-USD", seam + 60'000); // coarse live updates consume closed anchor minutes
        if (!historyFirst) merge();
        aggregator.advance("BTC-USD", seam + tfMs);
        trade.timestamp += std::chrono::milliseconds(tfMs);
        trade.price = 30;
        aggregator.onTrade(trade);
        aggregator.advance("BTC-USD", seam + tfMs + 60'000);
        merge(); // delayed native reply cannot duplicate or overwrite live ownership
        std::vector<Bar> bars;
        buffer.getVisibleSlice(kSym, tfMs, seam - 2 * tfMs, seam + 2 * tfMs, bars);
        ASSERT_EQ(bars.size(), 4u);
        for (size_t i = 1; i < bars.size(); ++i)
            EXPECT_EQ(bars[i - 1].timeEndMs, bars[i].timeStartMs);
        EXPECT_TRUE(bars[2].isClosed);
        EXPECT_EQ(bars[2].close, 20);
        EXPECT_FALSE(bars[3].isClosed);
        EXPECT_EQ(bars[3].close, 30);
    }
}

TEST(CandleSeriesBuffer, CoverageFollowsPagesLiveBarsAndEviction) {
    CandleSeriesBuffer buffer;
    EXPECT_EQ(buffer.coverage(kSym, kTfMs), nullptr);
    // A page proves its window, also where it has no bar; an empty page still proves its window.
    buffer.applyHistory(kSym, kTfMs, {bar(105, 1, true)}, 100 * 60'000, 110 * 60'000);
    buffer.applyHistory(kSym, kTfMs, {}, 90 * 60'000, 95 * 60'000);
    const CandleCoverage* coverage = buffer.coverage(kSym, kTfMs);
    ASSERT_NE(coverage, nullptr);
    EXPECT_TRUE(coverage->coversRange(100 * 60'000, 110 * 60'000));
    EXPECT_TRUE(coverage->coversRange(90 * 60'000, 95 * 60'000));
    EXPECT_FALSE(coverage->covers(97 * 60'000));
    // Without a window, a page proves the span between its first and last bar.
    buffer.applyHistory(kSym, kTfMs, {bar(120, 1, true), bar(130, 1, true)});
    EXPECT_TRUE(coverage->coversRange(120 * 60'000, 131 * 60'000));
    EXPECT_FALSE(coverage->covers(115 * 60'000));
    // Live bars cover from the first one on until the stream ends.
    buffer.applyUpdate(kSym, kTfMs, bar(140, 2, false), 1, false);
    EXPECT_TRUE(coverage->covers(10'000 * 60'000));
    buffer.endLiveCoverage(kSym, kTfMs);
    EXPECT_TRUE(coverage->covers(140 * 60'000));
    EXPECT_FALSE(coverage->covers(141 * 60'000));
    buffer.applyUpdate(kSym, kTfMs, bar(150, 2, false), 2, false);
    buffer.resetSeriesForSelection(kSym, kTfMs); // a new stream starts its own run
    EXPECT_FALSE(coverage->covers(151 * 60'000));
}

TEST(CandleSeriesBuffer, EvictedBarsTakeTheirCoverageAlong) {
    CandleSeriesBuffer buffer;
    constexpr qint64 capacity = 20'000; // 1m series
    std::vector<Bar> page;
    for (qint64 m = 0; m < capacity + 10; ++m) page.push_back(bar(1'000 + m, 1, true));
    buffer.applyHistory(kSym, kTfMs, page, 900 * 60'000, (1'000 + capacity + 10) * 60'000);
    const CandleCoverage* coverage = buffer.coverage(kSym, kTfMs);
    ASSERT_NE(coverage, nullptr);
    EXPECT_EQ(buffer.oldestTimeMs(kSym, kTfMs), 1'010 * 60'000);
    EXPECT_FALSE(coverage->covers(1'009 * 60'000));
    EXPECT_TRUE(coverage->covers(1'010 * 60'000));
    buffer.applyUpdate(kSym, kTfMs, bar(1'000 + capacity + 10, 1, false), 1, false);
    EXPECT_FALSE(coverage->covers(1'010 * 60'000)) << "the ring wrapped over the oldest bar";
}

namespace {
// The paging loop of RemoteGridDataSource against the real buffer and a fake
// server that answers full REST pages (every closed bucket of the window).
struct PagingLoop {
    CandleSeriesBuffer& buffer;
    qint64 tf;
    qint64 clock;
    CandleBackfillState state{CandleBackfillState::kDefaultEmptyLookbackMs};
    std::vector<std::pair<qint64, qint64>> sent;
    bool sparse = false; // pages hold only their first and last bucket (quiet in between)

    // Pages until idle or `cap` requests; returns the number sent.
    int run(int cap) {
        const CandleCoverage none;
        for (int pages = 0; pages < cap; ++pages) {
            const CandleCoverage* coverage = buffer.coverage(kSym, tf);
            const CandleBackfillState::Loaded loaded{coverage ? *coverage : none, buffer.oldestTimeMs(kSym, tf),
                                                     buffer.historyCapacityReached(kSym, tf)};
            if (!state.needsHistory(loaded, clock)) return pages;
            clock += state.retryDelayMs(loaded, clock);
            const auto request = state.next(loaded, clock);
            if (!request) return pages;
            sent.emplace_back(request->startMs, request->endMs);
            std::vector<Bar> bars;
            for (qint64 t = request->startMs; t < std::min(request->endMs, clock / tf * tf); t += tf)
                bars.push_back({t, t + tf, 1, 1, 1, 1, 1, true, 0, false});
            if (sparse && bars.size() > 2) bars.erase(bars.begin() + 1, bars.end() - 1);
            clock += 50;
            EXPECT_TRUE(state.accept(kSym, tf, request->startMs, request->endMs, bars.empty() ? 0 : bars.front().timeStartMs,
                                     clock));
            qint64 start = 0, end = 0;
            if (!state.acceptedCoverage(bars.empty() ? 0 : bars.front().timeStartMs, start, end)) start = end = 0;
            buffer.applyHistory(kSym, tf, bars, start, end);
        }
        return cap;
    }
};
constexpr qint64 kFiveMin = 300'000;
} // namespace

// A full ring keeps its newest bars. A viewport before the oldest kept bar asks
// for nothing: any page there, or between it and the kept bars, is evicted at once.
TEST(CandleSeriesBuffer, FullRingAsksNothingOlderThanItsOldestBar) {
    CandleSeriesBuffer buffer;
    const qint64 nowMs = 2'000'000'100'000, liveEdge = nowMs / kFiveMin * kFiveMin;
    std::vector<Bar> page;
    for (qint64 i = 10'000; i > 0; --i) {
        const qint64 t = liveEdge - i * kFiveMin;
        page.push_back({t, t + kFiveMin, 1, 1, 1, 1, 1, true, 0, false});
    }
    buffer.applyHistory(kSym, kFiveMin, page, page.front().timeStartMs, liveEdge);
    buffer.openLiveCoverage(kSym, kFiveMin, liveEdge);
    ASSERT_TRUE(buffer.historyCapacityReached(kSym, kFiveMin));
    PagingLoop loop{buffer, kFiveMin, nowMs};
    const qint64 oldest = buffer.oldestTimeMs(kSym, kFiveMin);
    loop.state.setViewport(kSym, kFiveMin, oldest - 2'000 * kFiveMin, oldest - 1'000 * kFiveMin);
    EXPECT_EQ(loop.run(30), 0) << "first request ends at " << (loop.sent.empty() ? 0 : loop.sent.front().second);
    EXPECT_EQ(buffer.oldestTimeMs(kSym, kFiveMin), oldest);
}

namespace {
// Fifteen separate 30-bucket spans in the last few days, and the live run.
qint64 seedSpans(CandleSeriesBuffer& buffer, qint64 liveEdge) {
    for (int i = 0; i < 15; ++i) {
        const qint64 t = liveEdge - (15 - i) * 60 * kFiveMin;
        buffer.applyHistory(kSym, kFiveMin, {{t, t + kFiveMin, 1, 1, 1, 1, 1, true, 0, false}}, t, t + 30 * kFiveMin);
    }
    buffer.openLiveCoverage(kSym, kFiveMin, liveEdge);
    return liveEdge - 15 * 60 * kFiveMin; // the oldest span
}
bool noRepeats(std::vector<std::pair<qint64, qint64>> sent) {
    std::sort(sent.begin(), sent.end());
    return std::adjacent_find(sent.begin(), sent.end()) == sent.end();
}
} // namespace

// Many separate spans and a page older than all of them: the page keeps its
// coverage and paging settles.
TEST(CandleSeriesBuffer, PageOlderThanManySpansIsKeptAndPagingSettles) {
    CandleSeriesBuffer buffer;
    const qint64 nowMs = 2'000'000'100'000, liveEdge = nowMs / kFiveMin * kFiveMin;
    seedSpans(buffer, liveEdge);
    PagingLoop loop{buffer, kFiveMin, nowMs};
    const qint64 viewEnd = liveEdge - 2'000 * kFiveMin;
    loop.state.setViewport(kSym, kFiveMin, viewEnd - 100 * kFiveMin, viewEnd);
    const int pages = loop.run(60);
    EXPECT_LT(pages, 60) << "paging repeats a page";
    EXPECT_TRUE(noRepeats(loop.sent));
    EXPECT_TRUE(buffer.coverage(kSym, kFiveMin)->coversRange(viewEnd - 200 * kFiveMin, liveEdge));
}

// Y is fetched, then the view pans to an older X in the same selection
// before paging goes on. X is never asked for twice.
TEST(CandleSeriesBuffer, PanToAnOlderWindowAfterOnePageNeverRepeatsIt) {
    CandleSeriesBuffer buffer;
    const qint64 nowMs = 2'000'000'100'000, liveEdge = nowMs / kFiveMin * kFiveMin;
    const qint64 oldestSpan = seedSpans(buffer, liveEdge);
    PagingLoop loop{buffer, kFiveMin, nowMs};
    const qint64 yEnd = oldestSpan - 100 * kFiveMin, xEnd = oldestSpan - 400 * kFiveMin;
    loop.state.setViewport(kSym, kFiveMin, yEnd - 10 * kFiveMin, yEnd); // a 20-bucket window
    ASSERT_EQ(loop.run(1), 1);
    loop.state.setViewport(kSym, kFiveMin, xEnd - 5 * kFiveMin, xEnd); // a 10-bucket window
    EXPECT_LT(loop.run(60), 60);
    EXPECT_TRUE(noRepeats(loop.sent));
    EXPECT_TRUE(buffer.coverage(kSym, kFiveMin)->coversRange(xEnd - 10 * kFiveMin, liveEdge));
}

// A sparse REST page Y next to the live run, another page X, then back
// to Y: paging completes and Y keeps the coverage its quiet buckets draw from.
TEST(CandleSeriesBuffer, ReturnToASparseRestPageKeepsItsQuietBuckets) {
    CandleSeriesBuffer buffer;
    const qint64 nowMs = 2'000'000'100'000, liveEdge = nowMs / kFiveMin * kFiveMin;
    const qint64 oldestSpan = seedSpans(buffer, liveEdge);
    PagingLoop loop{buffer, kFiveMin, nowMs};
    loop.sparse = true;
    // Y: the 10 buckets before the live run, apart from every seeded span (the newest ends 30 buckets back).
    loop.state.setViewport(kSym, kFiveMin, liveEdge - 5 * kFiveMin, liveEdge);
    ASSERT_EQ(loop.run(1), 1);
    const auto y = loop.sent.back();
    ASSERT_EQ(y.first, liveEdge - 10 * kFiveMin);
    const qint64 xEnd = oldestSpan - 400 * kFiveMin;
    loop.state.setViewport(kSym, kFiveMin, xEnd - 5 * kFiveMin, xEnd);
    ASSERT_EQ(loop.run(1), 1);
    loop.state.setViewport(kSym, kFiveMin, liveEdge - 5 * kFiveMin, liveEdge);
    EXPECT_LT(loop.run(60), 60);
    EXPECT_TRUE(noRepeats(loop.sent));
    EXPECT_TRUE(buffer.coverage(kSym, kFiveMin)->coversRange(y.first, y.second)) << "Y's quiet buckets lost their proof";
}

namespace {
struct EmptyPagingLoop {
    CandleSeriesBuffer buffer;
    CandleBackfillState state;
    qint64 tf;
    qint64 clock = 2'000'000'000'000;
    std::vector<std::pair<qint64, qint64>> sent;

    explicit EmptyPagingLoop(qint64 timeframe) : tf(timeframe) {
        // Keep the bar count fixed and avoid an unrelated scan below the viewport.
        buffer.applyHistory(kSym, tf, {{tf, 2 * tf, 1, 1, 1, 1, 1, true, 0, false}});
        buffer.openLiveCoverage(kSym, tf, clock / tf * tf);
    }

    bool step() {
        const CandleBackfillState::Loaded loaded{*buffer.coverage(kSym, tf), buffer.oldestTimeMs(kSym, tf), false};
        clock += state.retryDelayMs(loaded, clock);
        const auto request = state.next(loaded, clock);
        if (!request) return false;
        sent.emplace_back(request->startMs, request->endMs);
        EXPECT_TRUE(state.accept(kSym, tf, request->startMs, request->endMs, 0, clock));
        qint64 start = 0, end = 0;
        if (state.acceptedCoverage(0, start, end)) buffer.applyHistory(kSym, tf, {}, start, end);
        return true;
    }

    void pan(qint64 end) { state.setViewport(kSym, tf, end - 5 * tf, end); }

    void seed(int count) {
        for (int i = 0; i < count; ++i) {
            pan((1000 + 20 * i) * tf);
            state.requestRefresh();
            ASSERT_TRUE(step());
            ASSERT_LE(buffer.coverage(kSym, tf)->spanCount(), CandleCoverage::kMaxBarlessSpans + 1);
            ASSERT_LE(state.fetchedSpanCount(), CandleCoverage::kMaxBarlessSpans);
        }
    }
};
} // namespace

TEST(CandleSeriesBuffer, ThousandsOfDisjointEmptyAnswersHaveBoundedRetention) {
    for (qint64 tf : {100LL, 1000LL, 60'000LL}) {
        SCOPED_TRACE(tf);
        EmptyPagingLoop loop(tf);
        loop.seed(5000);
        ASSERT_EQ(loop.sent.size(), 5000u);
        std::vector<Bar> bars;
        ASSERT_TRUE(loop.buffer.getVisibleSlice(kSym, tf, 0, loop.clock, bars));
        EXPECT_EQ(bars.size(), 1u);
        EXPECT_TRUE(loop.buffer.coverage(kSym, tf)->covers(tf)) << "retained bars pin their proof";
        if (tf > 1000) {
            EXPECT_FALSE(loop.buffer.coverage(kSym, tf)->covers(995 * tf)) << "old empty proof was discarded";
            EXPECT_TRUE(loop.buffer.coverage(kSym, tf)->covers((995 + 20 * 4999) * tf));
        } else {
            EXPECT_FALSE(loop.buffer.coverage(kSym, tf)->covers((995 + 20 * 4999) * tf))
                << "memory answers must never become render proof";
        }
    }
}

TEST(CandleSeriesBuffer, BoundedEmptyAnswersSettleAfterOlderPanAndReturn) {
    for (qint64 tf : {100LL, 1000LL, 60'000LL}) {
        SCOPED_TRACE(tf);
        EmptyPagingLoop loop(tf);
        loop.seed(5000);
        // Put the live edge just above the seeded windows, keeping this repro small.
        const qint64 live = 102'000 * tf;
        loop.buffer.endLiveCoverage(kSym, tf);
        loop.buffer.openLiveCoverage(kSym, tf, live);
        loop.pan(1000 * tf); // the first seeded answer was evicted, so it is requestable again
        ASSERT_TRUE(loop.step());
        EXPECT_EQ(loop.sent.back().second, (tf <= 1000 ? 999 : 1000) * tf);
        loop.pan(800 * tf); // older than every cached answer
        ASSERT_TRUE(loop.step());
        loop.pan(500 * tf); // pan again while the first viewport is only partly loaded
        loop.sent.clear();
        int pages = 0;
        while (pages < 2000 && loop.step()) ++pages;
        EXPECT_LT(pages, 2000);
        EXPECT_TRUE(noRepeats(loop.sent));
        EXPECT_LE(loop.buffer.coverage(kSym, tf)->spanCount(), CandleCoverage::kMaxBarlessSpans + 1);
        EXPECT_LE(loop.state.fetchedSpanCount(), CandleCoverage::kMaxBarlessSpans);
        for (qint64 end : {800 * tf, 500 * tf, 50'000 * tf, 100'980 * tf}) {
            loop.pan(end);
            for (int i = 0; i < 5; ++i) EXPECT_FALSE(loop.step()) << "settled viewport requested again";
        }
        if (tf > 1000)
            EXPECT_TRUE(loop.buffer.coverage(kSym, tf)->coversRange(490 * tf, live))
                << "completed REST proof, including quiet buckets, must survive paging";
    }
}

TEST(CandleSeriesBuffer, BoundedMemoryAnswersJoinThroughRetainedBarIslands) {
    for (qint64 tf : {100LL, 1000LL}) {
        SCOPED_TRACE(tf);
        EmptyPagingLoop loop(tf);
        for (int i = 0; i < 1000; ++i) {
            const qint64 start = (1000 + 20 * i) * tf;
            std::vector<Bar> bars;
            for (int j = 0; j < 5; ++j) {
                const qint64 t = start + j * tf;
                bars.push_back({t, t + tf, 1, 1, 1, 1, 1, true, 0, false});
            }
            loop.buffer.applyHistory(kSym, tf, bars);
        }
        const qint64 live = 22'000 * tf;
        loop.buffer.endLiveCoverage(kSym, tf);
        loop.buffer.openLiveCoverage(kSym, tf, live);
        loop.state.setViewport(kSym, tf, 11'500 * tf, live); // prefetch starts at 1000 buckets
        int pages = 0;
        while (pages < 2000 && loop.step()) {
            ASSERT_LE(loop.state.fetchedSpanCount(), CandleCoverage::kMaxBarlessSpans);
            ++pages;
        }
        EXPECT_GT(pages, CandleCoverage::kMaxBarlessSpans);
        EXPECT_LT(pages, 2000);
        EXPECT_TRUE(noRepeats(loop.sent));
        for (int i = 0; i < 5; ++i) EXPECT_FALSE(loop.step());
        EXPECT_FALSE(loop.buffer.coverage(kSym, tf)->covers(1010 * tf));
    }
}

// client.mem: each series holds its whole ring from first use, whatever its bar count.
TEST(CandleSeriesBuffer, ApproxMemoryCountsTheFullRingOfEachSeries) {
    CandleSeriesBuffer buffer;
    EXPECT_EQ(buffer.approxMemory().ringBytes, 0u);
    buffer.applyUpdate(kSym, kTfMs, bar(1, 100, false), 1, false);
    buffer.applyUpdate(kSym, kTfMs, bar(2, 101, false), 2, false);
    buffer.applyUpdate(kSym, 1000, bar(1, 100, false), 1, false);
    const auto memory = buffer.approxMemory();
    EXPECT_EQ(memory.series, 2u);
    EXPECT_EQ(memory.bars, 3u);
    EXPECT_GE(memory.ringSlots, 20'000u + 60'000u);
    EXPECT_EQ(memory.ringBytes, memory.ringSlots * sizeof(Bar));
}

// The price line reads the forming candle from the real buffer at frame time
// (ChartViewController::linePrice); it keeps no copy, so every buffer lifecycle event is
// seen at the next frame without its own reset path.

namespace {
struct LineEnvironment final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    bool attached() const override { return true; }
    chart::SurfaceFacts surface() const override { return {100, 80, 2}; }
    double drawnTick() const override { return 2; }
    double priceScale() const override { return 100; }
    bool priceScaleCurrent() const override { return true; }
    chart::SpanLimits limits() const override { return {}; }
    int64_t liveAnchorMs() const override { return 0; }
    int64_t liveOpenEndMs() const override { return 0; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override { return 0; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 400; }
    void setView(const heatmap::gpu::ViewWindow&, bool) override {}
};

struct LineTicks final : chart::ITickAuthority {
    void chooseTickForView(const heatmap::gpu::ViewWindow&) override {}
    double tickPrice() const override { return 2; }
    void noteRaster(int, int, double) override {}
};

// The price line as the shell drives it: every lineMayMove asks the real price-line layer
// whether the line's price differs from the one it DREW (UnifiedGridRenderer::bindLivePlacement);
// a requested frame is produced and synced into the layer.
struct LineReadsTheBuffer : testing::Test {
    LineEnvironment env;
    LineTicks ticks;
    chart::FrameProducer producer;
    chart::PriceLineLayer layer;
    int requests = 0;
    chart::PublishedFrame published;
    chart::ChartViewController c{env, env, env, published};
    CandleSeriesBuffer buffer;
    chart::CandleBufferSource source;
    int64_t seq = 0;
    std::function<int64_t()> clock = [] { return int64_t(1'796'083'201'875); };
    void SetUp() override {
        c.session().timeframeMs = kTfMs;
        c.session().setSymbol(kSym);
        c.viewPtr()->setAutoPriceScale(false);
        c.viewPtr()->setViewportSize(100, 80);
        c.viewPtr()->setViewport(0, 10 * kTfMs, 80, 120);
        source.setBuffer(&buffer);
        QObject::connect(&c.livePlacement(), &chart::LivePlacement::lineMayMove, [this] {
            if (layer.needsFrame(c.linePrice())) ++requests;
        });
        c.setCandleSource(&source);
        draw();
        // As the shell wires it (UnifiedGridRenderer::setCandleBuffer).
        QObject::connect(&buffer, &CandleSeriesBuffer::candlesDirty, &c,
                         [this](const QString& s, int64_t tf, qint64 a, qint64 b) { c.candlesDirty(s, tf, a, b); });
    }
    double line() { return c.frameInputs({0, 0, 100, 80}, 2, kTfMs, clock, {true, true, true}).linePrice; }
    // A frame the shell was asked for: produced and synced into the layer; its drawn price.
    double draw() {
        const auto& frame = producer.produce(c.frameInputs({0, 0, 100, 80}, 2, kTfMs, clock, {true, true, true}),
                                             ticks, published);
        layer.sync(frame);
        requests = 0;
        return frame.linePrice;
    }
    void live(qint64 minute, double close) { buffer.applyUpdate(kSym, kTfMs, bar(minute, close, false), ++seq, false); }
    void trade(double price, qint64 ms) { c.livePlacement().onTrade(kSym.toStdString(), price, ms); }
};
} // namespace

TEST_F(LineReadsTheBuffer, AReconnectResetThenTheSameBucketAtSeqOneMovesTheLine) {
    trade(100, 5 * 60'000 + 1);
    for (int i = 0; i < 20; ++i) live(5, 101);
    EXPECT_DOUBLE_EQ(line(), 101);
    buffer.resetSequences(); // the reconnect (CandleStreamController::onConnected): no dirty signal
    EXPECT_DOUBLE_EQ(line(), 100) << "no live bar until the new stream's first update: the newest trade";
    seq = 0;
    live(5, 103); // seq 1, the same bucket
    EXPECT_DOUBLE_EQ(line(), 103);
}

TEST_F(LineReadsTheBuffer, ARemovedBufferFallsBackToTheNewestTrade) {
    trade(100, 5 * 60'000 + 1);
    live(5, 101);
    EXPECT_DOUBLE_EQ(line(), 101);
    c.setCandleSource(nullptr); // setCandleBuffer(nullptr)
    trade(102, 5 * 60'000 + 2);
    EXPECT_DOUBLE_EQ(line(), 102);
}

TEST_F(LineReadsTheBuffer, AReplacedBufferIsReadAtOnce) {
    live(5, 101);
    EXPECT_DOUBLE_EQ(line(), 101);
    CandleSeriesBuffer other;
    other.applyUpdate(kSym, kTfMs, bar(5, 110, false), 1, false);
    chart::CandleBufferSource otherSource;
    otherSource.setBuffer(&other);
    c.setCandleSource(&otherSource);
    EXPECT_DOUBLE_EQ(line(), 110);
}

// Contract: the line is the drawn forming close. When the server holds candle updates back
// (its throttle) while trades continue, the line waits with the candle, never leads it.
TEST_F(LineReadsTheBuffer, CandleDeliveryPausingWhileTradesContinueHoldsTheDrawnClose) {
    live(5, 101);
    trade(102, 5 * 60'000 + 10);
    trade(103, 5 * 60'000 + 20);
    EXPECT_DOUBLE_EQ(line(), 101);
}

TEST_F(LineReadsTheBuffer, AHistoryPageWhileLiveKeepsTheLiveClose) {
    live(5, 101);
    buffer.applyHistory(kSym, kTfMs, {bar(3, 90, true), bar(4, 91, true), bar(5, 92, true)}, 3 * 60'000, 6 * 60'000);
    EXPECT_DOUBLE_EQ(line(), 101);
}

TEST_F(LineReadsTheBuffer, ABucketRolloverAndALateUpdateOfThePreviousBucket) {
    live(5, 101);
    live(6, 102);
    EXPECT_DOUBLE_EQ(line(), 102);
    live(5, 95); // the previous bucket's late update: the buffer's newest bar is still 6
    EXPECT_DOUBLE_EQ(line(), 102);
}

TEST_F(LineReadsTheBuffer, ASelectionResetLeavesNoCloseOfThePreviousStream) {
    trade(100, 5 * 60'000 + 1);
    live(5, 101);
    buffer.resetSeriesForSelection(kSym, kTfMs); // a symbol or timeframe selection
    EXPECT_DOUBLE_EQ(line(), 100);
}

// Review 4 (i): the first live candle after a reconnect closes at the price drawn before
// it, while the trade fallback drew another: a frame is asked for and draws the candle.
TEST_F(LineReadsTheBuffer, AfterAReconnectTheFirstLiveCandleIsDrawnEvenAtTheOldPrice) {
    trade(100, 5 * 60'000 + 1);
    EXPECT_EQ(requests, 1);
    EXPECT_DOUBLE_EQ(draw(), 100);
    live(5, 101);
    EXPECT_EQ(requests, 1);
    EXPECT_DOUBLE_EQ(draw(), 101);
    buffer.resetSequences(); // the reconnect
    EXPECT_EQ(requests, 1) << "the reset is observable: the line falls back";
    EXPECT_DOUBLE_EQ(draw(), 100);
    trade(102, 5 * 60'000 + 2);
    EXPECT_EQ(requests, 1);
    EXPECT_DOUBLE_EQ(draw(), 102);
    seq = 0;
    live(5, 101); // seq 1 at the price drawn before the reconnect
    EXPECT_EQ(requests, 1);
    EXPECT_DOUBLE_EQ(draw(), 101);
}

// The same with the first live candle at the price the fallback drew before a newer trade:
// only the drawn price (102) may decide, never a price remembered from an earlier ask.
TEST_F(LineReadsTheBuffer, AfterAReconnectTheFirstLiveCandleIsDrawnEvenAtAnEarlierFallbackPrice) {
    trade(100, 5 * 60'000 + 1);
    live(5, 101);
    EXPECT_DOUBLE_EQ(draw(), 101);
    buffer.resetSequences();
    EXPECT_DOUBLE_EQ(draw(), 100);
    trade(102, 5 * 60'000 + 2);
    EXPECT_DOUBLE_EQ(draw(), 102);
    seq = 0;
    live(5, 100);
    EXPECT_EQ(requests, 1);
    EXPECT_DOUBLE_EQ(draw(), 100);
}

// Review 4 (ii): a set, replaced or cleared candle source asks for a frame by itself (auto
// price scale off, no later trade or candle event).
TEST_F(LineReadsTheBuffer, AReplacedOrClearedSourceAsksForAFrameAndDrawsIt) {
    trade(100, 5 * 60'000 + 1);
    live(5, 101);
    EXPECT_DOUBLE_EQ(draw(), 101);
    CandleSeriesBuffer other;
    other.applyUpdate(kSym, kTfMs, bar(5, 110, false), 1, false);
    chart::CandleBufferSource otherSource;
    otherSource.setBuffer(&other);
    c.setCandleSource(&otherSource);
    EXPECT_EQ(requests, 1);
    EXPECT_DOUBLE_EQ(draw(), 110);
    c.setCandleSource(nullptr);
    EXPECT_EQ(requests, 1);
    EXPECT_DOUBLE_EQ(draw(), 100) << "no buffer: the newest trade";
}

// Review 4 (iii): a selection reset (symbol or timeframe selection) asks for a frame.
TEST_F(LineReadsTheBuffer, ASelectionResetAsksForAFrameAndDrawsTheFallback) {
    trade(100, 5 * 60'000 + 1);
    live(5, 101);
    EXPECT_DOUBLE_EQ(draw(), 101);
    buffer.resetSeriesForSelection(kSym, kTfMs);
    EXPECT_EQ(requests, 1);
    EXPECT_DOUBLE_EQ(draw(), 100);
}

TEST_F(LineReadsTheBuffer, AnotherStreamsCandlesNeverMoveTheLine) {
    live(5, 101);
    EXPECT_DOUBLE_EQ(draw(), 101);
    buffer.applyUpdate(QStringLiteral("ETH-USD"), kTfMs, bar(5, 99, false), 1, false);
    Bar second = bar(5, 98, false);
    second.timeStartMs = 5 * 60'000 + 59'000;
    second.timeEndMs = second.timeStartMs + 1000;
    buffer.applyUpdate(kSym, 1000, second, 1, false); // the same symbol at another timeframe
    EXPECT_EQ(requests, 0);
    EXPECT_DOUBLE_EQ(draw(), 101);
}

TEST_F(LineReadsTheBuffer, OnlyAChangedLineAsksForAFrame) {
    trade(100, 5 * 60'000 + 1);
    draw();
    live(5, 101);
    EXPECT_EQ(requests, 1);
    draw();
    live(5, 101); // a volume-only update
    EXPECT_EQ(requests, 0);
    live(5, 102);
    EXPECT_EQ(requests, 1);
}
