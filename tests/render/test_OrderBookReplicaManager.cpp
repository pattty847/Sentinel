// Exercise the book lifecycle without a data source or socket. The real client's
// delivery generation advances synchronously on every subscribe/unsubscribe, so
// request counts and L2 retry boundaries need neither an event loop wait nor a fake client.
#include <gtest/gtest.h>
#include "datasources/OrderBookReplicaManager.hpp"
#include "datasources/FlowTimingProbe.hpp"
#include "chart/feeds/BookLadderFeed.hpp"
#include "mainwindow/SymbolSubscriptionManager.hpp"
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QEvent>
#include <QStringList>
#include <algorithm>
#include <utility>

struct OrderBookReplicaManagerTest : testing::Test {
    int argc = 1;
    char name[20] = "book-replica-test";
    char* argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
    SentinelStreamClient client{"127.0.0.1", "1"};
    MarketHealth health;
    ServerConfig config;
    bool permitted = true;
    QStringList permissionChecks, events;
    std::vector<std::pair<QString, bool>> staleChanges;
    std::vector<std::pair<QString, size_t>> updates;
    QStringList errors;
    OrderBookReplicaManager books{client, health,
        [this](const std::string& symbol, const char* operation) {
            permissionChecks.push_back(QString::fromStdString(symbol) + ":" + operation);
            return permitted;
        },
        [this]() -> const ServerConfig& { return config; }};

    void SetUp() override {
        health.setTransport(MarketHealth::Transport::Connected);
        QObject::connect(&books, &OrderBookReplicaManager::bookSnapshotStaleChanged, &books,
            [this](const QString& symbol, bool stale) {
                staleChanges.emplace_back(symbol, stale);
                events.push_back(stale ? "stale" : "fresh");
            });
        QObject::connect(&books, &OrderBookReplicaManager::liveOrderBookUpdated, &books,
            [this](const QString& symbol, const std::vector<BookDelta>& deltas) {
                updates.emplace_back(symbol, deltas.size());
                events.push_back(deltas.empty() ? "empty" : "book");
            });
        QObject::connect(&books, &OrderBookReplicaManager::errorOccurred, &books,
            [this](const QString& error) { errors.push_back(error); events.push_back("error"); });
    }

    auto pending(const std::string& symbol = "BTC-USD") const {
        return books.m_pendingBookSnapshots.at(symbol);
    }
    size_t pendingCount() const { return books.m_pendingBookSnapshots.size(); }
    size_t versionCount() const { return books.m_bookVersions.size(); }
    bool active(const std::string& symbol = "BTC-USD") const { return books.m_activeBookSymbols.contains(symbol); }
    bool timerActive() const { return books.m_bookSnapshotTimer.isActive(); }
    bool timerSingleShot() const { return books.m_bookSnapshotTimer.isSingleShot(); }
    Qt::TimerType timerType() const { return books.m_bookSnapshotTimer.timerType(); }
    bool fallbackTimerActive() const { return books.m_staleFallbackTimer.isActive(); }
    bool fallbackTimerSingleShot() const { return books.m_staleFallbackTimer.isSingleShot(); }
    qint64 lastRequest(const std::string& symbol = "BTC-USD") const {
        return books.m_lastSnapshotRequestMs.at(symbol);
    }
    bool hasLastRequest(const std::string& symbol = "BTC-USD") const {
        return books.m_lastSnapshotRequestMs.contains(symbol);
    }
    int timerInterval() const { return books.m_bookSnapshotTimer.interval(); }
    void setDeadline(const std::string& symbol, qint64 deadlineMs, qint64 nowMs) {
        books.m_pendingBookSnapshots.at(symbol).deadlineMs = deadlineMs;
        books.scheduleBookSnapshotDeadline(nowMs);
    }
    void markRetried(const std::string& symbol) {
        books.m_pendingBookSnapshots.at(symbol).retried = true;
    }
    quint64 generation(const std::string& symbol = "BTC-USD") const { return client.bookDeliveryGeneration(symbol); }
    const LiveOrderBook& book(const std::string& symbol = "BTC-USD") const {
        return books.getDirectLiveOrderBook(symbol);
    }
    size_t bookBytes() const {
        size_t bytes = 0;
        for (const auto& [symbol, replica] : books.replicas()) bytes += approxBookBytes(*replica);
        return bytes;
    }
    void snapshot(const QString& symbol = "BTC-USD", uint64_t version = 1, double tick = 0.1) {
        books.onSnapshotReceived(symbol, {{300.0, 1.0}}, {{301.0, 2.0}}, tick,
                                 generation(symbol.toStdString()), "ready", version);
    }
    void l2(qint64 nowMs, uint64_t version = 0, double tick = 0.1) {
        books.onL2UpdateReceivedAt("BTC-USD", {{true, 300.0, 3.0}}, tick, generation(), nowMs, version);
    }
    qint64 makeStale() {
        books.subscribe("BTC-USD");
        health.subscriptionAcknowledged("BTC-USD");
        const auto deadline = pending().deadlineMs;
        books.processBookSnapshotDeadlines(deadline);
        books.processBookSnapshotDeadlines(deadline + 5000);
        return deadline + 5000;
    }
    // Every symbol has used its one retry; processing the returned time turns all of them stale.
    qint64 makeAllDue(const QStringList& symbols) {
        for (const auto& symbol : symbols) {
            books.subscribe(symbol);
            health.subscriptionAcknowledged(symbol);
            markRetried(symbol.toStdString());
        }
        return QDateTime::currentMSecsSinceEpoch() + 5000;
    }
    void makeAllStale(const QStringList& symbols) {
        books.processBookSnapshotDeadlines(makeAllDue(symbols));
        for (const auto& symbol : symbols) ASSERT_TRUE(books.isBookSnapshotStale(symbol));
    }
};

TEST_F(OrderBookReplicaManagerTest, ARepeatedSubscribeWithdrawsTheHeldBook) {
    books.subscribe("BTC-USD");
    EXPECT_TRUE(updates.empty()) << "nothing was held";
    snapshot();
    ASSERT_EQ(updates.size(), 1u);
    books.subscribe("BTC-USD");
    ASSERT_EQ(updates.size(), 2u) << "consumers withdraw what they show";
    EXPECT_EQ(updates.back().second, 0u);
    EXPECT_TRUE(book().isEmpty());
}
TEST_F(OrderBookReplicaManagerTest, SubscribeCreatesPendingEntryAndClearsRetainedReplica) {
    permitted = false;
    books.subscribe("BTC-USD");
    EXPECT_EQ(pendingCount(), 0u);
    EXPECT_EQ(generation(), 0u);
    EXPECT_FALSE(timerActive());
    EXPECT_FALSE(fallbackTimerActive());
    permitted = true;
    const auto before = QDateTime::currentMSecsSinceEpoch();
    books.subscribe("BTC-USD");
    const auto after = QDateTime::currentMSecsSinceEpoch();
    ASSERT_EQ(pendingCount(), 1u);
    EXPECT_GE(pending().deadlineMs, before + 5000);
    EXPECT_LE(pending().deadlineMs, after + 5000);
    EXPECT_FALSE(pending().retried);
    EXPECT_FALSE(pending().stale);
    EXPECT_EQ(pending().staleRetryBackoffMs, 5000);
    EXPECT_TRUE(timerActive());
    EXPECT_FALSE(fallbackTimerActive());
    EXPECT_EQ(timerInterval(), 5000);
    EXPECT_TRUE(timerSingleShot());
    EXPECT_EQ(timerType(), Qt::PreciseTimer);
    EXPECT_TRUE(active());
    EXPECT_EQ(generation(), 1u);
    EXPECT_TRUE(book().isEmpty());
    EXPECT_EQ(health.snapshot("BTC-USD").state, MarketHealth::State::WaitingForSubscription);
    EXPECT_EQ(permissionChecks.back(), "BTC-USD:subscribe");

    snapshot();
    ASSERT_FALSE(book().isEmpty());
    ASSERT_EQ(versionCount(), 1u);
    books.subscribe("BTC-USD");
    EXPECT_TRUE(book().isEmpty());
    EXPECT_EQ(pendingCount(), 1u);
    EXPECT_EQ(versionCount(), 0u);
    EXPECT_EQ(generation(), 2u);
}

TEST_F(OrderBookReplicaManagerTest, NoSnapshotWorkLeavesBothTimersStopped) {
    EXPECT_FALSE(timerActive());
    EXPECT_FALSE(fallbackTimerActive());
    books.subscribe("BTC-USD");
    ASSERT_TRUE(timerActive());
    snapshot();
    EXPECT_FALSE(timerActive());
    EXPECT_FALSE(fallbackTimerActive());
    EXPECT_EQ(pendingCount(), 0u);
}

