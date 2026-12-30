// GUI-thread owner of main-chart subscription leases, pending switches, refusal/failure
// state, offline selection, and the switch and held-retry timers.
// Transition table (lease/switch are independent; held/requested/pending come from the manager).
// Reconnect means connected && !wasConnected; ack/refusal comparisons normalize their symbol.
// Any + malformed selection -> unchanged; no effects. Well-formed but host-disallowed selection
//   -> failure, publish, message, restore input. Valid, allowed selection -> UserSelected; clear
//   outcome, supersede if different, reset retry, clear message if different, request online /
//   WaitingToConnect offline, input, publish. Request rows below are after manager actions.
// Request with manager.pending(main) == symbol + Subscribe(symbol) sent -> Pending (inherit retry);
//   arm deadline, show switching, publish. Same pending without a send -> no deadline change.
// Request with manager.pending(main) != symbol -> Idle (or existing retry); retire switch deadline
//   after manager actions. Main Activate action -> Active; clear matching switch/message only,
//   reset retry/outcome, activate then complete. Non-main Activate/Refused actions are ignored.
// Reconnect -> clear failure, reacquire held leases, restore current input unless WaitingToConnect;
//   WaitingToConnect -> request waiting symbol; otherwise Unattempted + nonempty current + no held
//   -> AutomaticAttempted, request current symbol. Other startup states make no initial request.
// Non-user startup + nonempty default list + no refused symbol + allowed normalized first default
//   -> set input even if current == default; only if different: online -> AutomaticAttempted,
//   request default; offline -> set current, preserving startup state.
// Connected ack for a requested symbol + no main Activate + Unconfirmed + normalized ack == normalized current + held == current
//   -> Active; clear outcome, reset retry, clear message only with no pending switch, history then TPO.
// Nonempty Pending/WaitingToConnect + abandon -> Idle (or inherited retry); abandon manager request
//   (send actions only online), restore input, fail, scheduleRetry or message, publish.
// Main Refused action -> Idle (or inherited retry); retain lease, restore input, publish, record
//   failure, fail, scheduleRetry or message. No main Refused action + previously Unconfirmed,
//   requested held symbol refused + no pending switch -> record failure, scheduleRetry.
// Any refusal -> update last refusal JSON before actions; publish after processing (including stale).
// scheduleRetry: connected + HeldIdle + no pending switch -> keep existing retry deadline, or
//   RetryScheduled with next 5/15/60 s backoff and message; all other cases reject new retry.
// RetryScheduled + deadline -> Idle; only if connected + nonempty held: message, clear failure,
//   request held (Reacquiring). Pending + retry deadline -> drop inherited retry only; no sinks.
// Any + disconnect -> Unconfirmed; reset retry; abandon only if wasConnected + nonempty switch.
// Every connection event -> controls after disconnect handling, reconnect work if its edge, publish.
// Any + stopTimers -> same facts; timers quiesced for teardown.
// A config request can inherit an already armed retry; it cannot schedule a new one while Pending.
// The window owns connection/config/current-symbol facts. Unconfirmed is the non-Active lease
// variant (including no lease). For it, phase None means no held symbol; Reacquiring means held +
// connected + requested(held); HeldIdle means held but disconnected or not requested.
// Startup tracks attempts, not offline defaults: offline config leaves Unattempted unchanged.
// Side-effect order is contractual: keep sink calls interleaved with state changes in
// their existing order. Destroy this owner before any sink dependency begins teardown.
#pragma once

#include "SymbolSubscriptionManager.hpp"
#include <QJsonObject>
#include <QObject>
#include <QTimer>
#include <functional>
#include <optional>
#include <string>
#include <variant>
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
        std::function<void(const QString&)> activated, configuredHistory;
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
    bool subscribed() const { return std::holds_alternative<Active>(m_lease); }
    // A connecting, refused or superseded lease cannot start a local feed.
    bool confirmedMain(const QString& product) const;
    const QString& pendingSymbol() const;
    const QString& failureSymbol() const { return m_outcome.failure.symbol; }
    const QString& failureReason() const { return m_outcome.failure.reason; }
    const QJsonObject& lastSubscriptionRefusal() const { return m_outcome.lastRefusal; }

private:
    friend struct MainWindowSymbolLifecyclePeer;
    friend struct SymbolSwitchControllerPeer;
    struct Unconfirmed { int retryAttempt = 0; };
    struct Active {};
    enum class LeasePhase { None, HeldIdle, Reacquiring, Active };
    struct Idle {};
    struct WaitingToConnect { QString symbol; };
    struct RetryScheduled {};
    struct Pending {
        QString symbol;
        // Config switches retain an earlier retry deadline until it fires or is reset.
        std::optional<RetryScheduled> inheritedRetry;
    };
    enum class Startup { Unattempted, AutomaticAttempted, UserSelected };
    struct Outcome {
        QString refusedSymbol;
        struct Failure { QString symbol, reason; } failure;
        QJsonObject lastRefusal;
        void clearFailure() { failure = {}; }
        void clear() { refusedSymbol.clear(); clearFailure(); }
    };

    LeasePhase leasePhase() const;
    bool waitingToConnect() const;
    bool hasRetryDeadline() const;
    void waitToConnect(const QString& symbol);
    void finishSwitch();
    void resetRetry();
    void activate(const QString& symbol);
    void acknowledgeHeld();
    void refuse(const QString& symbol);
    void onDisconnect(bool wasConnected);
    void onReconnect();
    void requestMainSymbol(const QString& symbol);
    void beginSwitch(const QString& symbol);
    void abandonPendingSymbolSwitch(const QString& code, const QString& message);
    bool scheduleRetry(const QString& message);
    void retryHeldSymbol();
    void applySubscriptionActions(const QVector<SymbolSubscriptionManager::Action>& actions);

    Sink m_sink;
    SymbolSubscriptionManager m_symbolSubscriptions;
    std::variant<Unconfirmed, Active> m_lease{Unconfirmed{}};
    std::variant<Idle, WaitingToConnect, Pending, RetryScheduled> m_switch{Idle{}};
    Startup m_startup = Startup::Unattempted;
    Outcome m_outcome;
    QTimer m_symbolSwitchTimer;
    int m_symbolSwitchTimeoutMs = 4800;
    QTimer m_heldRetryTimer;
};
