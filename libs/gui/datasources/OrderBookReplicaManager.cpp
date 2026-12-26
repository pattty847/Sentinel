#include "OrderBookReplicaManager.hpp"
#include "SentinelLogging.hpp"
#include "../models/PriceUnits.hpp"
#include <QDateTime>
#include <algorithm>
#include <climits>
#include <cmath>
#include <utility>

namespace {
std::pair<double, double> computeBandRange(const std::vector<OrderBookLevel>& bids,
                                           const std::vector<OrderBookLevel>& asks,
                                           double bandPct) {
    double bestBid = 0.0;
    double bestAsk = 0.0;
    double minPrice = 0.0;
    double maxPrice = 0.0;
    bool hasPrice = false;

    for (const auto& level : bids) {
        if (level.price > bestBid) {
            bestBid = level.price;
        }
        if (!hasPrice) {
            minPrice = level.price;
            maxPrice = level.price;
            hasPrice = true;
        } else {
            minPrice = std::min(minPrice, level.price);
            maxPrice = std::max(maxPrice, level.price);
        }
    }

    for (const auto& level : asks) {
        if (bestAsk <= 0.0 || level.price < bestAsk) {
            bestAsk = level.price;
        }
        if (!hasPrice) {
            minPrice = level.price;
            maxPrice = level.price;
            hasPrice = true;
        } else {
            minPrice = std::min(minPrice, level.price);
            maxPrice = std::max(maxPrice, level.price);
        }
    }

    if (bestBid > 0.0 && bestAsk > 0.0) {
        const double mid = (bestBid + bestAsk) * 0.5;
        const double halfRange = mid * bandPct;
        return {mid - halfRange, mid + halfRange};
    }

    if (hasPrice && maxPrice > minPrice) {
        const double pad = std::max(1e-6, (maxPrice - minPrice) * 0.10);
        return {std::max(0.0, minPrice - pad), maxPrice + pad};
    }

    return {0.0, 1.0};
}
}

OrderBookReplicaManager::OrderBookReplicaManager(
    SentinelStreamClient& client, MarketHealth& health,
    std::function<bool(const std::string&, const char*)> permitted,
    std::function<const ServerConfig&()> config)
    : m_client(client), m_marketHealth(health), m_permitted(std::move(permitted)), m_config(std::move(config))
{
    m_bookSnapshotTimer.setSingleShot(true);
    m_bookSnapshotTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_bookSnapshotTimer, &QTimer::timeout, this, [this] {
        processBookSnapshotDeadlines(QDateTime::currentMSecsSinceEpoch());
    });
    m_staleFallbackTimer.setSingleShot(true);
    m_staleFallbackTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_staleFallbackTimer, &QTimer::timeout, this, [this] {
        processBookSnapshotDeadlines(QDateTime::currentMSecsSinceEpoch());
    });
}

void OrderBookReplicaManager::onConnected() {
    // The adapter's consumers redeclare subscriptions after connectionStatusChanged.
}

void OrderBookReplicaManager::onDisconnected() {
    m_bookSnapshotTimer.stop();
    m_staleFallbackTimer.stop();
    std::vector<QString> wereStale, withdrawn;
    for (const auto& [symbol, pending] : m_pendingBookSnapshots) {
        if (pending.stale) wereStale.push_back(QString::fromStdString(symbol));
    }
    m_pendingBookSnapshots.clear();
    m_lastSnapshotRequestMs.clear();
    m_bookVersions.clear();
    for (auto& [symbol, book] : m_replicaBooks) {
        if (!book) continue;
        const bool held = book->getTickSize() > 0;
        book->clear();
        if (held) withdrawn.push_back(QString::fromStdString(symbol));
    }
    // Signals last: a receiver may release or resubscribe any symbol from inside them.
    for (const auto& symbol : wereStale) {
        if (!isBookSnapshotStale(symbol)) emit bookSnapshotStaleChanged(symbol, false);
    }
    for (const auto& symbol : withdrawn) {
        // Consumers withdraw cached rows and top (an empty update is no receive). A release
        // has withdrawn them itself, and a newer snapshot has replaced them.
        const auto it = m_replicaBooks.find(symbol.toStdString());
        if (it != m_replicaBooks.end() && it->second->getTickSize() <= 0) emit liveOrderBookUpdated(symbol, {});
    }
}