TEST_F(OrderBookReplicaManagerTest, OnePendingBookArmsExactlyAtItsDeadline) {
    books.subscribe("BTC-USD");
    ASSERT_TRUE(timerActive());
    EXPECT_EQ(timerInterval(), pending().deadlineMs - lastRequest());
    EXPECT_TRUE(timerSingleShot());
    EXPECT_EQ(timerType(), Qt::PreciseTimer);
    EXPECT_FALSE(fallbackTimerActive());
}

TEST_F(OrderBookReplicaManagerTest, EarliestOfTwoPendingDeadlinesFiresFirstAndRearmsForLater) {
    books.subscribe("BTC-USD");
    books.subscribe("ETH-USD");
    const auto nowMs = QDateTime::currentMSecsSinceEpoch();
    const auto firstDue = nowMs + 10000;
    const auto secondDue = nowMs + 20000;
    setDeadline("BTC-USD", firstDue, nowMs);
    setDeadline("ETH-USD", secondDue, nowMs);
    markRetried("BTC-USD"); // Its due pass becomes stale, leaving ETH as the next deadline.
    ASSERT_EQ(timerInterval(), 10000);

    books.processBookSnapshotDeadlines(firstDue - 1);
    EXPECT_FALSE(books.isBookSnapshotStale("BTC-USD"));
    EXPECT_EQ(timerInterval(), 1);
    books.processBookSnapshotDeadlines(firstDue);
    EXPECT_TRUE(books.isBookSnapshotStale("BTC-USD"));
    EXPECT_FALSE(books.isBookSnapshotStale("ETH-USD"));
    EXPECT_TRUE(timerActive());
    EXPECT_EQ(timerInterval(), 10000);
    EXPECT_EQ(generation("ETH-USD"), 1u);
    books.processBookSnapshotDeadlines(secondDue);
    EXPECT_EQ(generation("ETH-USD"), 2u);
    EXPECT_EQ(pending("ETH-USD").deadlineMs, secondDue + 5000);
    EXPECT_EQ(timerInterval(), 5000);
}

TEST_F(OrderBookReplicaManagerTest, SnapshotClearingEarliestDeadlineRearmsForNextBook) {
    books.subscribe("BTC-USD");
    books.subscribe("ETH-USD");
    const auto nowMs = QDateTime::currentMSecsSinceEpoch();
    const auto secondDue = nowMs + 20000;
    setDeadline("BTC-USD", nowMs + 10000, nowMs);
    setDeadline("ETH-USD", secondDue, nowMs);
    ASSERT_EQ(timerInterval(), 10000);

    const auto before = QDateTime::currentMSecsSinceEpoch();
    snapshot("BTC-USD");
    const auto after = QDateTime::currentMSecsSinceEpoch();
    ASSERT_TRUE(timerActive());
    EXPECT_GE(timerInterval(), secondDue - after);
    EXPECT_LE(timerInterval(), secondDue - before);
    EXPECT_EQ(pendingCount(), 1u);
    EXPECT_FALSE(fallbackTimerActive());
}

TEST_F(OrderBookReplicaManagerTest, NoDueBookLeavesTimersStopped) {
    books.subscribe("BTC-USD");
    snapshot();
    EXPECT_FALSE(timerActive());
    EXPECT_FALSE(fallbackTimerActive());

    makeStale();
    ASSERT_TRUE(fallbackTimerActive());
    books.unsubscribe("BTC-USD");
    EXPECT_FALSE(timerActive());
    EXPECT_FALSE(fallbackTimerActive());
}

TEST_F(OrderBookReplicaManagerTest, DeadlineRetriesOnceThenReportsStale) {
    books.subscribe("BTC-USD");
    health.subscriptionAcknowledged("BTC-USD");
    const auto deadline = pending().deadlineMs;
    books.processBookSnapshotDeadlines(deadline - 1);
    EXPECT_EQ(generation(), 1u);
    EXPECT_FALSE(pending().retried);
    books.processBookSnapshotDeadlines(deadline);
    EXPECT_EQ(generation(), 2u);
    EXPECT_TRUE(pending().retried);
    EXPECT_FALSE(books.isBookSnapshotStale("BTC-USD"));
    EXPECT_EQ(pending().deadlineMs, deadline + 5000);
    EXPECT_EQ(permissionChecks.back(), "BTC-USD:book snapshot retry");
    books.processBookSnapshotDeadlines(deadline + 4999);
    EXPECT_TRUE(errors.empty());
    books.processBookSnapshotDeadlines(deadline + 5000);
    EXPECT_TRUE(books.isBookSnapshotStale("BTC-USD"));
    EXPECT_EQ(generation(), 2u);
    EXPECT_EQ(pending().nextStaleRetryMs, deadline + 10000);
    EXPECT_EQ(lastRequest(), deadline);
    EXPECT_EQ(pending().nextFallbackAttemptMs, deadline + 60000);
    EXPECT_EQ(health.snapshot("BTC-USD").state, MarketHealth::State::Stale);
    EXPECT_EQ(staleChanges, (std::vector<std::pair<QString, bool>>{{"BTC-USD", true}}));
    EXPECT_EQ(errors, (QStringList{"Order book snapshot stale: BTC-USD"}));
    EXPECT_EQ(events, (QStringList{"stale", "error"}));
    EXPECT_FALSE(timerActive());
    EXPECT_TRUE(fallbackTimerActive());
    EXPECT_TRUE(fallbackTimerSingleShot());
}

TEST_F(OrderBookReplicaManagerTest, StaleBookFallbackWaitsForLastRequestEvenWithAnotherPendingBook) {
    const auto staleAt = makeStale();
    ASSERT_TRUE(books.isBookSnapshotStale("BTC-USD"));
    ASSERT_FALSE(timerActive());
    ASSERT_TRUE(fallbackTimerActive());
    const auto fallbackAt = lastRequest() + 60000;
    EXPECT_EQ(fallbackAt, staleAt + 55000);
    // Another pending symbol keeps the deadline timer armed.
    books.subscribe("ETH-USD");
    ASSERT_TRUE(timerActive());
    books.processBookSnapshotDeadlines(fallbackAt - 1);
    EXPECT_EQ(generation(), 2u);
    EXPECT_EQ(pending().nextFallbackAttemptMs, fallbackAt);
    books.processBookSnapshotDeadlines(fallbackAt);
    EXPECT_EQ(generation(), 3u);
    EXPECT_TRUE(permissionChecks.contains("BTC-USD:stale book fallback retry"));
    EXPECT_EQ(lastRequest(), fallbackAt);
    EXPECT_TRUE(books.isBookSnapshotStale("BTC-USD"));
    EXPECT_TRUE(timerActive());
    EXPECT_TRUE(fallbackTimerActive());
    EXPECT_EQ(std::count(staleChanges.begin(), staleChanges.end(), std::pair<QString, bool>{"BTC-USD", true}), 1);
}

TEST_F(OrderBookReplicaManagerTest, SharedTimerStopsWhenOnlyStaleBooksRemain) {
    makeStale();
    books.subscribe("ETH-USD");
    ASSERT_TRUE(timerActive());
    ASSERT_TRUE(fallbackTimerActive());
    books.unsubscribe("ETH-USD");
    EXPECT_FALSE(timerActive());
    EXPECT_TRUE(fallbackTimerActive());

    books.subscribe("ETH-USD");
    ASSERT_TRUE(timerActive());
    snapshot("ETH-USD");
    EXPECT_FALSE(timerActive());
    EXPECT_TRUE(fallbackTimerActive());
    EXPECT_TRUE(books.isBookSnapshotStale("BTC-USD"));
}

TEST_F(OrderBookReplicaManagerTest, FallbackAfterL2RetryWaitsFullMinuteFromThatRequest) {
    const auto staleAt = makeStale();
    l2(staleAt + 5000);
    ASSERT_EQ(generation(), 3u);
    EXPECT_EQ(lastRequest(), staleAt + 5000);
    books.processBookSnapshotDeadlines(staleAt + 60000 - 1);
    EXPECT_EQ(generation(), 3u);
    books.processBookSnapshotDeadlines(staleAt + 65000 - 1);
    EXPECT_EQ(generation(), 3u);
    books.processBookSnapshotDeadlines(staleAt + 65000);
    EXPECT_EQ(generation(), 4u);
    EXPECT_EQ(lastRequest(), staleAt + 65000);
    EXPECT_EQ(pending().nextStaleRetryMs, staleAt + 20000);
    l2(staleAt + 65001);
    EXPECT_EQ(generation(), 5u);
    EXPECT_EQ(pending().nextStaleRetryMs, staleAt + 125001);
    EXPECT_EQ(pending().nextFallbackAttemptMs, staleAt + 125001);
}

