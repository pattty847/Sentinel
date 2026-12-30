#include "SymbolSwitchController.hpp"
#include "../config/AgentHostMode.hpp"
#include "SentinelLogging.hpp"
#include <QRegularExpression>
#include <algorithm>
#include <utility>

SymbolSwitchController::SymbolSwitchController(Sink sink, int symbolSwitchTimeoutMs)
    : m_sink(std::move(sink)), m_symbolSwitchTimeoutMs(std::max(1, symbolSwitchTimeoutMs)) {
    m_symbolSwitchTimer.setSingleShot(true);
    m_symbolSwitchTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_symbolSwitchTimer, &QTimer::timeout, this, [this] {
        const QString symbol = pendingSymbol();
        if (!symbol.isEmpty())
            abandonPendingSymbolSwitch("switch_timeout", QStringLiteral("Switch to %1 timed out").arg(symbol));
    });
    m_heldRetryTimer.setSingleShot(true);
    connect(&m_heldRetryTimer, &QTimer::timeout, this, &SymbolSwitchController::retryHeldSymbol);
}

void SymbolSwitchController::stopTimers() {
    m_symbolSwitchTimer.stop();
    m_heldRetryTimer.stop();
}

bool SymbolSwitchController::subscribeSymbol(const QString& symbol) {
    static const QRegularExpression pattern("^[A-Z0-9]{2,20}-[A-Z0-9]{2,20}$");
    static const QRegularExpression equity("^EQ:[A-Z][A-Z0-9]{0,9}(?:[.-][A-Z])?$");
    static const QRegularExpression ticks("^TICK:[A-Z0-9]{2,20}-[A-Z0-9]{2,20}$");
    const bool local = equity.match(symbol).hasMatch() || ticks.match(symbol).hasMatch();
    if (!local && !pattern.match(symbol).hasMatch()) return false;
    if (!AgentHostMode::symbolAllowed(symbol)) { // --agent-host: no upstream subscriptions beyond the allowlist
        sLog_Warning("agent-host: symbol refused: symbol=" << symbol);
        m_outcome.failure = {symbol, QStringLiteral("%1 is excluded by this GUI host session's symbol policy; market availability remains unverified").arg(symbol)};
        syncWatchlistChartState();
        m_sink.showMessage(m_outcome.failure.reason);
        m_sink.inputText(m_sink.currentSymbol());
        return false;
    }
    sLog_App("ui: subscribe symbol=" << symbol << " prev=" << m_sink.currentSymbol()
             << " connected=" << m_sink.connected());
    m_startup = Startup::UserSelected;
    m_outcome.clear();
    if (pendingSymbol() != symbol)
        m_sink.supersede();
    resetRetry();
    if (pendingSymbol() != symbol) m_sink.clearMessage();
    if (local) {
        finishSwitch();
        applySubscriptionActions(m_symbolSubscriptions.release("main"));
        activate(symbol);
    } else if (m_sink.connected()) requestMainSymbol(symbol);
    else waitToConnect(symbol);
    m_sink.inputText(symbol);
    syncWatchlistChartState();
    return true;
}

void SymbolSwitchController::requestMainSymbol(const QString& symbol) {
    const auto actions = m_symbolSubscriptions.request("main", symbol);
    const bool sent = std::any_of(actions.begin(), actions.end(), [&symbol](const auto& action) {
        return action.kind == SymbolSubscriptionManager::Action::Subscribe && action.symbol == symbol;
    });
    applySubscriptionActions(actions);
    if (m_symbolSubscriptions.pending("main") == symbol) {
        // Re-entering an in-flight symbol does not send again or extend its deadline.
        if (sent) beginSwitch(symbol);
    } else {
        finishSwitch();
    }
    syncWatchlistChartState();
}

void SymbolSwitchController::syncWatchlistChartState() {
    const QString held = m_symbolSubscriptions.held("main");
    const QString pending = !pendingSymbol().isEmpty() ? pendingSymbol()
        : leasePhase() == LeasePhase::Reacquiring ? held : QString{};
    const auto& current = m_sink.currentSymbol();
    m_sink.chartSwitchState(current.startsWith("EQ:") ? current : held, pending,
                            m_outcome.failure.symbol, m_outcome.failure.reason);
}

void SymbolSwitchController::beginSwitch(const QString& symbol) {
    const bool inherited = hasRetryDeadline();
    m_switch = Pending{symbol, inherited ? std::optional{RetryScheduled{}} : std::nullopt};
    m_symbolSwitchTimer.start(m_symbolSwitchTimeoutMs);
    m_sink.showMessage(QStringLiteral("Switching to %1...").arg(symbol));
    syncWatchlistChartState();
}

void SymbolSwitchController::abandonPendingSymbolSwitch(const QString& code, const QString& message) {
    const QString symbol = pendingSymbol();
    if (symbol.isEmpty()) return;
    m_outcome.failure = {symbol, message};
    finishSwitch();
    if (m_sink.connected()) applySubscriptionActions(m_symbolSubscriptions.abandon("main"));
    else m_symbolSubscriptions.abandon("main");
    m_sink.inputText(m_sink.currentSymbol());
    m_sink.fail(symbol, code, message);
    if (!scheduleRetry(message)) m_sink.showMessage(message);
    syncWatchlistChartState();
}

