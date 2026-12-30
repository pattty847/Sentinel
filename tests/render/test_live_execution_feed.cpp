// Synthetic exchange rows only. The source emits on the GUI thread, as the
// queued remote client does. Actual feed work and return delivery cross threads.
#include "datasources/LiveExecutionFeed.hpp"
#include "datasources/LiveExecutionSession.hpp"
#include "datasources/IGridDataSource.hpp"
#include "protocol/SentinelStreamClientParseHelpers.hpp"
#include "chart/feeds/TradeBubbleFeed.hpp"
#include <gtest/gtest.h>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>
#include <algorithm>
#include <limits>
#include <map>
#include <set>

struct LiveExecutionFeedTest {
    static void tick(LiveExecutionFeed& feed) { feed.onClock(); }
};

namespace {
using Feed = LiveExecutionFeed;
using History = Feed::History;
using Problem = Feed::Problem;
using Stream = Feed::Stream;
using Range = Feed::IdRange;
using Window = Feed::Window;
using Slot = Feed::Slot;
using Coverage = sentinel::marketdata::TickCoverage;
using Page = protocol::tradewire::Page;
using Row = protocol::tradewire::Row;
constexpr int64_t Now = 1'767'225'600'789;
constexpr int64_t Hour = 3'600'000;

bool until(auto predicate) {
    QElapsedTimer hang;
    hang.start();
    while (!predicate() && hang.elapsed() < 15'000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    return predicate();
}

Row row(uint64_t id, int64_t ms = Now) {
    return {std::to_string(id), ms, double(7'000'000 + id % 1000) / 100,
            double(10 + id % 7) / 100'000'000, id % 2 ? AggressorSide::Sell : AggressorSide::Buy, 1};
}
Trade trade(const Row& r) {
    return {std::chrono::system_clock::time_point{std::chrono::milliseconds(r.exchangeMs)},
            "BTC-USD", r.id, r.side, r.price, r.size};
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

struct SilentSource : IGridDataSource {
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
};

struct Source : SilentSource {
    std::vector<Request> requests;
    std::set<quint64> ids;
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

struct LiveExecutions : testing::Test {
    int64_t utc = Now + 1, steady = 0;
    Feed::Clock clock{[this] { return utc; }, [this] { return steady; }};
    std::unique_ptr<Source> source = std::make_unique<Source>();
    std::unique_ptr<Feed> feed = std::make_unique<Feed>(source.get(), nullptr, clock);
    std::map<uint64_t, Slot> bars;
    Feed::Publication last;
    size_t publications = 0, evictions = 0;
    void SetUp() override {
        QObject::connect(feed.get(), &Feed::changed, feed.get(), [this](Feed::Publication update) {
            EXPECT_EQ(QThread::currentThread(), QCoreApplication::instance()->thread());
            if (last) {
                EXPECT_GT(update->revision, last->revision);
                EXPECT_GE(update->generation, last->generation);
                if (update->generation != last->generation) EXPECT_TRUE(update->reset);
            }
            if (update->reset) bars.clear();
            for (const auto range : update->evicted) {
                ++evictions;
                bars.erase(bars.lower_bound(range.first / update->ticks),
                           bars.upper_bound(range.last / update->ticks));
            }
            std::optional<uint64_t> prior;
            for (const auto& slot : update->changed) {
                if (prior) EXPECT_GT(slot.key, *prior);
                EXPECT_EQ(slot.expected, update->ticks);
                EXPECT_TRUE(slot.observed || slot.conflicts);
                EXPECT_EQ(slot.prices.has_value(), slot.observed > 0);
                bars[slot.key] = slot;
                prior = slot.key;
            }
            EXPECT_LE(bars.size(), 25'000u);
            EXPECT_LE(update->status.retained, 250'000u);
            EXPECT_LE(update->status.requests, Feed::MaxRequests);
            last = std::move(update);
            ++publications;
        });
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
    void open(uint32_t ticks = 10, quint64 generation = 1) {
        emit source->connectionStatusChanged(true);
        ASSERT_TRUE(feed->confirmBtcLease(generation, ticks));
    }
    void live(uint64_t id, int64_t ms = Now) { emit source->tradeReceived(trade(row(id, ms))); }
    void prime(uint64_t lastId = 12) {
        open();
        live(lastId);
        ASSERT_TRUE(requested(1));
        auto page = source->requests.back().page();
        for (uint64_t i = 0; i <= lastId; ++i) page.rows.push_back(row(i));
        source->respond(std::move(page));
        ASSERT_TRUE(until([&] { return last && last->status.stream == Stream::Live; }));
    }
};

TEST_F(LiveExecutions, OnlyHeldLeaseActivatesAndRetunesKeepOneWireSlot) {
    EXPECT_FALSE(feed->confirmBtcLease(1, 10));
    emit source->connectionStatusChanged(true);
    emit source->subscriptionAcknowledged("BTC-USD");
    live(1);
    advance(Feed::TimeoutMs);
    EXPECT_TRUE(source->requests.empty());
    EXPECT_FALSE(feed->confirmBtcLease(0, 10));
    EXPECT_FALSE(feed->confirmBtcLease(1, 250));
    ASSERT_TRUE(feed->confirmBtcLease(1, 10));
    ASSERT_TRUE(requested(1));
    const auto old = source->requests.front();
    EXPECT_EQ(old.window, (Window{utc - 180'000, utc}));
    ASSERT_TRUE(feed->retune(2, 100));
    ASSERT_TRUE(feed->retune(3, 10));
    EXPECT_FALSE(feed->retune(2, 1000));
    ASSERT_TRUE(until([&] { return last && last->generation == 3; }));
    EXPECT_TRUE(last->reset);
    EXPECT_EQ(source->requests.size(), 1u);
    auto late = old.page();
    late.rows.push_back(row(999));
    source->respond(std::move(late));
    ASSERT_TRUE(requested(2));
    EXPECT_NE(source->requests.back().id, old.id);
    EXPECT_TRUE(bars.empty());
    emit source->tradeHistoryFailed(old.id, "stale");
    auto page = source->requests.back().page();
    page.rows.push_back(row(0));
    source->respond(std::move(page));
    ASSERT_TRUE(history(History::Ready));
    EXPECT_EQ(last->status.stream, Stream::Syncing);
    ASSERT_EQ(bars.size(), 1u);
    EXPECT_EQ(bars.at(0).coverage, Coverage::Incomplete);
    live(0);
    ASSERT_TRUE(until([&] { return last->status.stream == Stream::Live; }));
    EXPECT_EQ(bars.at(0).coverage, Coverage::Forming);
    feed->stop();
    EXPECT_EQ(last->status.stream, Stream::Stopped);
    EXPECT_TRUE(bars.empty());
    emit source->subscriptionAcknowledged("BTC-USD");
    emit source->connectionStatusChanged(true);
    live(1);
    advance(Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 2u);
    EXPECT_FALSE(feed->retune(4, 10));
    EXPECT_FALSE(feed->confirmBtcLease(3, 10));
}

TEST_F(LiveExecutions, DistinctSlotUpdatesAndImmutableRetune) {
    ASSERT_NO_FATAL_FAILURE(prime());
    const auto first = last;
    ASSERT_EQ(first->changed.size(), 2u);
    EXPECT_TRUE(bars.at(0).complete());
    EXPECT_EQ(bars.at(1).coverage, Coverage::Forming);
    for (uint64_t id = 13; id <= 20; ++id) live(id);
    ASSERT_TRUE(until([&] { return bars.contains(2); }));
    EXPECT_EQ(last->changed.size(), 2u);
    EXPECT_TRUE(bars.at(1).complete());
    EXPECT_EQ(bars.at(2).coverage, Coverage::Forming);
    EXPECT_EQ(first->changed.back().observed, 3u);
    ASSERT_TRUE(feed->retune(2, 100));
    ASSERT_TRUE(until([&] { return last->generation == 2; }));
    EXPECT_TRUE(last->reset);
    ASSERT_EQ(bars.size(), 1u);
    EXPECT_EQ(bars.at(0).observed, 21u);
    EXPECT_EQ(bars.at(0).coverage, Coverage::Forming);
    EXPECT_EQ(source->requests.size(), 1u);
}

TEST_F(LiveExecutions, LiveAndHistoryUseIdenticalMillisecondsSidesAndScaledPrices) {
    open();
    nlohmann::json message{{"product_id", "BTC-USD"}, {"trade_id", "0"}, {"time", "2026-01-01T00:00:00.789600Z"},
                           {"side", "sell"}, {"price", 70'000.29}, {"size", 0.00000029}};
    const auto maker = protocol::clientparse::parseTrade(message);
    EXPECT_EQ(maker.side, AggressorSide::Buy);
    emit source->tradeReceived(maker);
    message["trade_id"] = "1";
    message["side_basis"] = "aggressor";
    const auto aggressor = protocol::clientparse::parseTrade(message);
    EXPECT_EQ(aggressor.side, AggressorSide::Sell);
    emit source->tradeReceived(aggressor);
    ASSERT_TRUE(requested(1));
    auto page = source->requests.back().page();
    page.rows = {{"0", Now, 70'000.29, 0.00000029, AggressorSide::Buy, 1},
                 {"1", Now, 70'000.29, 0.00000029, AggressorSide::Sell, 1}};
    source->respond(page);
    ASSERT_TRUE(until([&] { return last->status.stream == Stream::Live; }));
    ASSERT_TRUE(bars.at(0).prices);
    EXPECT_EQ(bars.at(0).prices->firstMs, Now);
    EXPECT_EQ(bars.at(0).prices->open, 7'000'029);
    EXPECT_EQ(bars.at(0).observed, 2u);
    EXPECT_EQ(bars.at(0).volume, 58);
    chart::TradeBubbleFeed bubbles;
    bubbles.append(maker);
    bubbles.append(aggressor);
    EXPECT_EQ(bubbles.appendHistory(page), 0u);
    const auto samples = bubbles.tradeBubbleRenderFrame()->tape->samples();
    ASSERT_EQ(samples.size(), 2u);
    EXPECT_EQ(samples[0].timeMs, Now);
    EXPECT_EQ(samples[1].side, AggressorSide::Sell);
}

TEST_F(LiveExecutions, CrossProductRepeatCannotQuarantineBtc) {
    ASSERT_NO_FATAL_FAILURE(prime(9));
    auto other = trade(row(0));
    other.product_id = "ETH-USD";
    other.price += 10;
    emit source->tradeReceived(other);
    live(10);
    ASSERT_TRUE(until([&] { return bars.contains(1); }));
    EXPECT_TRUE(bars.at(0).complete());
    EXPECT_EQ(bars.at(0).conflicts, 0u);
    EXPECT_EQ(last->status.retained, 11u);
}

TEST_F(LiveExecutions, MalformedRowsDoNotCountOrCertifyCoverage) {
    open();
    live(0);
    ASSERT_TRUE(requested(1));
    auto page = source->requests.back().page();
    page.rows.push_back(row(0));
    for (const auto& id : {"", "01", " 1", "1 ", "-1", "+1", "1.0", "1x", "0x1"}) {
        auto invalid = row(1);
        invalid.id = id;
        page.rows.push_back(invalid);
    }
    auto invalid = row(1);
    invalid.id = std::string("1\0", 2);
    page.rows.push_back(invalid);
    for (const auto side : {AggressorSide::Unknown, AggressorSide(41)}) {
        invalid = row(1);
        invalid.side = side;
        page.rows.push_back(invalid);
    }
    invalid = row(1);
    invalid.count = 2;
    page.rows.push_back(invalid);
    invalid.count = 0;
    page.rows.push_back(invalid);
    for (double d : {0., -1., 0.000000001, 1.000000001, 1e300,
                     std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
        invalid = row(1);
        invalid.price = d;
        page.rows.push_back(invalid);
        invalid = row(1);
        invalid.size = d;
        page.rows.push_back(invalid);
    }
    invalid = row(1);
    invalid.price = std::nextafter(70'000.29, 1.);
    page.rows.push_back(invalid);
    invalid = row(1);
    invalid.size = std::nextafter(0.00000029, 1.);
    page.rows.push_back(invalid);
    page.rows.push_back(row(1, page.endMs));
    const size_t rejected = page.rows.size() - 1;
    page.rows.push_back(row(0)); // agreeing repeat still counts exactly once
    source->respond(std::move(page));
    ASSERT_TRUE(history(History::Partial));
    EXPECT_FALSE(last->status.coverage);
    EXPECT_TRUE(last->status.uncertain);
    EXPECT_EQ(last->status.rejected, rejected);
    EXPECT_EQ(last->status.stream, Stream::Live);
    EXPECT_EQ(last->status.retained, 1u);
    ASSERT_EQ(bars.size(), 1u);
    EXPECT_EQ(bars.at(0).observed, 1u);
    auto badLive = trade(row(1));
    badLive.timestamp = {};
    emit source->tradeReceived(badLive);
    badLive = trade(row(1));
    badLive.side = AggressorSide::Unknown;
    emit source->tradeReceived(badLive);
    ASSERT_TRUE(until([&] { return last->status.rejected == rejected + 2; }));
    EXPECT_EQ(last->status.retained, 1u);
}

TEST_F(LiveExecutions, DisconnectDuringRequestRetiresEverythingUntilFreshLeaseAndAgreement) {
    open();
    live(100);
    ASSERT_TRUE(requested(1));
    auto old = source->requests.back().page();
    old.rows.push_back(row(100));
    emit source->connectionStatusChanged(false);
    ASSERT_TRUE(last);
    EXPECT_EQ(last->status.stream, Stream::Disconnected);
    EXPECT_FALSE(feed->confirmBtcLease(2, 10));
    emit source->connectionStatusChanged(true);
    emit source->subscriptionAcknowledged("BTC-USD");
    live(200);
    advance(Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 1u);
    ASSERT_TRUE(feed->confirmBtcLease(2, 10));
    live(3);
    ASSERT_TRUE(requested(2));
    source->respond(old);
    emit source->tradeHistoryFailed(old.req, "late failure");
    auto fresh = source->requests.back().page();
    fresh.rows = {row(0), row(1)};
    source->respond(std::move(fresh));
    ASSERT_TRUE(until([&] { return last->generation == 2 && last->status.loadingAfter == 1; }));
    EXPECT_EQ(last->status.stream, Stream::Syncing);
    ASSERT_EQ(bars.size(), 1u);
    EXPECT_EQ(bars.at(0).observed, 2u);
    EXPECT_EQ(bars.at(0).coverage, Coverage::Loading);
    advance(250);
    ASSERT_TRUE(requested(3));
    EXPECT_EQ(source->requests.back().window, (Window{Now, Now + 1}));
    auto overlap = source->requests.back().page();
    overlap.rows = {row(2), row(3)};
    source->respond(std::move(overlap));
    ASSERT_TRUE(until([&] { return last->status.stream == Stream::Live; }));
    EXPECT_EQ(bars.at(0).observed, 4u);
    EXPECT_EQ(bars.at(0).coverage, Coverage::Forming);
    EXPECT_FALSE(last->status.loadingAfter);
    emit source->subscriptionRefused("ETH-USD", 1, "unrelated");
    EXPECT_EQ(last->status.stream, Stream::Live);
    emit source->subscriptionRefused("BTC-USD", 1, "limit");
    EXPECT_EQ(last->status.stream, Stream::Revoked);
    EXPECT_TRUE(bars.empty());
    emit source->subscriptionAcknowledged("BTC-USD");
    live(4);
    advance(Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 3u);
}

TEST_F(LiveExecutions, ReconnectWithoutProofNeverSplicesTheTwoStreams) {
    ASSERT_NO_FATAL_FAILURE(prime());
    emit source->connectionStatusChanged(false);
    emit source->connectionStatusChanged(true);
    ASSERT_TRUE(feed->confirmBtcLease(2, 10));
    live(10);
    ASSERT_TRUE(requested(2));
    auto page = source->requests.back().page();
    page.rows.push_back(row(0));
    source->respond(std::move(page));
    for (unsigned round = 0; round < 2; ++round) {
        ASSERT_TRUE(until([&] { return last->generation == 2 && last->status.requests == round + 2; }));
        EXPECT_EQ(last->status.stream, Stream::Syncing);
        EXPECT_EQ(last->status.retained, 1u);
        advance(round == 0 ? 250 : 1000);
        ASSERT_TRUE(requested(round + 3));
        source->respond(source->requests.back().page());
    }
    ASSERT_TRUE(until([&] { return last->status.problem == Problem::NoOverlap; }));
    EXPECT_EQ(last->status.stream, Stream::Unavailable);
    EXPECT_FALSE(last->status.loadingAfter);
    ASSERT_EQ(bars.size(), 1u);
    EXPECT_EQ(bars.at(0).observed, 1u);
    EXPECT_EQ(bars.at(0).coverage, Coverage::Incomplete);
    advance(Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 4u);
    EXPECT_FALSE(feed->retune(3, 100));
}

TEST_F(LiveExecutions, ADisagreementInvalidatesTheSeamEvenWithAnotherMatch) {
    open();
    live(0);
    live(1);
    live(2);
    ASSERT_TRUE(requested(1));
    auto page = source->requests.back().page();
    page.rows = {row(0), row(1)};
    page.rows.back().side = AggressorSide::Buy;
    source->respond(std::move(page));
    ASSERT_TRUE(until([&] { return last->status.problem == Problem::ConflictingOverlap; }));
    EXPECT_EQ(last->status.stream, Stream::Unavailable);
    EXPECT_EQ(last->status.retained, 2u);
    ASSERT_EQ(bars.size(), 1u);
    EXPECT_EQ(bars.at(0).coverage, Coverage::Conflict);
    EXPECT_EQ(bars.at(0).observed, 1u);
    EXPECT_EQ(bars.at(0).volume, 10);
    EXPECT_EQ(bars.at(0).prices->lastId, 0u);
}

TEST_F(LiveExecutions, CanonicalButUnsafeIdsAndReportedDiscontinuitiesStopTheFeed) {
    constexpr auto edge = ((uint64_t{1} << 53) / 1'000'000 - 48'000) * 1000;
    EXPECT_TRUE(LiveExecutionSession::safeId(edge - 1));
    EXPECT_FALSE(LiveExecutionSession::safeId(edge));
    EXPECT_FALSE(LiveExecutionSession::safeId(UINT64_MAX));
    ASSERT_NO_FATAL_FAILURE(prime(1));
    live(edge - 1, Now - Hour);
    ASSERT_TRUE(until([&] { return last->status.extent && last->status.extent->last == edge - 1; }));
    EXPECT_EQ(last->status.history, History::Partial);
    ASSERT_EQ(bars.size(), 2u);
    EXPECT_EQ(bars.rbegin()->second.coverage, Coverage::Incomplete);
    EXPECT_EQ(source->requests.size(), 1u);
    live(edge);
    ASSERT_TRUE(until([&] { return last->status.problem == Problem::UnsafePosition; }));
    EXPECT_EQ(last->status.stream, Stream::Unavailable);
    ASSERT_TRUE(feed->confirmBtcLease(2, 10));
    auto overflow = trade(row(0));
    overflow.trade_id = "18446744073709551616";
    emit source->tradeReceived(overflow);
    ASSERT_TRUE(until([&] { return last->generation == 2 && last->status.problem == Problem::UnsafePosition; }));
    ASSERT_TRUE(feed->confirmBtcLease(3, 10));
    feed->sequenceDiscontinuity();
    EXPECT_EQ(last->status.problem, Problem::Discontinuity);
    EXPECT_TRUE(last->reset);
    EXPECT_TRUE(bars.empty());
    EXPECT_FALSE(feed->retune(4, 100));
}

TEST_F(LiveExecutions, RejectsUncorrelatedPagesAndSeparatesRefusalsFromTransportFailures) {
    open();
    ASSERT_TRUE(requested(1));
    const auto request = source->requests.back();
    auto wrong = request.page();
    wrong.rows.push_back(row(99));
    wrong.symbol = "ETH-USD";
    source->respond(wrong);
    wrong.symbol = "BTC-USD";
    ++wrong.startMs;
    source->respond(wrong);
    --wrong.startMs;
    ++wrong.endMs;
    source->respond(wrong);
    --wrong.endMs;
    ++wrong.req;
    source->respond(wrong);
    source->respond(request.page("refused", "unknown symbol"));
    ASSERT_TRUE(history(History::Refused));
    EXPECT_EQ(last->status.pageStatus, "refused");
    EXPECT_EQ(last->status.reason, "unknown symbol");
    EXPECT_FALSE(last->status.coverage);
    EXPECT_TRUE(bars.empty());
    advance(Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 1u);

    ASSERT_TRUE(feed->retune(2, 100));
    ASSERT_TRUE(requested(2));
    emit source->tradeHistoryFailed(source->requests.back().id, "chunk decode backlog is full");
    ASSERT_TRUE(history(History::Failed));
    EXPECT_EQ(last->status.reason, "chunk decode backlog is full");
    EXPECT_TRUE(last->status.pageStatus.empty());
    ASSERT_TRUE(feed->retune(3, 1000));
    ASSERT_TRUE(requested(3));
    auto invalid = source->requests.back().page();
    invalid.coveredToMs = invalid.endMs + 1;
    invalid.rows.push_back(row(0));
    source->respond(std::move(invalid));
    ASSERT_TRUE(history(History::Invalid));
    EXPECT_TRUE(bars.empty());
    ASSERT_TRUE(feed->retune(4, 100));
    ASSERT_TRUE(requested(4));
    auto oversized = source->requests.back().page();
    oversized.rows.resize(protocol::SentinelProtocol::kTradeHistoryMaxTrades + 1, row(0));
    source->respond(std::move(oversized));
    ASSERT_TRUE(until([&] { return last->generation == 4 && last->status.history == History::Invalid; }));
    EXPECT_TRUE(bars.empty());
}

TEST_F(LiveExecutions, BusyAndBuildingBackOffWhilePublishingUsefulRows) {
    open();
    live(0);
    ASSERT_TRUE(requested(1));
    const auto window = source->requests.front().window;
    source->respond(source->requests.back().page("refused", "busy"));
    ASSERT_TRUE(history(History::Busy));
    EXPECT_FALSE(last->status.coverage);
    advance(249);
    EXPECT_EQ(source->requests.size(), 1u);
    advance(1);
    ASSERT_TRUE(requested(2));
    EXPECT_EQ(source->requests.back().window, window);
    auto warming = source->requests.back().page("building");
    warming.coveredFromMs = Now;
    warming.rows.push_back(row(0));
    source->respond(std::move(warming));
    ASSERT_TRUE(history(History::Building));
    ASSERT_EQ(bars.size(), 1u);
    EXPECT_EQ(bars.at(0).coverage, Coverage::Forming);
    EXPECT_EQ(last->status.coverage, (Window{Now, Now + 1}));
    advance(999);
    EXPECT_EQ(source->requests.size(), 2u);
    advance(1);
    ASSERT_TRUE(requested(3));
    EXPECT_EQ(source->requests.back().window, window);
    auto settled = source->requests.back().page();
    settled.rows.push_back(row(0));
    source->respond(std::move(settled));
    ASSERT_TRUE(until([&] { return last->status.pageStatus == "complete"; }));
    EXPECT_EQ(last->status.stream, Stream::Live);
    EXPECT_EQ(last->status.retained, 1u);
    EXPECT_FALSE(last->status.loadingBefore);
    EXPECT_FALSE(last->status.loadingAfter);
    advance(Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 3u);
}

TEST_F(LiveExecutions, BusyRetriesAreFiniteAndAnOldTimerCannotStartANewDemand) {
    open();
    ASSERT_TRUE(requested(1));
    source->respond(source->requests.back().page("refused", "busy"));
    ASSERT_TRUE(history(History::Busy));
    ASSERT_TRUE(feed->retune(2, 100));
    ASSERT_TRUE(requested(2));
    advance(250);
    ASSERT_EQ(source->requests.size(), 2u);
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        source->respond(source->requests.back().page("refused", "busy"));
        if (attempt == 2) break;
        ASSERT_TRUE(until([&] { return last->status.history == History::Busy && last->status.requests == attempt + 2; }));
        advance(attempt == 0 ? 250 : 1000);
        ASSERT_TRUE(requested(3 + attempt));
    }
    ASSERT_TRUE(history(History::Exhausted));
    EXPECT_EQ(last->status.reason, "busy");
    EXPECT_FALSE(last->status.loadingBefore);
    advance(10 * Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 4u);
    feed->revokeLease();
    EXPECT_EQ(last->status.stream, Stream::Revoked);
    EXPECT_FALSE(feed->retune(3, 1000));
}

TEST_F(LiveExecutions, SizeRefusalsSplitStrictlyNewestFirstAndStopAtOneMillisecond) {
    open();
    ASSERT_TRUE(requested(1));
    for (unsigned n = 1; n < Feed::MaxRequests; ++n) {
        const auto prior = source->requests.back();
        source->respond(prior.page("refused", n % 2 ? "trade history exceeds 100000 trades"
                                                   : "trade history frame exceeds 48 MiB cap"));
        const auto width = prior.window.to - prior.window.from;
        if (width == 1) break;
        ASSERT_TRUE(requested(n + 1));
        EXPECT_EQ(source->requests.back().window, (Window{prior.window.from + width / 2, prior.window.to}));
    }
    ASSERT_TRUE(history(History::Refused));
    const auto end = source->requests.back().window;
    EXPECT_EQ(end.to - end.from, 1);
    EXPECT_FALSE(last->status.loadingBefore);
    const auto count = source->requests.size();
    advance(10 * Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), count);
}

TEST_F(LiveExecutions, SplitSiblingsDoNotLoseSharedMillisecondsOrDelayTheFirstSlot) {
    utc = 4;
    open();
    live(3, 3);
    ASSERT_TRUE(requested(1));
    source->respond(source->requests.back().page("refused", "trade history exceeds 100000 trades"));
    ASSERT_TRUE(requested(2));
    EXPECT_EQ(source->requests.back().window, (Window{2, 4}));
    auto newer = source->requests.back().page();
    newer.rows = {row(2, 2), row(3, 3)};
    source->respond(std::move(newer));
    ASSERT_TRUE(requested(3));
    EXPECT_EQ(source->requests.back().window, (Window{0, 2}));
    ASSERT_EQ(bars.size(), 1u);
    EXPECT_EQ(bars.at(0).observed, 2u);
    EXPECT_EQ(bars.at(0).coverage, Coverage::Loading);
    EXPECT_EQ(last->status.loadingBefore, 2u);
    auto older = source->requests.back().page();
    older.rows = {row(1, 1), row(0, 1)};
    source->respond(std::move(older));
    ASSERT_TRUE(history(History::Ready));
    EXPECT_EQ(bars.at(0).observed, 4u);
    EXPECT_EQ(bars.at(0).prices->firstMs, 1);
    EXPECT_EQ(bars.at(0).coverage, Coverage::Forming);
    EXPECT_FALSE(last->status.loadingBefore);
}

TEST_F(LiveExecutions, BranchingSizeRefusalsHaveATotalPageBudget) {
    open();
    for (unsigned n = 1; n <= Feed::MaxRequests; ++n) {
        ASSERT_TRUE(requested(n));
        const auto next = source->requests.back();
        const auto width = next.window.to - next.window.from;
        source->respond(width > 1 ? next.page("refused", "trade history exceeds 100000 trades") : next.page());
    }
    ASSERT_TRUE(history(History::Exhausted));
    advance(Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), Feed::MaxRequests);
    EXPECT_FALSE(last->status.loadingBefore);
}

TEST_F(LiveExecutions, LostReplyFreesTheWireSlotButDoesNotTimeoutTheReplacement) {
    open();
    ASSERT_TRUE(requested(1));
    const auto stale = source->requests.front();
    advance(1000);
    feed->stop();
    ASSERT_TRUE(feed->confirmBtcLease(2, 100));
    ASSERT_TRUE(until([&] { return last->generation == 2; }));
    advance(Feed::TimeoutMs - 1001);
    EXPECT_EQ(source->requests.size(), 1u);
    advance(1);
    ASSERT_TRUE(requested(2));
    source->respond(stale.page("refused", "busy"));
    emit source->tradeHistoryFailed(stale.id, "old");
    advance(Feed::TimeoutMs - 1);
    EXPECT_EQ(last->status.history, History::Loading);
    advance(1);
    ASSERT_TRUE(history(History::TimedOut));
    EXPECT_EQ(last->status.stream, Stream::Syncing);
    EXPECT_FALSE(last->status.loadingBefore);
    ASSERT_TRUE(feed->retune(3, 10));
    ASSERT_TRUE(requested(3));
    auto page = source->requests.back().page();
    page.rows.push_back(row(0));
    source->respond(std::move(page));
    ASSERT_TRUE(history(History::Ready));
    EXPECT_EQ(last->status.retained, 1u);
}

TEST_F(LiveExecutions, SilentDefaultSourceStillExpiresAndIdsAreUniqueAcrossInstances) {
    open();
    ASSERT_TRUE(requested(1));
    Source other;
    Feed another(&other, nullptr, clock);
    emit other.connectionStatusChanged(true);
    ASSERT_TRUE(another.confirmBtcLease(1, 10));
    ASSERT_TRUE(until([&] { return !other.requests.empty(); }));
    EXPECT_NE(other.requests[0].id, source->requests[0].id);
    SilentSource silent;
    Feed consumer(&silent, nullptr, clock);
    Feed::Publication updated;
    QObject::connect(&consumer, &Feed::changed, &consumer, [&](Feed::Publication d) { updated = std::move(d); });
    emit silent.connectionStatusChanged(true);
    ASSERT_TRUE(consumer.confirmBtcLease(1, 10));
    ASSERT_TRUE(until([&] { return updated && updated->status.history == History::Loading; }));
    LiveExecutionFeedTest::tick(consumer);
    steady += Feed::TimeoutMs;
    LiveExecutionFeedTest::tick(consumer);
    ASSERT_TRUE(until([&] { return updated->status.history == History::TimedOut; }));
    EXPECT_EQ(updated->status.requests, 1u);
}

TEST_F(LiveExecutions, InteriorHolesStayPartialThroughTwoCoalescedRetriesThenLateEndpointsRepair) {
    open();
    live(32);
    ASSERT_TRUE(requested(1));
    auto page = source->requests.back().page();
    int64_t knownVolume = 0;
    for (int id = 32; id >= 0; --id) {
        if (id == 10 || id == 13 || (id >= 19 && id <= 29)) continue;
        page.rows.push_back(row(id)); // identical millisecond, reverse wire id order
        if (id >= 10 && id < 20) knownVolume += 10 + id % 7;
    }
    source->respond(std::move(page));
    ASSERT_TRUE(until([&] { return last->status.requests == 2; }));
    ASSERT_EQ(bars.size(), 3u);
    EXPECT_FALSE(bars.contains(2));
    const auto later = bars.at(3);
    EXPECT_EQ(later.coverage, Coverage::Forming);
    const auto partial = bars.at(1);
    ASSERT_TRUE(partial.prices);
    EXPECT_FALSE(partial.firstPresent);
    EXPECT_FALSE(partial.lastPresent);
    EXPECT_EQ(partial.observed, 7u);
    EXPECT_EQ(partial.volume, knownVolume);
    EXPECT_EQ(partial.prices->firstId, 11u);
    EXPECT_EQ(partial.prices->lastId, 18u);
    EXPECT_EQ(partial.prices->open, 7'000'011);
    EXPECT_EQ(partial.prices->low, 7'000'011);
    EXPECT_EQ(partial.prices->high, 7'000'018);
    EXPECT_EQ(partial.prices->close, 7'000'018);
    EXPECT_EQ(partial.coverage, Coverage::Incomplete);
    for (unsigned round = 0; round < 2; ++round) {
        advance(round == 0 ? 250 : 1000);
        ASSERT_TRUE(requested(2 + round));
        EXPECT_EQ(source->requests.back().window, (Window{Now, Now + 1}));
        EXPECT_EQ(bars.at(1), partial);
        source->respond(source->requests.back().page());
        if (!round) ASSERT_TRUE(until([&] { return last->status.requests == 3; }));
    }
    ASSERT_TRUE(history(History::Partial));
    EXPECT_EQ(last->status.pageStatus, "complete");
    EXPECT_TRUE(last->status.uncertain);
    EXPECT_FALSE(last->status.loadingBefore);
    EXPECT_FALSE(last->status.loadingAfter);
    advance(Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 3u);
    for (int id = 29; id >= 19; --id) live(id);
    live(13);
    live(10);
    ASSERT_TRUE(until([&] { return bars.contains(2) && bars.at(1).complete(); }));
    EXPECT_EQ(last->changed.size(), 2u);
    EXPECT_EQ(bars.at(1).prices->open, 7'000'010);
    EXPECT_EQ(bars.at(1).prices->close, 7'000'019);
    EXPECT_TRUE(bars.at(2).complete());
    EXPECT_EQ(bars.at(3), later);
    live(40);
    ASSERT_TRUE(until([&] { return bars.contains(4); }));
    EXPECT_EQ(bars.at(3).coverage, Coverage::Incomplete);
    EXPECT_EQ(bars.at(4).coverage, Coverage::Forming);
    EXPECT_EQ(last->changed.size(), 2u);
}

TEST_F(LiveExecutions, ValidDisagreementWithdrawsKnownEndpointsAndNeverCountsQuarantineTwice) {
    ASSERT_NO_FATAL_FAILURE(prime(9));
    const auto original = bars.at(0);
    auto first = row(0), lastRow = row(9);
    first.price += 1;
    ++lastRow.exchangeMs;
    emit source->tradeReceived(trade(first));
    emit source->tradeReceived(trade(lastRow));
    live(0);
    live(9);
    ASSERT_TRUE(until([&] { return bars.at(0).conflicts == 2; }));
    const auto partial = bars.at(0);
    EXPECT_EQ(partial.coverage, Coverage::Conflict);
    EXPECT_EQ(partial.volume, original.volume - 10 - 12);
    EXPECT_EQ(partial.prices->open, 7'000'001);
    EXPECT_EQ(partial.prices->close, 7'000'008);
    EXPECT_FALSE(partial.firstPresent);
    EXPECT_FALSE(partial.lastPresent);
    for (int id = 1; id < 9; ++id) {
        auto r = row(id);
        r.size = 1.;
        emit source->tradeReceived(trade(r));
    }
    ASSERT_TRUE(until([&] { return bars.at(0).conflicts == 10; }));
    EXPECT_EQ(last->status.retained, 10u);
    EXPECT_EQ(bars.at(0).observed, 0u);
    EXPECT_FALSE(bars.at(0).prices);
    EXPECT_EQ(bars.at(0).volume, 0);
    EXPECT_EQ(bars.at(0).coverage, Coverage::Conflict);
}

TEST_F(LiveExecutions, InvertedExchangeTimesUseBothBoundsAndOnlyRepairAffectedBars) {
    ASSERT_NO_FATAL_FAILURE(prime(9));
    live(11, Now - 2000);
    live(13, Now - 1000);
    ASSERT_TRUE(until([&] { return last->status.requests == 2; }));
    EXPECT_EQ(bars.at(1).coverage, Coverage::Incomplete);
    advance(250);
    ASSERT_TRUE(requested(2));
    EXPECT_EQ(source->requests.back().window, (Window{Now - 2000, Now + 1}));
    auto repairs = source->requests.back().page("partial");
    repairs.coveredFromMs = Now - 1500;
    repairs.coveredToMs = Now;
    repairs.rows = {row(12, Now - 2000), row(10, Now - 1500)};
    source->respond(std::move(repairs));
    ASSERT_TRUE(until([&] { return bars.at(1).coverage == Coverage::Forming; }));
    EXPECT_EQ(last->status.coverage, (Window{Now - 1500, Now}));
    EXPECT_EQ(last->status.history, History::Partial);
    EXPECT_EQ(last->changed.size(), 1u);
    EXPECT_EQ(bars.at(1).prices->firstMs, Now - 1500);
    EXPECT_EQ(bars.at(1).prices->close, 7'000'013);
    advance(Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 2u);
}

TEST_F(LiveExecutions, CoverageFloorDrivesOlderRequestsAndExhaustionRefreshesTheEdge) {
    open();
    live(119);
    ASSERT_TRUE(requested(1));
    auto page = source->requests.back().page();
    page.coveredFromMs = Now - 777;
    for (auto i = 103; i <= 119; ++i) page.rows.push_back(row(i));
    source->respond(std::move(page));
    ASSERT_TRUE(requested(2));
    EXPECT_EQ(source->requests.back().window, (Window{Now - 776 - Hour, Now - 776}));
    EXPECT_EQ(last->status.loadingBefore, 103u);
    EXPECT_EQ(bars.at(10).coverage, Coverage::Loading);
    EXPECT_EQ(bars.at(10).observed, 7u);
    auto unavailable = source->requests.back().page("complete");
    unavailable.coveredFromMs = unavailable.coveredToMs;
    source->respond(std::move(unavailable));
    ASSERT_TRUE(history(History::Partial));
    EXPECT_FALSE(last->status.loadingBefore);
    EXPECT_FALSE(last->status.coverage);
    EXPECT_EQ(bars.at(10).coverage, Coverage::Incomplete);
    EXPECT_TRUE(bars.at(11).complete());
    advance(Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 2u);
}

TEST_F(LiveExecutions, PressureIsExplicitAndSourceLossCancelsPendingDemand) {
    open();
    for (size_t i = 0; i <= Feed::MaxBatch; ++i) live(i);
    ASSERT_TRUE(last);
    EXPECT_EQ(last->status.problem, Problem::Pressure);
    EXPECT_EQ(last->status.stream, Stream::Unavailable);
    EXPECT_TRUE(last->reset);
    advance(Feed::TimeoutMs);
    EXPECT_TRUE(source->requests.empty());
    ASSERT_TRUE(feed->confirmBtcLease(2, 10));
    ASSERT_TRUE(requested(1));
    auto page = source->requests.back().page();
    page.rows.push_back(row(0));
    source->respond(std::move(page));
    source.reset();
    EXPECT_EQ(last->status.problem, Problem::SourceLost);
    EXPECT_TRUE(last->reset);
    advance(Feed::TimeoutMs);
    EXPECT_TRUE(bars.empty());
    EXPECT_FALSE(feed->confirmBtcLease(3, 10));
}

TEST_F(LiveExecutions, WorkerAndQueuedCallbacksCannotOutliveFeed) {
    open();
    ASSERT_TRUE(requested(1));
    auto full = source->requests.back().page();
    for (uint64_t i = 0; i < 100'000; ++i) full.rows.push_back(row(i));
    emit source->tradeHistoryReceived(std::make_shared<const Page>(std::move(full)));
    QCoreApplication::processEvents(); // may have dispatched the page to the worker
    feed.reset();
    const auto before = publications;
    live(100'000);
    emit source->connectionStatusChanged(false);
    QCoreApplication::processEvents();
    EXPECT_EQ(publications, before);
}

TEST_F(LiveExecutions, TwoHundredClosedThousandTickSlotsAppearProgressivelyAcrossPages) {
    open(1000);
    live(210'004);
    ASSERT_TRUE(requested(1));
    // Each page starts with a shared millisecond of trades, repeated in the
    // next page. Live, geometric overlap and repeated rows must all agree.
    std::optional<Row> boundary;
    const uint64_t starts[] = {140'000, 70'000, 1000};
    uint64_t end = 210'005;
    for (size_t i = 0; i < 3; ++i) {
        auto page = source->requests.back().page();
        const auto from = page.startMs;
        if (i) EXPECT_EQ(page.endMs - from, Hour);
        for (uint64_t id = starts[i]; id < end; ++id) {
            const int64_t time = id == 210'004 ? Now : from + int64_t((id - starts[i]) / 2);
            page.rows.push_back(row(id, time));
        }
        if (boundary) {
            EXPECT_EQ(boundary->exchangeMs, page.endMs - 1);
            page.rows.push_back(*boundary);
            page.rows.push_back(row(end + 1, boundary->exchangeMs));
        }
        boundary = page.rows.front();
        end = starts[i];
        source->respond(std::move(page));
        if (i < 2) {
            ASSERT_TRUE(requested(i + 2));
            EXPECT_EQ(source->requests.back().window.to, from + 1);
            EXPECT_EQ(last->status.stream, Stream::Live);
            EXPECT_EQ(bars.size(), 211 - starts[i] / 1000);
            EXPECT_EQ(last->status.loadingBefore, starts[i]);
            EXPECT_EQ(bars.at(210).coverage, Coverage::Forming);
        }
    }
    ASSERT_TRUE(history(History::Ready));
    EXPECT_EQ(last->status.retained, 209'005u);
    ASSERT_EQ(bars.size(), 210u);
    for (uint64_t k = 1; k < 210; ++k) {
        const auto& slot = bars.at(k);
        ASSERT_TRUE(slot.complete()) << k;
        EXPECT_EQ(slot.prices->firstId, k * 1000);
        EXPECT_EQ(slot.prices->lastId, k * 1000 + 999);
        EXPECT_EQ(slot.prices->open, 7'000'000);
        EXPECT_EQ(slot.prices->close, 7'000'999);
    }
    EXPECT_EQ(bars.at(210).observed, 5u);
    EXPECT_EQ(bars.at(210).coverage, Coverage::Forming);
    EXPECT_FALSE(last->status.loadingBefore);
    EXPECT_EQ(source->requests.size(), 3u);
    const auto anchor = bars.at(1);
    ASSERT_TRUE(feed->setViewport(1, Range{0, 199'999}));
    ASSERT_TRUE(requested(4));
    auto prepend = source->requests.back().page();
    ASSERT_EQ(prepend.endMs, anchor.prices->firstMs + 1);
    for (uint64_t id = 0; id < 1000; ++id) prepend.rows.push_back(row(id, prepend.endMs - 2));
    source->respond(std::move(prepend));
    ASSERT_TRUE(until([&] { return bars.contains(0); }));
    EXPECT_TRUE(bars.at(0).complete());
    EXPECT_EQ(bars.at(1), anchor);
    EXPECT_FALSE(last->reset);
    EXPECT_FALSE(last->status.loadingBefore);
}

TEST_F(LiveExecutions, ContinuousTenTickTailBeyondFortyEightThousandBarsPreservesDetachedAnchor) {
    ASSERT_NO_FATAL_FAILURE(prime(9));
    const auto anchor = bars.at(0);
    EXPECT_FALSE(feed->setViewport(0, Range{0, 999}));
    EXPECT_FALSE(feed->setViewport(1, Range{100, 0}));
    EXPECT_FALSE(feed->setViewport(1, Range{999, 200'000})); // rounds to 201 blocks
    EXPECT_FALSE(feed->setViewport(1, Range{UINT64_MAX - 1, UINT64_MAX}));
    constexpr Range pin{0, 199'999};
    constexpr uint64_t batch = 4000;
    const auto before = publications;
    for (uint64_t start = 10; start < 488'010; start += batch) {
        if (start == 200'010) ASSERT_TRUE(feed->setViewport(1, pin));
        for (auto id = start; id < start + batch; ++id) live(id, Now + int64_t(id));
        ASSERT_TRUE(until([&] { return last->status.extent && last->status.extent->last == start + batch - 1; }));
        EXPECT_FALSE(last->reset);
        EXPECT_LE(last->changed.size(), batch / 10 + 1);
        EXPECT_LE(last->evicted.size(), 1u);
        EXPECT_EQ(last->status.stream, Stream::Live);
        EXPECT_EQ(bars.at(0), anchor);
        ASSERT_TRUE(bars.rbegin()->second.complete());
    }
    EXPECT_EQ(publications - before, 122u); // one output per GUI input batch
    EXPECT_GT(evictions, 0u);
    EXPECT_EQ(last->status.detached, pin);
    EXPECT_EQ(last->status.retained, 249'010u);
    EXPECT_EQ(bars.size(), 24'901u);
    EXPECT_TRUE(bars.contains(19'999));
    EXPECT_FALSE(bars.contains(20'000));
    EXPECT_FALSE(bars.contains(43'899));
    EXPECT_TRUE(bars.contains(43'900));
    EXPECT_EQ(bars.rbegin()->first, 48'800u);
    EXPECT_EQ(source->requests.size(), 1u);

    ASSERT_TRUE(feed->retune(2, 1000));
    ASSERT_TRUE(until([&] { return last->generation == 2; }));
    EXPECT_TRUE(last->reset);
    EXPECT_EQ(last->status.detached, pin);
    EXPECT_EQ(bars.size(), 250u);
    EXPECT_EQ(bars.at(0).prices->firstId, 0u);
    EXPECT_EQ(bars.at(0).prices->open, anchor.prices->open);
    EXPECT_EQ(bars.at(488).coverage, Coverage::Forming);
    EXPECT_FALSE(bars.contains(200));
    EXPECT_EQ(last->evicted, (std::vector<Range>{{200'000, 438'999}}));
    ASSERT_TRUE(feed->retune(3, 10));
    ASSERT_TRUE(until([&] { return last->generation == 3; }));
    EXPECT_EQ(last->status.detached, pin);
    EXPECT_EQ(bars.at(0), anchor);
    EXPECT_EQ(bars.size(), 24'901u);
    auto correction = row(1);
    correction.side = AggressorSide::Buy;
    emit source->tradeReceived(trade(correction));
    ASSERT_TRUE(until([&] { return bars.at(0).coverage == Coverage::Conflict; }));
    EXPECT_EQ(last->changed.size(), 1u);
    EXPECT_EQ(bars.at(0).observed, 9u);
    EXPECT_EQ(last->status.retained, 249'010u);
    ASSERT_TRUE(feed->setViewport(3, std::nullopt));
    for (uint64_t id = 488'010; id <= 489'000; ++id) live(id, Now + int64_t(id));
    ASSERT_TRUE(until([&] { return bars.contains(48'900); }));
    EXPECT_FALSE(bars.contains(0));
    EXPECT_EQ(last->evicted, (std::vector<Range>{{0, 999}}));
    EXPECT_EQ(last->status.retained, 249'001u);
    EXPECT_EQ(bars.at(48'900).coverage, Coverage::Forming);
}

TEST_F(LiveExecutions, BackloggedRetunesCannotPublishAStalePageOrQueueOneJobPerSignal) {
    // This GUI callback is posted immediately before the worker starts its
    // first page, so its return callback cannot run until the switches finish.
    feed.reset();
    int dispatches = 0;
    std::vector<Feed::Publication> events;
    auto stamp = [&] {
        if (++dispatches == 2) {
            QMetaObject::invokeMethod(source.get(), [&] {
                feed->stop();
                ASSERT_TRUE(feed->confirmBtcLease(2, 10));
                for (quint64 generation = 3; generation <= 1002; ++generation)
                    ASSERT_TRUE(feed->retune(generation, generation % 2 ? 100 : 10));
                for (size_t i = 0; i < Feed::MaxBatch; ++i) live(i);
            }, Qt::QueuedConnection);
        }
        return utc;
    };
    feed = std::make_unique<Feed>(source.get(), nullptr, Feed::Clock{stamp, clock.monotonicMs});
    QObject::connect(feed.get(), &Feed::changed, feed.get(),
                     [&](Feed::Publication d) { events.push_back(std::move(d)); });
    open();
    ASSERT_TRUE(requested(1));
    auto stale = source->requests.back().page();
    for (uint64_t id = 0; id < 100'000; ++id) stale.rows.push_back(row(id));
    source->respond(std::move(stale));
    ASSERT_TRUE(requested(2));
    EXPECT_EQ(dispatches, 3);
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[1]->status.stream, Stream::Stopped);
    EXPECT_EQ(events.back()->generation, 1002u);
    EXPECT_TRUE(events.back()->reset);
    EXPECT_TRUE(events.back()->changed.empty());
    auto current = source->requests.back().page();
    current.rows.push_back(row(0));
    source->respond(std::move(current));
    ASSERT_TRUE(until([&] { return events.back()->status.stream == Stream::Live; }));
    EXPECT_EQ(events.back()->status.retained, Feed::MaxBatch);
    EXPECT_EQ(events.back()->changed.size(), (Feed::MaxBatch + 9) / 10);
    EXPECT_EQ(dispatches, 4);
    feed.reset();
}

TEST_F(LiveExecutions, ViewportChangedMidRequestConsumesTheOriginalReplyOnlyOnce) {
    open();
    live(9);
    ASSERT_TRUE(requested(1));
    constexpr Range viewport{0, 9};
    ASSERT_TRUE(feed->setViewport(1, viewport));
    ASSERT_TRUE(until([&] { return last->status.detached == viewport; }));
    auto page = source->requests.back().page();
    for (uint64_t id = 0; id < 10; ++id) page.rows.push_back(row(id));
    source->respond(std::move(page));
    ASSERT_TRUE(until([&] { return last->status.retained == 10; }));
    EXPECT_EQ(last->status.history, History::Ready);
    EXPECT_EQ(last->status.requests, 1u);
    advance(1000);
    EXPECT_EQ(source->requests.size(), 1u);
}

TEST_F(LiveExecutions, AReprojectionDoesNotBuyMoreAttemptsForAnExhaustedHole) {
    ASSERT_NO_FATAL_FAILURE(prime(1));
    live(3);
    ASSERT_TRUE(until([&] { return last->status.requests == 2; }));
    advance(250);
    ASSERT_TRUE(requested(2));
    source->respond(source->requests.back().page());
    ASSERT_TRUE(until([&] { return last->status.requests == 3; }));
    advance(1000);
    ASSERT_TRUE(requested(3));
    source->respond(source->requests.back().page());
    ASSERT_TRUE(history(History::Partial));
    ASSERT_TRUE(feed->retune(2, 100));
    ASSERT_TRUE(until([&] { return last->generation == 2; }));
    EXPECT_EQ(last->status.history, History::Partial);
    EXPECT_EQ(last->status.requests, 0u);
    advance(1000);
    EXPECT_EQ(source->requests.size(), 3u);
}

TEST_F(LiveExecutions, EvictedViewportPagesFromTheNewerIslandInsteadOfRepairingOneHugeHole) {
    ASSERT_NO_FATAL_FAILURE(prime(0));
    ASSERT_TRUE(feed->setViewport(1, Range{0, 999}));
    const auto ms = [](uint64_t id) { return Now + int64_t(id * 120); };
    for (uint64_t start = 1; start < 300'000; start += 6000) {
        for (uint64_t id = start; id < start + 6000; ++id) live(id, ms(id));
        ASSERT_TRUE(until([&] { return last->status.extent->last == start + 5999; }));
    }
    ASSERT_TRUE(bars.contains(0));
    ASSERT_FALSE(bars.contains(100));
    ASSERT_EQ(bars.lower_bound(100)->first, 5200u);
    const Range viewport{1000, 1999};
    ASSERT_TRUE(feed->setViewport(1, viewport));
    ASSERT_TRUE(until([&] { return last->status.detached == viewport; }));
    ASSERT_EQ(last->status.history, History::Loading);
    ASSERT_TRUE(requested(2));
    auto middle = source->requests.back().page();
    EXPECT_EQ(middle.endMs, ms(52'000) + 1);
    EXPECT_EQ(middle.endMs - middle.startMs, Hour);
    for (uint64_t id = 22'001; id <= 52'000; ++id) middle.rows.push_back(row(id, ms(id)));
    const auto nextEnd = middle.startMs + 1;
    source->respond(std::move(middle));
    ASSERT_TRUE(requested(3));
    auto older = source->requests.back().page();
    EXPECT_EQ(older.endMs, nextEnd);
    for (uint64_t id = 1000; id < 2000; ++id) older.rows.push_back(row(id, ms(id)));
    source->respond(std::move(older));
    ASSERT_TRUE(until([&] { return bars.contains(100); }));
    EXPECT_TRUE(bars.at(100).complete());
    EXPECT_EQ(bars.at(100).prices->firstMs, ms(1000));
    EXPECT_EQ(last->status.extent->last, 300'000u);
    EXPECT_EQ(last->status.detached, viewport);
    EXPECT_FALSE(last->status.loadingBefore);
}

TEST_F(LiveExecutions, TerminalHistoryFailureDoesNotLeaveLiveFillsWaitingForImpossibleProof) {
    open();
    live(7);
    ASSERT_TRUE(requested(1));
    source->respond(source->requests.back().page("refused", "unknown symbol"));
    ASSERT_TRUE(history(History::Refused));
    EXPECT_EQ(last->status.stream, Stream::Unavailable);
    EXPECT_EQ(last->status.problem, Problem::NoOverlap);
    EXPECT_TRUE(bars.empty());
    EXPECT_FALSE(feed->retune(2, 1000));
}

TEST_F(LiveExecutions, BusyOnTheLastHoleAttemptCannotResetItsBudgetAfterRetuning) {
    ASSERT_NO_FATAL_FAILURE(prime(1));
    live(3);
    ASSERT_TRUE(until([&] { return last->status.requests == 2; }));
    advance(250);
    ASSERT_TRUE(requested(2));
    const auto superseded = source->requests.back();
    ASSERT_TRUE(feed->retune(2, 100));
    ASSERT_TRUE(until([&] { return last->generation == 2; }));
    source->respond(superseded.page());
    advance(1000);
    ASSERT_TRUE(requested(3));
    source->respond(source->requests.back().page("refused", "busy"));
    ASSERT_TRUE(until([&] { return last->status.pageStatus == "refused"; }));
    EXPECT_EQ(last->status.history, History::Exhausted);
    EXPECT_EQ(bars.at(0).coverage, Coverage::Incomplete);
    advance(Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 3u);
}

TEST_F(LiveExecutions, PendingProofAlsoHasAnExplicitMemoryLimitAcrossBatches) {
    open();
    for (size_t id = 0; id < Feed::MaxBatch; ++id) live(id);
    ASSERT_TRUE(requested(1));
    ASSERT_TRUE(feed->retune(2, 100));
    for (size_t id = Feed::MaxBatch; id < 2 * Feed::MaxBatch; ++id) live(id);
    ASSERT_TRUE(until([&] { return last->generation == 2; }));
    EXPECT_EQ(last->status.stream, Stream::Syncing);
    EXPECT_TRUE(bars.empty());
    live(2 * Feed::MaxBatch);
    ASSERT_TRUE(until([&] { return last->status.problem == Problem::Pressure; }));
    EXPECT_EQ(last->status.stream, Stream::Unavailable);
    EXPECT_TRUE(bars.empty());
    advance(Feed::TimeoutMs);
    EXPECT_EQ(source->requests.size(), 1u);
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