TEST_F(OrderBookReplicaManagerTest, L2RecoveryIsImmediateAfterQuietFallbacksAndKeepsBackoff) {
    const auto staleAt = makeStale();
    const auto originalL2Due = pending().nextStaleRetryMs;
    auto fallbackAt = lastRequest() + 60000;
    for (int i = 0; i < 2; ++i) {
        books.processBookSnapshotDeadlines(fallbackAt);
        EXPECT_EQ(pending().nextStaleRetryMs, originalL2Due);
        EXPECT_EQ(pending().staleRetryBackoffMs, 5000);
        fallbackAt += 60000;
    }
    const auto l2At = lastRequest() + 1;
    ASSERT_GT(l2At, originalL2Due);
    const auto beforeL2 = generation();
    l2(l2At);
    EXPECT_EQ(generation(), beforeL2 + 1);
    EXPECT_EQ(pending().staleRetryBackoffMs, 15000);
    EXPECT_EQ(pending().nextStaleRetryMs, l2At + 15000);
    EXPECT_EQ(pending().nextFallbackAttemptMs, l2At + 60000);
    l2(l2At + 14999);
    EXPECT_EQ(generation(), beforeL2 + 1);
    l2(l2At + 15000);
    EXPECT_EQ(generation(), beforeL2 + 2);
    EXPECT_EQ(pending().staleRetryBackoffMs, 60000);
    EXPECT_EQ(pending().nextStaleRetryMs, l2At + 75000);
}

TEST_F(OrderBookReplicaManagerTest, DeniedFallbackSendsNothingAndKeepsStaleState) {
    makeStale();
    const auto due = lastRequest() + 60000;
    const auto originalLastRequest = lastRequest();
    const auto originalBackoff = pending().staleRetryBackoffMs;
    permitted = false;
    books.processBookSnapshotDeadlines(due);
    EXPECT_EQ(permissionChecks.back(), "BTC-USD:stale book fallback retry");
    EXPECT_EQ(generation(), 2u);
    EXPECT_EQ(lastRequest(), originalLastRequest);
    EXPECT_EQ(pending().staleRetryBackoffMs, originalBackoff);
    EXPECT_EQ(pending().nextFallbackAttemptMs, due + 60000);
    EXPECT_TRUE(books.isBookSnapshotStale("BTC-USD"));
    EXPECT_TRUE(fallbackTimerActive());
    EXPECT_EQ(staleChanges.size(), 1u);
    EXPECT_EQ(errors.size(), 1);
    permitted = true;
    books.processBookSnapshotDeadlines(due + 60000);
    EXPECT_EQ(generation(), 3u);
}

TEST_F(OrderBookReplicaManagerTest, RepeatedFallbacksAreOneMinuteApartWithoutExtraSignals) {
    makeStale();
    auto due = lastRequest() + 60000;
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE(i);
        books.processBookSnapshotDeadlines(due - 1);
        EXPECT_EQ(generation(), static_cast<quint64>(2 + i));
        books.processBookSnapshotDeadlines(due);
        EXPECT_EQ(generation(), static_cast<quint64>(3 + i));
        EXPECT_EQ(lastRequest(), due);
        EXPECT_EQ(pending().nextFallbackAttemptMs, due + 60000);
        EXPECT_TRUE(books.isBookSnapshotStale("BTC-USD"));
        EXPECT_FALSE(timerActive());
        EXPECT_TRUE(fallbackTimerActive());
        EXPECT_EQ(staleChanges.size(), 1u);
        EXPECT_EQ(errors.size(), 1);
        due += 60000;
    }
    snapshot();
    EXPECT_FALSE(books.isBookSnapshotStale("BTC-USD"));
    EXPECT_FALSE(timerActive());
    EXPECT_FALSE(fallbackTimerActive());
    EXPECT_EQ(staleChanges.size(), 2u);
}

TEST_F(OrderBookReplicaManagerTest, StaleL2RetriesAtFiveFifteenAndSixtySeconds) {
    auto retryAt = makeStale();
    ASSERT_TRUE(books.isBookSnapshotStale("BTC-USD"));
    for (const qint64 delay : {5000, 15000, 60000, 60000}) {
        SCOPED_TRACE(delay);
        const auto previousGeneration = generation();
        retryAt += delay;
        l2(retryAt - 1);
        EXPECT_EQ(generation(), previousGeneration);
        l2(retryAt);
        EXPECT_EQ(generation(), previousGeneration + 1);
        EXPECT_EQ(permissionChecks.back(), "BTC-USD:stale book snapshot retry");
        EXPECT_TRUE(books.isBookSnapshotStale("BTC-USD"));
        EXPECT_FALSE(timerActive());
    }
    permitted = false;
    const auto previousGeneration = generation();
    l2(retryAt + 60000);
    EXPECT_EQ(generation(), previousGeneration);
    EXPECT_EQ(pending().nextStaleRetryMs, retryAt + 60000);
    EXPECT_EQ(staleChanges.size(), 1u);
    snapshot();
    EXPECT_FALSE(books.isBookSnapshotStale("BTC-USD"));
    EXPECT_EQ(pendingCount(), 0u);
    EXPECT_FALSE(book().isEmpty());
    EXPECT_DOUBLE_EQ(book().getTickSize(), 0.1);
    EXPECT_EQ(events, (QStringList{"stale", "error", "book", "fresh"}));
}

TEST_F(OrderBookReplicaManagerTest, TickMismatchClearsBookAndWaitsForCurrentSnapshot) {
    books.subscribe("BTC-USD");
    health.subscriptionAcknowledged("BTC-USD");
    snapshot();
    ASSERT_FALSE(book().isEmpty());
    ASSERT_EQ(pendingCount(), 0u);
    const auto now = QDateTime::currentMSecsSinceEpoch();
    l2(now, 2, 0.01);
    EXPECT_TRUE(book().isEmpty());
    EXPECT_DOUBLE_EQ(book().getTickSize(), 0.0);
    ASSERT_EQ(pendingCount(), 1u);
    EXPECT_EQ(pending().deadlineMs, now + 5000);
    EXPECT_FALSE(pending().retried);
    EXPECT_FALSE(pending().stale);
    EXPECT_TRUE(timerActive());
    EXPECT_EQ(generation(), 1u);
    EXPECT_EQ(events, (QStringList{"book", "empty", "error"}));
    EXPECT_EQ(errors, (QStringList{"Order book tick mismatch: BTC-USD"}));
    EXPECT_EQ(health.snapshot("BTC-USD").state, MarketHealth::State::Unavailable);
    snapshot("BTC-USD", 1, 0.01); // Older than the delta that invalidated the replica.
    EXPECT_TRUE(book().isEmpty());
    books.onSnapshotReceived("BTC-USD", {{300.0, 1.0}}, {{301.0, 2.0}}, 0.01,
                             generation() - 1, "ready", 2);
    EXPECT_TRUE(book().isEmpty());
    snapshot("BTC-USD", 2, 0.01); // Equal version is accepted while pending.
    EXPECT_FALSE(book().isEmpty());
    EXPECT_DOUBLE_EQ(book().getTickSize(), 0.01);
    EXPECT_EQ(pendingCount(), 0u);
    EXPECT_FALSE(timerActive());
}

TEST_F(OrderBookReplicaManagerTest, DeniedDeadlineAfterDisconnectWithoutPriorRequestTimestampStaysSafe) {
    books.subscribe("BTC-USD");
    snapshot();
    books.onDisconnected();
    books.onConnected();
    ASSERT_TRUE(active());
    ASSERT_FALSE(hasLastRequest());
    const auto nowMs = QDateTime::currentMSecsSinceEpoch();
    l2(nowMs, 2, 0.01); // Empty retained replica sees a tick mismatch and becomes pending.
    ASSERT_EQ(pendingCount(), 1u);
    const auto deadline = pending().deadlineMs;
    const auto beforeRetry = generation();
    permitted = false;
    EXPECT_NO_THROW(books.processBookSnapshotDeadlines(deadline));
    EXPECT_EQ(permissionChecks.back(), "BTC-USD:book snapshot retry");
    EXPECT_EQ(generation(), beforeRetry);
    EXPECT_TRUE(books.isBookSnapshotStale("BTC-USD"));
    EXPECT_EQ(pending().nextFallbackAttemptMs, deadline + 60000);
    EXPECT_FALSE(timerActive());
    EXPECT_TRUE(fallbackTimerActive());
    books.processBookSnapshotDeadlines(deadline + 59999);
    EXPECT_EQ(generation(), beforeRetry);
    permitted = true;
    books.processBookSnapshotDeadlines(deadline + 60000);
    EXPECT_EQ(generation(), beforeRetry + 1);
}