void OrderBookReplicaManager::subscribe(const QString& symbol) {
    if (!m_permitted(symbol.toStdString(), "subscribe")) return;
    const bool wasStale = isBookSnapshotStale(symbol);
    m_marketHealth.subscriptionRequested(symbol);
    m_client.subscribe(symbol.toStdString());
    m_activeBookSymbols.insert(symbol.toStdString());
    const auto nowMs = QDateTime::currentMSecsSinceEpoch();
    m_lastSnapshotRequestMs[symbol.toStdString()] = nowMs;
    m_pendingBookSnapshots[symbol.toStdString()] = {nowMs + 5000, false, false};
    scheduleBookSnapshotDeadline(nowMs);
    scheduleStaleFallback(nowMs);
    m_bookVersions.erase(symbol.toStdString());
    if (wasStale) emit bookSnapshotStaleChanged(symbol, false);

    // Initialize on snapshot for the authoritative range. A repeated subscribe (e.g.
    // reconnect) clears the still-active replica so its old top cannot seed the chart.
    std::string s = symbol.toStdString();
    if (auto it = m_replicaBooks.find(s); it == m_replicaBooks.end()) {
        m_replicaBooks.emplace(s, std::make_unique<LiveOrderBook>(s));
    } else if (it->second) {
        const bool held = it->second->getTickSize() > 0;
        it->second->clear();
        if (held) emit liveOrderBookUpdated(symbol, {}); // consumers withdraw what they show
    }
}

void OrderBookReplicaManager::unsubscribe(const QString& symbol) {
    const bool wasStale = isBookSnapshotStale(symbol);
    m_marketHealth.subscriptionReleased(symbol);
    m_client.unsubscribe(symbol.toStdString());
    m_activeBookSymbols.erase(symbol.toStdString());
    m_pendingBookSnapshots.erase(symbol.toStdString());
    m_lastSnapshotRequestMs.erase(symbol.toStdString());
    m_bookVersions.erase(symbol.toStdString());
    // A pending subscription can be abandoned without activating a replacement.
    // Erase before withdrawal: MainWindow's synchronous update handler re-points
    // the current ladder at getDirectLiveOrderBook's static empty book and stops
    // its timer before another read. Retained GUI-thread readers must handle this
    // withdrawal synchronously; DOM/Agent API readers borrow only within a call.
    // Render mailboxes own copied rows; queued stream deliveries carry values and
    // both receive handlers reject inactive symbols before replica lookup/creation.
    m_replicaBooks.erase(symbol.toStdString());
    emit liveOrderBookUpdated(symbol, {});
    const auto nowMs = QDateTime::currentMSecsSinceEpoch();
    scheduleBookSnapshotDeadline(nowMs);
    scheduleStaleFallback(nowMs);
    if (wasStale) emit bookSnapshotStaleChanged(symbol, false);
}

bool OrderBookReplicaManager::isBookSnapshotStale(const QString& symbol) const {
    const auto it = m_pendingBookSnapshots.find(symbol.toStdString());
    return it != m_pendingBookSnapshots.end() && it->second.stale;
}