bool SymbolSwitchController::scheduleRetry(const QString& message) {
    const QString held = m_symbolSubscriptions.held("main");
    if (!m_sink.connected() || leasePhase() != LeasePhase::HeldIdle || !pendingSymbol().isEmpty()) return false;
    if (hasRetryDeadline()) return true;
    constexpr int delays[] = {5000, 15000, 60000};
    auto& attempt = std::get<Unconfirmed>(m_lease).retryAttempt;
    const int delay = delays[std::min(attempt, 2)];
    ++attempt;
    m_switch = RetryScheduled{};
    m_sink.showMessage(QStringLiteral("%1 Retrying %2 in %3 s...")
        .arg(message, held).arg(delay / 1000));
    m_heldRetryTimer.start(delay);
    return true;
}

void SymbolSwitchController::retryHeldSymbol() {
    if (auto* pending = std::get_if<Pending>(&m_switch)) {
        pending->inheritedRetry.reset();
        return;
    }
    if (!std::holds_alternative<RetryScheduled>(m_switch)) return;
    m_switch = Idle{};
    const QString symbol = m_symbolSubscriptions.held("main");
    if (!m_sink.connected() || symbol.isEmpty()) return;
    m_sink.showMessage(QStringLiteral("Reconnecting %1...").arg(symbol));
    m_outcome.clearFailure();
    applySubscriptionActions(m_symbolSubscriptions.request("main", symbol));
}

void SymbolSwitchController::applySubscriptionActions(const QVector<SymbolSubscriptionManager::Action>& actions) {
    for (const auto& action : actions) {
        switch (action.kind) {
        case SymbolSubscriptionManager::Action::Subscribe:
            m_sink.subscribe(action.symbol);
            break;
        case SymbolSubscriptionManager::Action::Unsubscribe:
            m_sink.unsubscribe(action.symbol);
            break;
        case SymbolSubscriptionManager::Action::Activate:
            if (action.consumer != QLatin1String("main")) break;
            activate(action.symbol);
            break;
        case SymbolSubscriptionManager::Action::Refused:
            if (action.consumer == QLatin1String("main")) refuse(action.symbol);
            break;
        }
    }
    syncWatchlistChartState();
}

bool SymbolSwitchController::confirmedMain(const QString& product) const {
    return m_sink.connected() && subscribed() && pendingSymbol().isEmpty() &&
           m_sink.currentSymbol() == product && m_symbolSubscriptions.held("main") == product &&
           m_symbolSubscriptions.requested(product);
}

void SymbolSwitchController::subscriptionAcknowledged(const QString& symbol) {
    if (!m_sink.connected() || !m_symbolSubscriptions.requested(symbol)) return;
    const auto actions = m_symbolSubscriptions.acknowledged(symbol);
    const bool activatedMain = std::any_of(actions.begin(), actions.end(), [](const auto& action) {
        return action.kind == SymbolSubscriptionManager::Action::Activate
            && action.consumer == QLatin1String("main");
    });
    applySubscriptionActions(actions);
    // An existing lease has no Activate action on reconnect.
    if (!activatedMain && !subscribed()
        && symbol.trimmed().toUpper() == m_sink.currentSymbol().trimmed().toUpper()
        && m_symbolSubscriptions.held("main") == m_sink.currentSymbol()) {
        acknowledgeHeld();
    }
    syncWatchlistChartState();
}

void SymbolSwitchController::subscriptionRefused(const QString& symbol, int cap, const QString& message) {
    const QString normalized = symbol.trimmed().toUpper();
    const bool heldRefused = normalized == m_symbolSubscriptions.held("main")
        && m_symbolSubscriptions.requested(normalized);
    if (heldRefused && subscribed()) m_lease = Unconfirmed{};
    const auto actions = m_symbolSubscriptions.refused(symbol);
    const bool pendingRefused = std::any_of(actions.begin(), actions.end(), [](const auto& action) {
        return action.kind == SymbolSubscriptionManager::Action::Refused
            && action.consumer == QLatin1String("main");
    });
    m_outcome.lastRefusal = {{"symbol", pendingRefused ? actions.front().symbol : normalized},
                                 {"maxConnections", cap}, {"message", message}};
    applySubscriptionActions(actions);
    if (pendingRefused) {
        const QString refusedSymbol = actions.front().symbol;
        m_outcome.failure = {refusedSymbol, message};
        m_sink.fail(refusedSymbol, "connection_cap", message);
        if (!scheduleRetry(message)) m_sink.showMessage(message);
    } else if (heldRefused && pendingSymbol().isEmpty()) {
        m_outcome.failure = {normalized, message};
        scheduleRetry(message);
    }
    syncWatchlistChartState();
}

