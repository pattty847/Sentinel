// GUI-thread owner of main-chart subscription leases, pending switches, refusal/failure
// state, offline selection, and the switch and held-retry timers.
// Lifecycle: request -> pending (timeout) -> activate | refused | abandoned -> held retry.
// Disconnect abandons pending switches; connect reacquires held leases before offline
// requests or the initial selection. The window owns connection/config/current-symbol facts.
// Side-effect order is contractual: keep sink calls interleaved with state changes in
// their existing order. Destroy this owner before any sink dependency begins teardown.
#pragma once

#include "SymbolSubscriptionManager.hpp"
#include <QJsonObject>
#include <QObject>
#include <QTimer>
#include <functional>
#include <string>
#include <vector>

class SymbolSwitchController : public QObject {
public:
    struct Sink {
        std::function<bool()> connected;
        std::function<const QString&()> currentSymbol;
        std::function<void(const QString&)> setCurrentSymbol;
        std::function<void(const QString&)> showMessage;
        std::function<void()> clearMessage;
        std::function<void(const QString&)> inputText;
        std::function<void(const QString&, const QString&, const QString&, const QString&)> chartSwitchState;
        std::function<void(const QString&)> subscribe, unsubscribe;
        std::function<void()> supersede;
        std::function<void(const QString&)> complete;
        std::function<void(const QString&, const QString&, const QString&)> fail;
        std::function<void(const QString&)> activated, configuredHistory, tpoHistory;
        // Window button/pager work between disconnect state and reconnect actions.
        std::function<void(bool)> connectionControls;
    };

    explicit SymbolSwitchController(Sink sink, int symbolSwitchTimeoutMs = 4800);
    // Quiesce before window teardown; chart detachment still reads subscription facts.
    void stopTimers();
    bool subscribeSymbol(const QString& symbol);
    void syncWatchlistChartState();
    void onConnectionStatusChanged(bool connected, bool wasConnected);
    void serverConfigUpdated(const std::vector<std::string>& defaultSymbols);
    void subscriptionAcknowledged(const QString& symbol);
    void subscriptionRefused(const QString& symbol, int cap, const QString& message);
    bool subscribed() const { return m_userSubscribed; }
    const QString& pendingSymbol() const { return m_pendingSymbolSwitch; }
    const QString& failureSymbol() const { return m_chartSwitchFailureSymbol; }
    const QString& failureReason() const { return m_chartSwitchFailureReason; }
    const QJsonObject& lastSubscriptionRefusal() const { return m_lastSubscriptionRefusal; }

private:
    friend struct MainWindowSymbolLifecyclePeer;
    friend struct SymbolSwitchControllerPeer;
    void requestMainSymbol(const QString& symbol);
    void startPendingSymbolSwitch(const QString& symbol);
    void abandonPendingSymbolSwitch(const QString& code, const QString& message);
    bool armHeldRetry(const QString& message);
    void retryHeldSymbol();
    void applySubscriptionActions(const QVector<SymbolSubscriptionManager::Action>& actions);

    Sink m_sink;
    SymbolSubscriptionManager m_symbolSubscriptions;
    QString m_pendingSymbolSwitch;
    QTimer m_symbolSwitchTimer;
    int m_symbolSwitchTimeoutMs = 4800;
    QTimer m_heldRetryTimer;
    int m_heldRetryAttempt = 0;
    QString m_refusedSymbol;
    QString m_chartSwitchFailureSymbol, m_chartSwitchFailureReason;
    QString m_offlineRequestedSymbol;
    bool m_initialSubscriptionAttempted = false;
    bool m_symbolSelectionRequested = false;
    bool m_userSubscribed = false;
    QJsonObject m_lastSubscriptionRefusal;
};