void OrderBookReplicaManager::processBookSnapshotDeadlines(qint64 nowMs) {
    std::vector<std::string> retrySymbols;
    std::vector<QString> staleSymbols;
    for (auto& [symbol, pending] : m_pendingBookSnapshots) {
        if (pending.stale) {
            if (nowMs >= pending.nextFallbackAttemptMs) {
                if (m_permitted(symbol, "stale book fallback retry")) {
                    m_lastSnapshotRequestMs[symbol] = nowMs;
                    pending.nextFallbackAttemptMs = nowMs + 60000;
                    sLog_Warning("Stale book fallback re-requested: symbol=" << symbol);
                    m_client.subscribe(symbol);
                } else {
                    pending.nextFallbackAttemptMs = nowMs + 60000;
                }
            }
            continue;
        }
        if (nowMs < pending.deadlineMs) continue;
        const auto lastRequest = m_lastSnapshotRequestMs.find(symbol);
        // A post-disconnect pending entry may have no request timestamp yet.
        const qint64 lastRequestMs = lastRequest != m_lastSnapshotRequestMs.end()
            ? lastRequest->second : nowMs;
        if (!pending.retried) {
            if (!m_permitted(symbol, "book snapshot retry")) {
                pending.stale = true;
                pending.nextStaleRetryMs = nowMs + pending.staleRetryBackoffMs;
                pending.nextFallbackAttemptMs = lastRequestMs + 60000;
                staleSymbols.push_back(QString::fromStdString(symbol));
                continue;
            }
            pending.retried = true;
            pending.deadlineMs = nowMs + 5000;
            m_lastSnapshotRequestMs[symbol] = nowMs;
            retrySymbols.push_back(symbol);
        } else {
            pending.stale = true;
            pending.nextStaleRetryMs = nowMs + pending.staleRetryBackoffMs;
            pending.nextFallbackAttemptMs = lastRequestMs + 60000;
            sLog_Error("Book snapshot stale: symbol=" << symbol << " retry=1");
            staleSymbols.push_back(QString::fromStdString(symbol));
        }
    }
    for (const auto& symbol : retrySymbols) {
        sLog_Warning("Book snapshot timeout: symbol=" << symbol << " retry=1");
        m_client.subscribe(symbol);
    }
    for (const auto& symbol : staleSymbols) {
        // A receiver of any of these may release, resubscribe or recover this or a later symbol.
        if (!isBookSnapshotStale(symbol)) continue;
        m_marketHealth.bookStale(symbol);
        if (isBookSnapshotStale(symbol)) emit bookSnapshotStaleChanged(symbol, true);
        if (isBookSnapshotStale(symbol)) emit errorOccurred(QString("Order book snapshot stale: %1").arg(symbol));
    }
    scheduleBookSnapshotDeadline(nowMs);
    scheduleStaleFallback(nowMs);
}

void OrderBookReplicaManager::scheduleBookSnapshotDeadline(qint64 nowMs) {
    qint64 nextMs = 0;
    for (const auto& [symbol, pending] : m_pendingBookSnapshots) {
        if (!pending.stale && (nextMs == 0 || pending.deadlineMs < nextMs))
            nextMs = pending.deadlineMs;
    }
    if (nextMs == 0) {
        m_bookSnapshotTimer.stop();
    } else {
        const auto waitMs = std::clamp(nextMs - nowMs, qint64{1}, qint64{INT_MAX});
        m_bookSnapshotTimer.start(static_cast<int>(waitMs));
    }
}

void OrderBookReplicaManager::scheduleStaleFallback(qint64 nowMs) {
    qint64 nextMs = 0;
    for (const auto& [symbol, pending] : m_pendingBookSnapshots) {
        if (pending.stale && (nextMs == 0 || pending.nextFallbackAttemptMs < nextMs))
            nextMs = pending.nextFallbackAttemptMs;
    }
    if (nextMs == 0) {
        m_staleFallbackTimer.stop();
    } else {
        const auto waitMs = std::clamp(nextMs - nowMs, qint64{1}, qint64{INT_MAX});
        m_staleFallbackTimer.start(static_cast<int>(waitMs));
    }
}

const LiveOrderBook& OrderBookReplicaManager::getDirectLiveOrderBook(const std::string& productId) const {
    auto it = m_replicaBooks.find(productId);
    if (it != m_replicaBooks.end() && it->second) {
        return *it->second;
    }
    static LiveOrderBook empty;
    return empty;
}

