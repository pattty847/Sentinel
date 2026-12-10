// GUI-thread owner of replicas, pending snapshots, versions, active symbols and retry timers.
// Single-shot timers wake at the earliest pending snapshot deadline or stale fallback due time.
// Lifecycle: subscribe -> pending -> snapshot | one retry -> stale -> L2-driven or fallback retry;
// disconnect clears pending/version state and replica contents, retaining active subscriptions.
// L2 traffic drives stale retries with 5/15/60 s backoff because it proves a live book.
// A quiet book also gets one fallback request 60 s after its last snapshot request,
// allowing recovery when a snapshot reply was lost without treating silence as unhealthy.
#pragma once

#include "../../core/marketdata/model/TradeData.h"
#include "../../core/protocol/SentinelStreamClient.hpp"
#include "../models/MarketHealth.hpp"
#include <QObject>
#include <QTimer>
#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>

class OrderBookReplicaManager : public QObject {
    Q_OBJECT
public:
    OrderBookReplicaManager(SentinelStreamClient& client, MarketHealth& health,
                            std::function<bool(const std::string&, const char*)> permitted,
                            std::function<const ServerConfig&()> config);
    void subscribe(const QString& symbol);
    void unsubscribe(const QString& symbol);
    void onConnected();
    void onDisconnected();
    void onSnapshotReceived(const QString& productId, const std::vector<OrderBookLevel>& bids,
                            const std::vector<OrderBookLevel>& asks, double tickSize,
                            quint64 deliveryGeneration, const QString& status, uint64_t bookVersion);
    void onL2UpdateReceivedAt(const QString& productId, const std::vector<BookLevelUpdate>& updates,
                             double tickSize, quint64 deliveryGeneration, qint64 nowMs,
                             uint64_t bookVersion = 0);
    // GUI-thread borrow, valid until unsubscribe/destruction. Retained readers must
    // synchronously reacquire on liveOrderBookUpdated (including unsubscribe's empty
    // withdrawal), or detach before releasing their subscription.
    const LiveOrderBook& getDirectLiveOrderBook(const std::string& productId) const;
    bool isBookSnapshotStale(const QString& symbol) const;
    void processBookSnapshotDeadlines(qint64 nowMs);
    // Read-only inventory for the adapter's existing client.mem probe.
    const auto& replicas() const { return m_replicaBooks; }

signals:
    void liveOrderBookUpdated(const QString& symbol, const std::vector<BookDelta>& deltas);
    void bookSnapshotStaleChanged(const QString& symbol, bool stale);
    void errorOccurred(const QString& message);

private:
    friend struct CandleDataSourceTest;
    friend struct OrderBookReplicaManagerTest;
    SentinelStreamClient& m_client;
    MarketHealth& m_marketHealth;
    std::function<bool(const std::string&, const char*)> m_permitted;
    std::function<const ServerConfig&()> m_config;
    QTimer m_bookSnapshotTimer;
    QTimer m_staleFallbackTimer;
    struct PendingBookSnapshot {
        qint64 deadlineMs = 0;
        bool retried = false;
        bool stale = false;
        qint64 nextStaleRetryMs = 0;
        qint64 staleRetryBackoffMs = 5000;
        qint64 nextFallbackAttemptMs = 0;
    };
    std::unordered_map<std::string, PendingBookSnapshot> m_pendingBookSnapshots;
    std::unordered_map<std::string, qint64> m_lastSnapshotRequestMs;
    std::unordered_map<std::string, uint64_t> m_bookVersions;
    std::unordered_set<std::string> m_activeBookSymbols;
    mutable std::unordered_map<std::string, std::unique_ptr<LiveOrderBook>> m_replicaBooks;
    void scheduleBookSnapshotDeadline(qint64 nowMs);
    void scheduleStaleFallback(qint64 nowMs);
};