TEST_F(OrderBookReplicaManagerTest, DisconnectClearsPendingVersionsAndReplicasAndEmitsEmptyUpdates) {
    makeStale();
    l2(0, 9); // Record a version while stale without triggering a retry.
    books.subscribe("ETH-USD");
    snapshot("ETH-USD", 7);
    books.subscribe("SOL-USD");
    snapshot("SOL-USD", 8);
    books.subscribe("LTC-USD"); // Pending but never populated: no empty update is needed.
    ASSERT_TRUE(timerActive());
    const auto fallbackDue = lastRequest() + 60000;
    const auto btcGeneration = generation();
    ASSERT_FALSE(book("ETH-USD").isEmpty());
    ASSERT_FALSE(book("SOL-USD").isEmpty());
    ASSERT_EQ(versionCount(), 3u);
    events.clear();
    updates.clear();
    books.onDisconnected();
    EXPECT_EQ(pendingCount(), 0u);
    EXPECT_EQ(versionCount(), 0u);
    EXPECT_FALSE(timerActive());
    EXPECT_FALSE(fallbackTimerActive());
    EXPECT_FALSE(books.isBookSnapshotStale("BTC-USD"));
    EXPECT_TRUE(book("ETH-USD").isEmpty());
    EXPECT_TRUE(book("SOL-USD").isEmpty());
    std::sort(updates.begin(), updates.end());
    EXPECT_EQ(updates, (std::vector<std::pair<QString, size_t>>{{"ETH-USD", 0}, {"SOL-USD", 0}}));
    EXPECT_EQ(events, (QStringList{"fresh", "empty", "empty"}));
    // Disconnect retains the active subscriptions and empty replica objects, as before.
    EXPECT_TRUE(active("ETH-USD"));
    EXPECT_EQ(books.replicas().size(), 4u);
    const auto previousGeneration = generation("ETH-USD");
    books.processBookSnapshotDeadlines(fallbackDue);
    EXPECT_EQ(generation("BTC-USD"), btcGeneration);
    books.onConnected();
    EXPECT_EQ(generation("ETH-USD"), previousGeneration);
    EXPECT_EQ(pendingCount(), 0u);
    snapshot("ETH-USD", 1);
    EXPECT_FALSE(book("ETH-USD").isEmpty()); // Previous session's version was discarded.
}

TEST_F(OrderBookReplicaManagerTest, UnsubscribeClearsStaleStateAndRejectsLaterDelivery) {
    const auto staleAt = makeStale();
    l2(0, 9);
    ASSERT_TRUE(books.isBookSnapshotStale("BTC-USD"));
    ASSERT_EQ(versionCount(), 1u);
    books.unsubscribe("BTC-USD");
    EXPECT_FALSE(books.isBookSnapshotStale("BTC-USD"));
    EXPECT_EQ(pendingCount(), 0u);
    EXPECT_EQ(versionCount(), 0u);
    EXPECT_FALSE(active());
    EXPECT_FALSE(timerActive());
    EXPECT_FALSE(fallbackTimerActive());
    EXPECT_EQ(staleChanges, (std::vector<std::pair<QString, bool>>{{"BTC-USD", true}, {"BTC-USD", false}}));
    const auto previousGeneration = generation();
    books.processBookSnapshotDeadlines(staleAt + 60000);
    EXPECT_EQ(generation(), previousGeneration);
    l2(staleAt + 60000, 10);
    snapshot("BTC-USD", 11);
    EXPECT_EQ(generation(), previousGeneration);
    EXPECT_TRUE(book().isEmpty());
    EXPECT_EQ(updates, (std::vector<std::pair<QString, size_t>>{{"BTC-USD", 0}}));
}

TEST_F(OrderBookReplicaManagerTest, ThreeSymbolVisitReleasesOnlyUnsubscribedBooksAndTheirCapacity) {
    // ~93 MiB per replica at this fine tick; use the client.mem capacity estimator.
    config.orderbook.bandPct = 0.05;
    for (const auto* symbol : {"A-USD", "B-USD", "C-USD"}) {
        books.subscribe(symbol);
        books.onSnapshotReceived(symbol, {{59999.99, 1}}, {{60000.01, 2}}, 0.001,
                                 generation(symbol), "ready", 1);
    }
    ASSERT_EQ(books.replicas().size(), 3u);
    const size_t oneBook = approxBookBytes(book("C-USD"));
    const size_t before = bookBytes();
    EXPECT_GT(oneBook, 90u * 1024 * 1024);
    EXPECT_EQ(before, 3 * oneBook);
    const auto* remaining = &book("C-USD");
    books.unsubscribe("A-USD");
    EXPECT_EQ(bookBytes(), 2 * oneBook);
    books.unsubscribe("B-USD");
    qInfo().nospace() << "client.mem visit before: books count=3 approxBytes=" << before
                     << "; after: books count=" << books.replicas().size() << " approxBytes=" << bookBytes();
    EXPECT_EQ(books.replicas().size(), 1u);
    EXPECT_FALSE(books.replicas().contains("A-USD"));
    EXPECT_FALSE(books.replicas().contains("B-USD"));
    EXPECT_EQ(bookBytes(), oneBook);
    EXPECT_EQ(&book("C-USD"), remaining);
    EXPECT_DOUBLE_EQ(book("C-USD").getBidVolume(), 1);
    EXPECT_DOUBLE_EQ(book("C-USD").getAskVolume(), 2);
}

TEST_F(OrderBookReplicaManagerTest, ReleasedBookDropsQueuedAndLateSnapshotsAndDeltas) {
    // Same queued value delivery as RemoteGridDataSource; no sockets or worker waits.
    QObject::connect(&client, &SentinelStreamClient::snapshotReceived,
                     &books, &OrderBookReplicaManager::onSnapshotReceived, Qt::QueuedConnection);
    QObject::connect(&client, &SentinelStreamClient::l2UpdateReceived, &books,
        [this](const QString& symbol, const std::vector<BookLevelUpdate>& levels, double tick,
               quint64 delivery, uint64_t version) {
            books.onL2UpdateReceivedAt(symbol, levels, tick, delivery, 0, version);
        }, Qt::QueuedConnection);
    books.subscribe("BTC-USD");
    snapshot();
    std::vector<size_t> queuedDeltaCounts;
    QObject::connect(&books, &OrderBookReplicaManager::liveOrderBookUpdated, &books,
        [this, &queuedDeltaCounts](const QString& symbol, const std::vector<BookDelta>& deltas) {
            queuedDeltaCounts.push_back(deltas.size()); // Queued signals own their values after release.
            EXPECT_TRUE(book(symbol.toStdString()).isEmpty());
        }, Qt::QueuedConnection);
    l2(0, 2); // Queues a downstream update before release, like the DOM's dirty notification.
    const auto oldGeneration = generation();
    client.snapshotReceived("BTC-USD", {{300, 8}}, {{301, 9}}, 0.1, oldGeneration, "ready", 3);
    client.l2UpdateReceived("BTC-USD", {{true, 300, 10}}, 0.1, oldGeneration, 4);
    books.unsubscribe("BTC-USD");
    const auto afterRelease = events;
    // Even messages decoded after unsubscribe (stamped with its generation) are dropped.
    client.snapshotReceived("BTC-USD", {{300, 11}}, {{301, 12}}, 0.1, generation(), "ready", 5);
    client.l2UpdateReceived("BTC-USD", {{true, 300, 13}}, 0.1, generation(), 6);
    QCoreApplication::sendPostedEvents(&books, QEvent::MetaCall);
    EXPECT_EQ(queuedDeltaCounts, (std::vector<size_t>{1, 0})); // Update, then withdrawal.
    EXPECT_EQ(events, afterRelease);
    EXPECT_TRUE(books.replicas().empty());
    EXPECT_TRUE(book().isEmpty());
    EXPECT_EQ(bookBytes(), 0u);
    EXPECT_EQ(pendingCount(), 0u);
    EXPECT_EQ(versionCount(), 0u);
    EXPECT_FALSE(timerActive());
}