void OrderBookReplicaManager::onSnapshotReceived(const QString& productId, const std::vector<OrderBookLevel>& bids,
                                               const std::vector<OrderBookLevel>& asks, double tickSize,
                                               quint64 deliveryGeneration, const QString& status,
                                               uint64_t bookVersion) {
    std::string symbol = productId.toStdString();
    if (!m_activeBookSymbols.contains(symbol) ||
        deliveryGeneration != m_client.bookDeliveryGeneration(symbol)) return;
    if (auto previous = m_bookVersions.find(symbol); previous != m_bookVersions.end() &&
        (bookVersion == 0 || bookVersion < previous->second ||
         (bookVersion == previous->second && !m_pendingBookSnapshots.contains(symbol)))) return;
    // Any unavailable/one-sided server snapshot withdraws a previous ready book.
    if (bids.empty() || asks.empty() || !std::isfinite(tickSize) || tickSize <= 0 ||
        (!status.isEmpty() && status != QStringLiteral("ready"))) {
        if (auto it = m_replicaBooks.find(symbol); it != m_replicaBooks.end() && it->second)
            it->second->clear();
        m_pendingBookSnapshots.try_emplace(
            symbol, PendingBookSnapshot{QDateTime::currentMSecsSinceEpoch() + 5000, false, false});
        // Repeated unavailable replies must not restart the bounded retry clock.
        const auto nowMs = QDateTime::currentMSecsSinceEpoch();
        scheduleBookSnapshotDeadline(nowMs);
        scheduleStaleFallback(nowMs);
        if (bookVersion > 0) m_bookVersions[symbol] = bookVersion;
        sLog_Warning("Replica snapshot unavailable: symbol=" << productId << " status=" << status
                     << " tick=" << tickSize);
        // Signals last: a receiver may release, resubscribe or recover the book from inside them.
        m_marketHealth.bookUnavailable(productId, status);
        // Consumers withdraw cached rows and top, unless a release did or a newer snapshot replaced them.
        if (const auto it = m_replicaBooks.find(symbol); it != m_replicaBooks.end() && it->second->getTickSize() <= 0)
            emit liveOrderBookUpdated(productId, {});
        if (m_pendingBookSnapshots.contains(symbol) && deliveryGeneration == m_client.bookDeliveryGeneration(symbol))
            emit errorOccurred(QString("Order book unavailable: %1 (%2)").arg(productId, status));
        return;
    }
    const bool wasStale = isBookSnapshotStale(productId);
    {
        // The symbol's display unit (decided once) from its first two-sided book.
        // Only a finite, positive best bid and best ask lock the unit.
        double bestBid = 0, bestAsk = 0;
        for (const auto& level : bids)
            if (std::isfinite(level.price) && level.price > 0) bestBid = std::max(bestBid, level.price);
        for (const auto& level : asks)
            if (std::isfinite(level.price) && level.price > 0) bestAsk = bestAsk > 0 ? std::min(bestAsk, level.price) : level.price;
        if (bestBid > 0 && bestAsk > 0) PriceUnits::instance().observe(productId, (bestBid + bestAsk) * 0.5);
    }

    // Create or reset replica
    if (m_replicaBooks.find(symbol) == m_replicaBooks.end()) {
        m_replicaBooks.emplace(symbol, std::make_unique<LiveOrderBook>(symbol));
    }

    auto& book = *m_replicaBooks[symbol];

    // Re-initialize using banded range around best bid/ask.
    const double bandPct = m_config().orderbook.bandPct;
    const auto [minPrice, maxPrice] = computeBandRange(bids, asks, bandPct);
    // All consumers share this replica. Preserve the server's resolution rather
    // than deriving a display tick that would merge its adjacent price levels.
    book.initialize(minPrice, maxPrice, tickSize);

    std::vector<BookLevelUpdate> updates;
    updates.reserve(bids.size() + asks.size());

    for (const auto& level : bids) {
        updates.push_back({true, level.price, level.size});
    }
    for (const auto& level : asks) {
        updates.push_back({false, level.price, level.size});
    }

    auto now = std::chrono::system_clock::now();
    std::vector<BookDelta> deltas;
    book.applyUpdates(updates, now, &deltas);
    m_marketHealth.bookReceived(productId, QDateTime::currentMSecsSinceEpoch());
    if (bookVersion > 0) m_bookVersions[symbol] = bookVersion;
    m_pendingBookSnapshots.erase(symbol);
    const auto nowMs = QDateTime::currentMSecsSinceEpoch();
    scheduleBookSnapshotDeadline(nowMs);
    scheduleStaleFallback(nowMs);
    if (!deltas.empty()) {
        emit liveOrderBookUpdated(productId, deltas);
    }

    sLog_Data("Book snapshot applied: symbol=" << productId
              << " bids=" << bids.size() << " asks=" << asks.size()
              << " band=[" << minPrice << ".." << maxPrice << "]"
              << " tick=" << tickSize << " deltas=" << deltas.size());
    if (wasStale) emit bookSnapshotStaleChanged(productId, false);
}