void SymbolSwitchController::serverConfigUpdated(const std::vector<std::string>& defaultSymbols) {
    if (!defaultSymbols.empty() && m_startup != Startup::UserSelected
        && m_outcome.refusedSymbol.isEmpty()
        && AgentHostMode::symbolAllowed(QString::fromStdString(defaultSymbols.front()).trimmed().toUpper())) {
        const QString defaultSymbol = QString::fromStdString(defaultSymbols.front()).trimmed().toUpper();
        if (defaultSymbol.startsWith("TICK:")) return; // never an upstream subscription
        sLog_App("Default symbol from server config: symbol=" << defaultSymbol
                 << " prev=" << m_sink.currentSymbol());
        m_sink.inputText(defaultSymbol);
        if (m_sink.currentSymbol() != defaultSymbol) {
            if (m_sink.connected()) {
                m_startup = Startup::AutomaticAttempted;
                requestMainSymbol(defaultSymbol);
            }
            else m_sink.setCurrentSymbol(defaultSymbol);
        }
    }
}

void SymbolSwitchController::onDisconnect(bool wasConnected) {
    m_lease = Unconfirmed{};
    resetRetry();
    if (wasConnected && !pendingSymbol().isEmpty())
        abandonPendingSymbolSwitch("disconnected", QStringLiteral("Switch to %1 interrupted by disconnection")
            .arg(pendingSymbol()));
}

void SymbolSwitchController::onReconnect() {
    m_outcome.clearFailure();
    applySubscriptionActions(m_symbolSubscriptions.reconnect());
    if (!waitingToConnect()) m_sink.inputText(m_sink.currentSymbol());
    if (waitingToConnect()) {
        const QString requested = pendingSymbol();
        requestMainSymbol(requested);
    } else if (m_startup == Startup::Unattempted && !m_sink.currentSymbol().isEmpty()
               && !m_sink.currentSymbol().startsWith("TICK:")
               && m_symbolSubscriptions.held("main").isEmpty()) {
        m_startup = Startup::AutomaticAttempted;
        requestMainSymbol(m_sink.currentSymbol());
    }
}

void SymbolSwitchController::onConnectionStatusChanged(bool connected, bool wasConnected) {
    if (!connected) onDisconnect(wasConnected);
    if (connected && !wasConnected) onReconnect();
    syncWatchlistChartState();
}

const QString& SymbolSwitchController::pendingSymbol() const {
    if (const auto* pending = std::get_if<Pending>(&m_switch)) return pending->symbol;
    if (const auto* waiting = std::get_if<WaitingToConnect>(&m_switch)) return waiting->symbol;
    static const QString empty;
    return empty;
}

SymbolSwitchController::LeasePhase SymbolSwitchController::leasePhase() const {
    if (subscribed()) return LeasePhase::Active;
    const QString held = m_symbolSubscriptions.held("main");
    if (held.isEmpty()) return LeasePhase::None;
    return m_sink.connected() && m_symbolSubscriptions.requested(held)
        ? LeasePhase::Reacquiring : LeasePhase::HeldIdle;
}

bool SymbolSwitchController::waitingToConnect() const {
    return std::holds_alternative<WaitingToConnect>(m_switch);
}

void SymbolSwitchController::waitToConnect(const QString& symbol) {
    m_switch = WaitingToConnect{symbol};
    m_symbolSwitchTimer.stop();
    m_sink.showMessage(QStringLiteral("Waiting to connect for %1...").arg(symbol));
}

bool SymbolSwitchController::hasRetryDeadline() const {
    const auto* pending = std::get_if<Pending>(&m_switch);
    return std::holds_alternative<RetryScheduled>(m_switch)
        || (pending && pending->inheritedRetry.has_value());
}

void SymbolSwitchController::finishSwitch() {
    if (hasRetryDeadline()) m_switch = RetryScheduled{};
    else m_switch = Idle{};
    m_symbolSwitchTimer.stop();
}

void SymbolSwitchController::resetRetry() {
    m_heldRetryTimer.stop();
    if (auto* unconfirmed = std::get_if<Unconfirmed>(&m_lease)) unconfirmed->retryAttempt = 0;
    if (std::holds_alternative<RetryScheduled>(m_switch)) m_switch = Idle{};
    if (auto* pending = std::get_if<Pending>(&m_switch)) pending->inheritedRetry.reset();
}

void SymbolSwitchController::activate(const QString& symbol) {
    if (pendingSymbol() == symbol) {
        finishSwitch();
        m_sink.clearMessage();
    }
    resetRetry();
    m_lease = Active{};
    m_outcome.clear();
    m_sink.activated(symbol);
    m_sink.complete(symbol);
}

void SymbolSwitchController::acknowledgeHeld() {
    m_lease = Active{};
    m_outcome.clear();
    resetRetry();
    if (pendingSymbol().isEmpty()) m_sink.clearMessage();
    m_sink.configuredHistory(m_sink.currentSymbol());
}

void SymbolSwitchController::refuse(const QString& symbol) {
    m_outcome.refusedSymbol = symbol;
    finishSwitch();
    m_sink.inputText(m_sink.currentSymbol());
}