TEST_F(OrderBookReplicaManagerTest, ReleasedSymbolResubscribesWithColdStorageThenSnapshotThenLive) {
    books.subscribe("BTC-USD");
    snapshot("BTC-USD", 100, 0.001);
    const auto oldGeneration = generation();
    books.unsubscribe("BTC-USD");
    books.subscribe("BTC-USD");
    EXPECT_TRUE(books.replicas().contains("BTC-USD"));
    EXPECT_EQ(bookBytes(), 0u);
    EXPECT_EQ(book().epoch(), 0u); // A fresh object, not a cleared old subscription.
    EXPECT_TRUE(book().isEmpty());
    EXPECT_DOUBLE_EQ(book().getTickSize(), 0);
    ASSERT_EQ(pendingCount(), 1u);
    EXPECT_FALSE(pending().retried);
    EXPECT_FALSE(pending().stale);
    EXPECT_EQ(pending().staleRetryBackoffMs, 5000);
    EXPECT_EQ(versionCount(), 0u);
    const auto beforeDelivery = events;
    books.onSnapshotReceived("BTC-USD", {{300, 8}}, {{301, 9}}, 0.001, oldGeneration, "ready", 101);
    books.onL2UpdateReceivedAt("BTC-USD", {{true, 300, 10}}, 0.001, oldGeneration, 0, 102);
    l2(0, 1); // Current-generation deltas must also wait for a usable snapshot.
    EXPECT_TRUE(book().isEmpty());
    EXPECT_EQ(events, beforeDelivery);
    snapshot("BTC-USD", 1); // New subscription may restart versions at 1.
    ASSERT_FALSE(book().isEmpty());
    EXPECT_EQ(pendingCount(), 0u);
    EXPECT_DOUBLE_EQ(book().getTickSize(), 0.1);
    EXPECT_DOUBLE_EQ(book().getBidVolume(), 1);
    l2(0, 2);
    EXPECT_DOUBLE_EQ(book().getBidVolume(), 3);
    EXPECT_DOUBLE_EQ(book().getAskVolume(), 2);
}

TEST_F(OrderBookReplicaManagerTest, UnsubscribeCurrentSymbolWithdrawsLadderBeforePublishOrPan) {
    chart::LadderMailbox mailbox;
    chart::BookLadderFeed ladder{mailbox};
    MappingFrameContext frame;
    frame.raster.valid = true;
    frame.raster.tick = 0.1;
    frame.raster.drawnMinPrice = 299;
    frame.raster.drawnMaxPrice = 302;
    std::pair<double, double> top;
    ladder.setPorts({[&] { return frame; }, [&](double bid, double ask) { top = {bid, ask}; },
                     {}, [] { return 0; }, {}});
    ladder.setEnabled(true);
    const auto* emptyBook = &book();
    size_t withdrawals = 0;
    // The same synchronous current-symbol re-read as MainWindow's update handler.
    QObject::connect(&books, &OrderBookReplicaManager::liveOrderBookUpdated, &ladder,
        [&](const QString& symbol, const std::vector<BookDelta>& deltas) {
            if (symbol != "BTC-USD") return;
            if (deltas.empty()) {
                ++withdrawals;
                ASSERT_EQ(&book(), emptyBook); // Erasure must precede notification.
            }
            ladder.publish(book());
        });
    books.subscribe("BTC-USD");
    snapshot();
    ASSERT_EQ(top, (std::pair{300.0, 301.0}));
    ASSERT_TRUE(ladder.pending());
    ladder.publishRows();
    auto rendered = std::make_unique<chart::LadderSnapshot>();
    ASSERT_TRUE(mailbox.take(rendered, ladder.generation()));
    ASSERT_TRUE(rendered->valid);
    const auto generationBeforeRelease = ladder.generation();

    books.unsubscribe("BTC-USD"); // No setActiveSymbol/beginGeneration before or after release.
    ASSERT_EQ(withdrawals, 1u); // Fail safely on the old code, before dereferencing its freed book.
    EXPECT_EQ(ladder.generation(), generationBeforeRelease);
    ASSERT_FALSE(ladder.pending());
    EXPECT_EQ(top, (std::pair{0.0, 0.0}));
    EXPECT_STREQ(ladder.lastReason(), "withdrawn");
    ASSERT_TRUE(mailbox.take(rendered, ladder.generation()));
    EXPECT_FALSE(rendered->valid);
    ladder.publishRows();
    EXPECT_STREQ(ladder.lastReason(), "book");

    frame.raster.drawnMinPrice -= 1;
    frame.raster.drawnMaxPrice -= 1;
    QMetaObject::invokeMethod(&ladder, [&] { ladder.onFrameChanged(); }, Qt::QueuedConnection);
    QCoreApplication::sendPostedEvents(&ladder, QEvent::MetaCall);
    ASSERT_TRUE(ladder.pending());
    ladder.publishRows();
    EXPECT_STREQ(ladder.lastReason(), "book");
    ASSERT_TRUE(mailbox.take(rendered, ladder.generation()));
    EXPECT_FALSE(rendered->valid);
    EXPECT_DOUBLE_EQ(rendered->bestBid, 0);
    EXPECT_DOUBLE_EQ(rendered->bestAsk, 0);
}

TEST_F(OrderBookReplicaManagerTest, LastLeaseDetachesLadderBeforeReleaseAndQueuedRepublishIsSafe) {
    SymbolSubscriptionManager leases;
    chart::LadderMailbox mailbox;
    chart::BookLadderFeed ladder{mailbox};
    MappingFrameContext frame;
    frame.raster.valid = true;
    frame.raster.tick = 0.1;
    frame.raster.drawnMinPrice = 299;
    frame.raster.drawnMaxPrice = 302;
    ladder.setPorts({[&] { return frame; }, {}, {}, [] { return 0; }, {}});
    ladder.setEnabled(true);
    const auto apply = [&](const QVector<SymbolSubscriptionManager::Action>& actions) {
        const auto generationBeforeActions = ladder.generation();
        for (const auto& action : actions) {
            switch (action.kind) {
            case SymbolSubscriptionManager::Action::Subscribe: books.subscribe(action.symbol); break;
            // MainWindow's synchronous setActiveSymbol performs this detach before Unsubscribe.
            case SymbolSubscriptionManager::Action::Activate:
                if (action.consumer == "chart") ladder.beginGeneration();
                break;
            case SymbolSubscriptionManager::Action::Unsubscribe:
                ASSERT_GT(ladder.generation(), generationBeforeActions)
                    << "Activate must detach the ladder before Unsubscribe";
                ASSERT_FALSE(ladder.pending());
                books.unsubscribe(action.symbol);
                break;
            case SymbolSubscriptionManager::Action::Refused: break;
            }
        }
    };
    apply(leases.request("chart", "BTC-USD"));
    apply(leases.acknowledged("BTC-USD"));
    snapshot();
    ladder.publish(book());
    ladder.publishRows();
    auto rendered = std::make_unique<chart::LadderSnapshot>();
    ASSERT_TRUE(mailbox.take(rendered, ladder.generation()));
    ASSERT_TRUE(rendered->valid);
    const auto oldRenderGeneration = rendered->generation;
    apply(leases.request("dom", "BTC-USD"));
    apply(leases.request("dom", "ETH-USD"));
    apply(leases.acknowledged("ETH-USD"));
    EXPECT_TRUE(books.replicas().contains("BTC-USD")); // Chart still holds it.
    EXPECT_FALSE(book().isEmpty());
    QMetaObject::invokeMethod(&ladder, [&] { ladder.onFrameChanged(); }, Qt::QueuedConnection);
    apply(leases.request("chart", "ETH-USD"));
    EXPECT_FALSE(ladder.pending());
    EXPECT_FALSE(books.replicas().contains("BTC-USD"));
    EXPECT_GT(ladder.generation(), oldRenderGeneration);
    // A render-side snapshot owns its rows even after the replica has gone away.
    EXPECT_DOUBLE_EQ(rendered->bestBid, 300);
    EXPECT_DOUBLE_EQ(rendered->bestAsk, 301);
    QCoreApplication::sendPostedEvents(&ladder, QEvent::MetaCall);
    ladder.publishRows();
    EXPECT_STREQ(ladder.lastReason(), "book");
    ASSERT_TRUE(mailbox.take(rendered, ladder.generation()));
    EXPECT_FALSE(rendered->valid);
}