void OrderBookReplicaManager::onL2UpdateReceivedAt(const QString& productId,
                                                const std::vector<BookLevelUpdate>& updates,
                                                double tickSize, quint64 deliveryGeneration, qint64 nowMs,
                                                uint64_t bookVersion) {
    std::string symbol = productId.toStdString();
    if (!m_activeBookSymbols.contains(symbol) ||
        deliveryGeneration != m_client.bookDeliveryGeneration(symbol)) return;
    if (auto previous = m_bookVersions.find(symbol); previous != m_bookVersions.end() &&
        (bookVersion == 0 || bookVersion <= previous->second)) return;
    if (auto pending = m_pendingBookSnapshots.find(symbol); pending != m_pendingBookSnapshots.end()) {
        // A delta seen before a usable snapshot means any older queued snapshot
        // cannot restore a complete book.
        if (bookVersion > 0) m_bookVersions[symbol] = bookVersion;
        if (pending->second.stale && nowMs >= pending->second.nextStaleRetryMs
            && m_permitted(symbol, "stale book snapshot retry")) {
            const qint64 delayMs = pending->second.staleRetryBackoffMs;
            pending->second.staleRetryBackoffMs = delayMs == 5000 ? 15000 : 60000;
            pending->second.nextStaleRetryMs = nowMs + pending->second.staleRetryBackoffMs;
            pending->second.nextFallbackAttemptMs = nowMs + 60000;
            m_lastSnapshotRequestMs[symbol] = nowMs;
            scheduleBookSnapshotDeadline(nowMs);
            scheduleStaleFallback(nowMs);
            sLog_Warning("Stale book snapshot re-requested: symbol=" << productId
                         << " nextRetryMs=" << pending->second.staleRetryBackoffMs);
            m_client.subscribe(symbol);
        }
        return;
    }
    auto it = m_replicaBooks.find(symbol);
    if (it == m_replicaBooks.end()) {
        if (bookVersion > 0) m_bookVersions[symbol] = bookVersion;
        sLog_DataN(5000, "L2 update dropped, no replica book: symbol=" << productId
                   << " levels=" << updates.size());
        return;
    }

    auto& book = *it->second;
    if (!std::isfinite(tickSize) || tickSize <= 0.0 || book.getTickSize() != tickSize) {
        sLog_Warning("L2 update tick disagrees with snapshot: symbol=" << productId
                     << " snapshotTick=" << book.getTickSize() << " deltaTick=" << tickSize);
        book.clear();
        if (bookVersion > 0) m_bookVersions[symbol] = bookVersion;
        m_pendingBookSnapshots.try_emplace(
            symbol, PendingBookSnapshot{nowMs + 5000, false, false});
        scheduleBookSnapshotDeadline(nowMs);
        scheduleStaleFallback(nowMs);
        // Signals last, as above.
        m_marketHealth.bookUnavailable(productId, QStringLiteral("Book tick changed; waiting for snapshot"));
        // Consumers withdraw cached rows and top, unless a release did or a newer snapshot replaced them.
        if (const auto it = m_replicaBooks.find(symbol); it != m_replicaBooks.end() && it->second->getTickSize() <= 0)
            emit liveOrderBookUpdated(productId, {});
        if (m_pendingBookSnapshots.contains(symbol) && deliveryGeneration == m_client.bookDeliveryGeneration(symbol))
            emit errorOccurred(QString("Order book tick mismatch: %1").arg(productId));
        return;
    }

    thread_local std::vector<BookDelta> deltas;
    deltas.clear();

    auto now = std::chrono::system_clock::now();
    book.applyUpdates(updates, now, &deltas);
    m_marketHealth.bookReceived(productId, nowMs, false);
    if (bookVersion > 0) m_bookVersions[symbol] = bookVersion;

    if (!deltas.empty()) {
        emit liveOrderBookUpdated(productId, deltas);
    }
}