TEST_F(OrderBookReplicaManagerTest, ClearReleasesCapacityBeforeSmallerBandOrCoarserTick) {
    LiveOrderBook replica{"BTC-USD"};
    for (const auto [band, tick] : {std::pair{0.01, 0.001}, std::pair{0.05, 0.1}}) {
        replica.initialize(285, 315, 0.001);
        const size_t before = approxBookBytes(replica);
        ASSERT_GT(before, 0u);
        replica.clear();
        EXPECT_EQ(replica.getBids().capacity(), 0u);
        EXPECT_EQ(replica.getAsks().capacity(), 0u);
        EXPECT_EQ(approxBookBytes(replica), 0u);
        replica.initialize(300 * (1 - band), 300 * (1 + band), tick);
        LiveOrderBook cold;
        cold.initialize(300 * (1 - band), 300 * (1 + band), tick);
        EXPECT_EQ(approxBookBytes(replica), approxBookBytes(cold));
        EXPECT_LT(approxBookBytes(replica), before);
    }
}

// Signal receivers below act from inside the announcement, as a direct connection may.
// Map order is unspecified, so they pick their targets relative to the announced symbol.
TEST_F(OrderBookReplicaManagerTest, DisconnectWithdrawsEveryBookBeforeTheFirstAnnouncement) {
    const QStringList symbols{"A-USD", "B-USD", "C-USD"};
    std::vector<const LiveOrderBook*> borrowed;
    for (const auto& symbol : symbols) {
        books.subscribe(symbol);
        snapshot(symbol);
        borrowed.push_back(&book(symbol.toStdString()));
    }
    updates.clear();
    int rowsSeen = 0;
    QObject::connect(&books, &OrderBookReplicaManager::liveOrderBookUpdated, &books,
        [&](const QString&, const std::vector<BookDelta>&) {
            for (const auto* ladder : borrowed) rowsSeen += !ladder->isEmpty();
        });
    books.onDisconnected();
    EXPECT_EQ(rowsSeen, 0);
    std::sort(updates.begin(), updates.end());
    EXPECT_EQ(updates, (std::vector<std::pair<QString, size_t>>{{"A-USD", 0}, {"B-USD", 0}, {"C-USD", 0}}));
    for (int i = 0; i < symbols.size(); ++i) { // Borrowed ladders outlive the disconnect.
        EXPECT_TRUE(active(symbols[i].toStdString()));
        EXPECT_EQ(&book(symbols[i].toStdString()), borrowed[i]);
    }
    books.onDisconnected();
    EXPECT_EQ(updates.size(), 3u); // Nothing is left to withdraw.
}

TEST_F(OrderBookReplicaManagerTest, DisconnectReceiverMayReleaseTheWithdrawnBook) {
    for (const auto* symbol : {"A-USD", "B-USD", "C-USD"}) {
        books.subscribe(symbol);
        snapshot(symbol);
    }
    updates.clear();
    QObject::connect(&books, &OrderBookReplicaManager::liveOrderBookUpdated, &books,
        [&](const QString& symbol, const std::vector<BookDelta>&) {
            if (active(symbol.toStdString())) books.unsubscribe(symbol);
        });
    books.onDisconnected();
    std::sort(updates.begin(), updates.end()); // The withdrawal, then the release's own.
    EXPECT_EQ(updates, (std::vector<std::pair<QString, size_t>>{
        {"A-USD", 0}, {"A-USD", 0}, {"B-USD", 0}, {"B-USD", 0}, {"C-USD", 0}, {"C-USD", 0}}));
    EXPECT_TRUE(books.replicas().empty());
    EXPECT_EQ(pendingCount(), 0u);
    EXPECT_FALSE(timerActive());
}

TEST_F(OrderBookReplicaManagerTest, DisconnectReceiverMayReleaseTheOtherBooks) {
    const QStringList symbols{"A-USD", "B-USD", "C-USD"};
    for (const auto& symbol : symbols) {
        books.subscribe(symbol);
        snapshot(symbol);
    }
    updates.clear();
    QString first;
    QObject::connect(&books, &OrderBookReplicaManager::liveOrderBookUpdated, &books,
        [&](const QString& symbol, const std::vector<BookDelta>&) {
            if (!first.isEmpty()) return;
            first = symbol;
            for (const auto& other : symbols)
                if (other != symbol) books.unsubscribe(other);
        });
    books.onDisconnected();
    std::sort(updates.begin(), updates.end()); // One each: a release already withdrew the others.
    EXPECT_EQ(updates, (std::vector<std::pair<QString, size_t>>{{"A-USD", 0}, {"B-USD", 0}, {"C-USD", 0}}));
    EXPECT_EQ(books.replicas().size(), 1u);
    EXPECT_TRUE(active(first.toStdString()));
}

TEST_F(OrderBookReplicaManagerTest, DisconnectReceiverMayAddManySubscriptions) {
    const QStringList symbols{"A-USD", "B-USD", "C-USD", "D-USD", "E-USD"};
    for (const auto& symbol : symbols) {
        books.subscribe(symbol);
        snapshot(symbol);
    }
    updates.clear();
    bool added = false;
    QObject::connect(&books, &OrderBookReplicaManager::liveOrderBookUpdated, &books,
        [&](const QString&, const std::vector<BookDelta>&) {
            if (std::exchange(added, true)) return;
            for (int i = 0; i < 200; ++i) books.subscribe(QString("NEW%1-USD").arg(i)); // Grows every map.
        });
    books.onDisconnected();
    std::sort(updates.begin(), updates.end());
    EXPECT_EQ(updates, (std::vector<std::pair<QString, size_t>>{
        {"A-USD", 0}, {"B-USD", 0}, {"C-USD", 0}, {"D-USD", 0}, {"E-USD", 0}}));
    for (const auto& symbol : symbols) EXPECT_TRUE(book(symbol.toStdString()).isEmpty());
    EXPECT_EQ(pendingCount(), 200u);
    EXPECT_TRUE(timerActive());
}

TEST_F(OrderBookReplicaManagerTest, DisconnectKeepsABookThatAReceiverReplacedWithANewSnapshot) {
    const QStringList symbols{"A-USD", "B-USD", "C-USD"};
    for (const auto& symbol : symbols) {
        books.subscribe(symbol);
        snapshot(symbol, 100);
    }
    updates.clear();
    QString first;
    QObject::connect(&books, &OrderBookReplicaManager::liveOrderBookUpdated, &books,
        [&](const QString& symbol, const std::vector<BookDelta>&) {
            if (!first.isEmpty()) return;
            first = symbol;
            for (const auto& other : symbols) {
                if (other == symbol) continue;
                books.subscribe(other);
                snapshot(other, 1); // The new session counts versions from the start.
            }
        });
    books.onDisconnected();
    for (const auto& symbol : symbols)
        EXPECT_EQ(book(symbol.toStdString()).isEmpty(), symbol == first) << qPrintable(symbol);
    ASSERT_EQ(updates.size(), 3u); // No withdrawal follows the two new books.
    EXPECT_EQ(updates[0], (std::pair<QString, size_t>{first, 0}));
    EXPECT_GT(updates[1].second, 0u);
    EXPECT_GT(updates[2].second, 0u);
}

TEST_F(OrderBookReplicaManagerTest, DisconnectStillWithdrawsABookThatAReceiverOnlyResubscribed) {
    const QStringList symbols{"A-USD", "B-USD", "C-USD"};
    for (const auto& symbol : symbols) {
        books.subscribe(symbol);
        snapshot(symbol);
    }
    updates.clear();
    bool done = false;
    QObject::connect(&books, &OrderBookReplicaManager::liveOrderBookUpdated, &books,
        [&](const QString&, const std::vector<BookDelta>&) {
            if (std::exchange(done, true)) return;
            for (const auto& symbol : symbols) books.subscribe(symbol);
        });
    books.onDisconnected();
    std::sort(updates.begin(), updates.end()); // subscribe() withdraws nothing itself.
    EXPECT_EQ(updates, (std::vector<std::pair<QString, size_t>>{{"A-USD", 0}, {"B-USD", 0}, {"C-USD", 0}}));
    EXPECT_EQ(pendingCount(), 3u);
    EXPECT_TRUE(timerActive());
    for (const auto& symbol : symbols) {
        EXPECT_EQ(generation(symbol.toStdString()), 2u);
        snapshot(symbol);
        EXPECT_FALSE(book(symbol.toStdString()).isEmpty());
    }
}

TEST_F(OrderBookReplicaManagerTest, DisconnectReceiverMayReleaseFromTheStaleClear) {
    makeAllStale({"A-USD", "B-USD", "C-USD"});
    staleChanges.clear();
    bool staleSeen = false;
    QObject::connect(&books, &OrderBookReplicaManager::bookSnapshotStaleChanged, &books,
        [&](const QString& symbol, bool) {
            staleSeen |= books.isBookSnapshotStale(symbol);
            if (active(symbol.toStdString())) books.unsubscribe(symbol);
        });
    books.onDisconnected();
    EXPECT_FALSE(staleSeen); // The state already agrees with the announcement.
    std::sort(staleChanges.begin(), staleChanges.end());
    EXPECT_EQ(staleChanges, (std::vector<std::pair<QString, bool>>{{"A-USD", false}, {"B-USD", false}, {"C-USD", false}}));
    EXPECT_EQ(pendingCount(), 0u);
}

TEST_F(OrderBookReplicaManagerTest, DisconnectClearsStaleOnceForBooksReleasedByAnotherReceiverCall) {
    const QStringList symbols{"A-USD", "B-USD", "C-USD"};
    makeAllStale(symbols);
    staleChanges.clear();
    bool done = false;
    QObject::connect(&books, &OrderBookReplicaManager::bookSnapshotStaleChanged, &books,
        [&](const QString& announced, bool) {
            if (std::exchange(done, true)) return;
            for (const auto& other : symbols)
                if (other != announced) books.unsubscribe(other);
        });
    books.onDisconnected();
    std::sort(staleChanges.begin(), staleChanges.end()); // A stale mark is always taken back, once.
    EXPECT_EQ(staleChanges, (std::vector<std::pair<QString, bool>>{{"A-USD", false}, {"B-USD", false}, {"C-USD", false}}));
}

TEST_F(OrderBookReplicaManagerTest, ResubscribeFromTheStaleClearKeepsItsPendingRequest) {
    makeAllStale({"A-USD", "B-USD", "C-USD"});
    staleChanges.clear();
    QStringList again;
    QObject::connect(&books, &OrderBookReplicaManager::bookSnapshotStaleChanged, &books,
        [&](const QString& symbol, bool) {
            if (again.contains(symbol)) return;
            again.push_back(symbol);
            books.subscribe(symbol);
            books.subscribe(symbol + "-NEW");
        });
    books.onDisconnected();
    EXPECT_EQ(staleChanges.size(), 3u);
    ASSERT_EQ(pendingCount(), 6u); // Otherwise a lost reply is never retried.
    EXPECT_TRUE(timerActive());
    for (const auto* symbol : {"A-USD", "B-USD", "C-USD"}) {
        EXPECT_TRUE(hasLastRequest(symbol));
        EXPECT_EQ(generation(symbol), 2u);
    }
    books.processBookSnapshotDeadlines(QDateTime::currentMSecsSinceEpoch() + 5000);
    for (const auto* symbol : {"A-USD", "B-USD", "C-USD"}) EXPECT_EQ(generation(symbol), 3u);
}

TEST_F(OrderBookReplicaManagerTest, NestedDisconnectAnnouncesEverythingOnce) {
    makeAllStale({"A-USD", "B-USD", "C-USD"});
    for (const auto* symbol : {"D-USD", "E-USD", "F-USD"}) {
        books.subscribe(symbol);
        snapshot(symbol);
    }
    staleChanges.clear();
    updates.clear();
    bool nestedStale = false, nestedBook = false;
    QObject::connect(&books, &OrderBookReplicaManager::bookSnapshotStaleChanged, &books,
        [&](const QString&, bool) { if (!std::exchange(nestedStale, true)) books.onDisconnected(); });
    QObject::connect(&books, &OrderBookReplicaManager::liveOrderBookUpdated, &books,
        [&](const QString&, const std::vector<BookDelta>&) { if (!std::exchange(nestedBook, true)) books.onDisconnected(); });
    books.onDisconnected();
    std::sort(staleChanges.begin(), staleChanges.end());
    std::sort(updates.begin(), updates.end());
    EXPECT_EQ(staleChanges, (std::vector<std::pair<QString, bool>>{{"A-USD", false}, {"B-USD", false}, {"C-USD", false}}));
    EXPECT_EQ(updates, (std::vector<std::pair<QString, size_t>>{{"D-USD", 0}, {"E-USD", 0}, {"F-USD", 0}}));
}

TEST_F(OrderBookReplicaManagerTest, NoStaleOrErrorForABookReleasedFromItsHealthChange) {
    const auto due = makeAllDue({"A-USD", "B-USD", "C-USD"});
    QStringList released;
    QObject::connect(&health, &MarketHealth::changed, &books, [&] {
        for (const auto* symbol : {"A-USD", "B-USD", "C-USD"}) {
            // The announced one is the only one whose health already says stale.
            if (released.isEmpty() && health.snapshot(symbol).state == MarketHealth::State::Stale) {
                released.push_back(symbol);
                books.unsubscribe(symbol);
            }
        }
    });
    books.processBookSnapshotDeadlines(due);
    ASSERT_EQ(released.size(), 1);
    EXPECT_FALSE(staleChanges.empty());
    for (const auto& [symbol, stale] : staleChanges)
        if (symbol == released.front()) EXPECT_FALSE(stale);
    EXPECT_FALSE(errors.contains("Order book snapshot stale: " + released.front()));
    EXPECT_EQ(std::count_if(staleChanges.begin(), staleChanges.end(), [](const auto& c) { return c.second; }), 2);
    EXPECT_EQ(errors.size(), 2); // The other two are still announced.
    EXPECT_TRUE(fallbackTimerActive());
}

TEST_F(OrderBookReplicaManagerTest, NoStaleOrErrorForOtherBooksReleasedDuringTheFirstOne) {
    const QStringList symbols{"A-USD", "B-USD", "C-USD"};
    const auto due = makeAllDue(symbols);
    QString first;
    QObject::connect(&health, &MarketHealth::changed, &books, [&] {
        if (!first.isEmpty()) return;
        for (const auto& symbol : symbols)
            if (health.snapshot(symbol).state == MarketHealth::State::Stale) first = symbol;
        for (const auto& symbol : symbols)
            if (!first.isEmpty() && symbol != first) books.unsubscribe(symbol);
    });
    books.processBookSnapshotDeadlines(due);
    ASSERT_FALSE(first.isEmpty());
    EXPECT_EQ(std::count_if(staleChanges.begin(), staleChanges.end(), [](const auto& c) { return c.second; }), 1);
    EXPECT_TRUE(std::count(staleChanges.begin(), staleChanges.end(), std::pair{first, true}));
    EXPECT_EQ(errors, (QStringList{"Order book snapshot stale: " + first}));
}

TEST_F(OrderBookReplicaManagerTest, NoStaleOrErrorForABookResubscribedFromItsHealthChange) {
    const auto due = makeAllDue({"BTC-USD"});
    const auto before = generation();
    bool done = false;
    QObject::connect(&health, &MarketHealth::changed, &books, [&] {
        if (health.snapshot("BTC-USD").state != MarketHealth::State::Stale || std::exchange(done, true)) return;
        books.subscribe("BTC-USD");
    });
    books.processBookSnapshotDeadlines(due);
    ASSERT_TRUE(done);
    EXPECT_EQ(generation(), before + 1);
    EXPECT_FALSE(books.isBookSnapshotStale("BTC-USD"));
    EXPECT_EQ(std::count(staleChanges.begin(), staleChanges.end(), std::pair<QString, bool>{"BTC-USD", true}), 0);
    EXPECT_TRUE(errors.empty());
    ASSERT_EQ(pendingCount(), 1u);
    EXPECT_FALSE(pending().retried); // The new request has its full course ahead.
    EXPECT_TRUE(timerActive());
    snapshot();
    EXPECT_FALSE(book().isEmpty());
}

TEST_F(OrderBookReplicaManagerTest, NoErrorForABookReleasedFromItsStaleChange) {
    const auto due = makeAllDue({"BTC-USD"});
    QObject::connect(&books, &OrderBookReplicaManager::bookSnapshotStaleChanged, &books,
        [&](const QString& symbol, bool stale) { if (stale) books.unsubscribe(symbol); });
    books.processBookSnapshotDeadlines(due);
    EXPECT_EQ(staleChanges, (std::vector<std::pair<QString, bool>>{{"BTC-USD", true}, {"BTC-USD", false}}));
    EXPECT_TRUE(errors.empty());
    EXPECT_FALSE(timerActive());
    EXPECT_FALSE(fallbackTimerActive());
}

TEST_F(OrderBookReplicaManagerTest, DisconnectDoesNotClearABookThatWentStaleAgain) {
    const QStringList symbols{"A-USD", "B-USD"};
    makeAllStale(symbols);
    staleChanges.clear();
    QString again;
    QObject::connect(&books, &OrderBookReplicaManager::bookSnapshotStaleChanged, &books,
        [&](const QString& announced, bool) {
            if (!again.isEmpty()) return;
            again = announced == symbols[0] ? symbols[1] : symbols[0];
            makeAllStale({again});
        });
    books.onDisconnected();
    EXPECT_TRUE(books.isBookSnapshotStale(again));
    ASSERT_FALSE(staleChanges.empty());
    EXPECT_EQ(staleChanges.back(), (std::pair{again, true}));
}

TEST_F(OrderBookReplicaManagerTest, NoStaleHealthForOtherBooksResubscribedDuringTheFirstOne) {
    const QStringList symbols{"A-USD", "B-USD", "C-USD"};
    const auto due = makeAllDue(symbols);
    QString first;
    QObject::connect(&health, &MarketHealth::changed, &books, [&] {
        if (!first.isEmpty()) return;
        for (const auto& symbol : symbols)
            if (health.snapshot(symbol).state == MarketHealth::State::Stale) first = symbol;
        for (const auto& symbol : symbols)
            if (!first.isEmpty() && symbol != first) books.subscribe(symbol);
    });
    books.processBookSnapshotDeadlines(due);
    ASSERT_FALSE(first.isEmpty());
    for (const auto& symbol : symbols) {
        health.subscriptionAcknowledged(symbol);
        EXPECT_EQ(health.snapshot(symbol).state, symbol == first ? MarketHealth::State::Stale
                                                                 : MarketHealth::State::WaitingForBook);
    }
}

TEST_F(OrderBookReplicaManagerTest, StaleBooksAfterAReleasedOneAreStillAnnounced) {
    QStringList symbols;
    for (int i = 0; i < 8; ++i) symbols.push_back(QString("S%1-USD").arg(i));
    const auto due = makeAllDue(symbols);
    QStringList released;
    QObject::connect(&books, &OrderBookReplicaManager::bookSnapshotStaleChanged, &books,
        [&](const QString& announced, bool) {
            if (!released.isEmpty()) return;
            for (const auto& symbol : symbols)
                if (symbol != announced && released.size() < 4) released.push_back(symbol);
            for (const auto& symbol : released) books.unsubscribe(symbol);
        });
    books.processBookSnapshotDeadlines(due);
    for (const auto& symbol : symbols) {
        EXPECT_EQ(errors.contains("Order book snapshot stale: " + symbol), !released.contains(symbol)) << qPrintable(symbol);
        EXPECT_EQ(std::count(staleChanges.begin(), staleChanges.end(), std::pair{symbol, true}), !released.contains(symbol));
    }
}

// Withdrawals outside a disconnect: an unavailable reply and an update with another tick.
struct BookWithdrawalReceiverTest : OrderBookReplicaManagerTest, testing::WithParamInterface<std::tuple<bool, bool>> {
    const std::pair<QString, size_t> withdrawn{"BTC-USD", 0};
    bool tickMismatch() const { return std::get<0>(GetParam()); }
    bool fromHealth() const { return std::get<1>(GetParam()); }
    void expectRecovered() {
        EXPECT_FALSE(book().isEmpty());
        EXPECT_TRUE(errors.empty());
        EXPECT_EQ(events.back(), "book"); // Nothing is taken back after the new rows.
        EXPECT_EQ(health.snapshot("BTC-USD").state, MarketHealth::State::Live);
        EXPECT_EQ(pendingCount(), 0u);
        EXPECT_FALSE(timerActive());
    }
    template <class Act> void withdraw(Act act) { // act runs once, from the health or the book signal
        books.subscribe("BTC-USD");
        health.subscriptionAcknowledged("BTC-USD");
        snapshot("BTC-USD", 100);
        auto once = [this, act, done = std::make_shared<bool>(false)] {
            if (book().isEmpty() && !std::exchange(*done, true)) act();
        };
        if (fromHealth()) QObject::connect(&health, &MarketHealth::changed, &books, once);
        else QObject::connect(&books, &OrderBookReplicaManager::liveOrderBookUpdated, &books, once);
        if (tickMismatch()) l2(QDateTime::currentMSecsSinceEpoch(), 101, 0.01);
        else books.onSnapshotReceived("BTC-USD", {}, {}, 0.1, generation(), "unavailable", 101);
    }
};
INSTANTIATE_TEST_SUITE_P(Signals, BookWithdrawalReceiverTest, testing::Combine(testing::Bool(), testing::Bool()),
    [](const auto& info) {
        return std::string(std::get<0>(info.param) ? "Tick" : "Unavailable") + (std::get<1>(info.param) ? "Health" : "Book");
    });

TEST_P(BookWithdrawalReceiverTest, ReleaseLeavesNothingBehind) {
    withdraw([this] { books.unsubscribe("BTC-USD"); });
    EXPECT_TRUE(errors.empty());
    // The release's own withdrawal, after the one that a book receiver reacted to.
    EXPECT_EQ(std::count(updates.begin(), updates.end(), std::pair<QString, size_t>{"BTC-USD", 0}), fromHealth() ? 1 : 2);
    EXPECT_EQ(pendingCount(), 0u); // Otherwise the retry subscribes a released symbol again.
    EXPECT_EQ(versionCount(), 0u);
    EXPECT_FALSE(timerActive());
    const auto released = generation();
    books.processBookSnapshotDeadlines(QDateTime::currentMSecsSinceEpoch() + 6000);
    EXPECT_EQ(generation(), released);
}

TEST_P(BookWithdrawalReceiverTest, ResubscribeStartsClean) {
    withdraw([this] { books.subscribe("BTC-USD"); });
    EXPECT_TRUE(errors.empty());
    EXPECT_EQ(updates.back(), withdrawn); // subscribe() announces nothing, so the rows still have to go.
    EXPECT_EQ(pendingCount(), 1u);
    snapshot("BTC-USD", 1); // The new subscription may count versions from the start.
    EXPECT_FALSE(book().isEmpty());
}

TEST_P(BookWithdrawalReceiverTest, ANewerSnapshotEndsTheWithdrawal) {
    withdraw([this] { snapshot("BTC-USD", 102); });
    expectRecovered();
    EXPECT_EQ(generation(), 1u);
}

TEST_P(BookWithdrawalReceiverTest, ASnapshotAfterResubscribeEndsTheWithdrawal) {
    withdraw([this] {
        books.subscribe("BTC-USD");
        health.subscriptionAcknowledged("BTC-USD");
        snapshot("BTC-USD", 1);
    });
    expectRecovered();
    EXPECT_EQ(generation(), 2u);
}

TEST_P(BookWithdrawalReceiverTest, DisconnectStillWithdrawsTheRowsWithoutAnError) {
    withdraw([this] { books.onDisconnected(); }); // It finds the book empty already and announces nothing.
    EXPECT_EQ(updates.back(), withdrawn);
    EXPECT_TRUE(errors.empty());
    EXPECT_EQ(pendingCount(), 0u);
    EXPECT_FALSE(timerActive());
}

TEST_P(BookWithdrawalReceiverTest, AnUntouchedSubscriptionIsStillReported) {
    const auto before = QDateTime::currentMSecsSinceEpoch();
    const LiveOrderBook* borrowed = nullptr;
    withdraw([&] { borrowed = &book(); });
    const auto after = QDateTime::currentMSecsSinceEpoch();
    ASSERT_EQ(borrowed, &book()); // The same ladder object, emptied before the first signal.
    EXPECT_TRUE(borrowed->isEmpty());
    EXPECT_EQ(errors.size(), 1);
    EXPECT_EQ(events, (QStringList{"book", "empty", "error"}));
    ASSERT_EQ(pendingCount(), 1u);
    const auto deadline = pending().deadlineMs;
    EXPECT_GE(deadline, before + 5000);
    EXPECT_LE(deadline, after + 5000);
    EXPECT_FALSE(pending().retried);
    EXPECT_TRUE(timerActive());
    snapshot("BTC-USD", 100);
    EXPECT_TRUE(book().isEmpty()); // Older than the withdrawal.
    books.onSnapshotReceived("BTC-USD", {}, {}, 0.1, generation(), "unavailable", 102);
    EXPECT_EQ(pending().deadlineMs, deadline); // Another refusal does not restart the clock,
    EXPECT_EQ(updates.back(), withdrawn);
    EXPECT_EQ(errors.size(), 2);               // but is reported.
    snapshot("BTC-USD", 102);
    EXPECT_FALSE(book().isEmpty());
}
