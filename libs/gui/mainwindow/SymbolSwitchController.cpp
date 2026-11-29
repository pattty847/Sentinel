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
        const QString symbol = m_pendingSymbolSwitch;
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
    if (!pattern.match(symbol).hasMatch()) return false;
    if (!AgentHostMode::symbolAllowed(symbol)) { // --agent-host: no upstream subscriptions beyond the allowlist
        sLog_Warning("agent-host: symbol refused: symbol=" << symbol);
        m_chartSwitchFailureSymbol = symbol;
        m_chartSwitchFailureReason = QStringLiteral("%1 is excluded by this GUI host session's symbol policy; market availability remains unverified").arg(symbol);
        syncWatchlistChartState();
        m_sink.showMessage(m_chartSwitchFailureReason);
        m_sink.inputText(m_sink.currentSymbol());
        return false;
    }
    sLog_App("ui: subscribe symbol=" << symbol << " prev=" << m_sink.currentSymbol()
             << " connected=" << m_sink.connected());
    m_symbolSelectionRequested = true;
    m_initialSubscriptionAttempted = true;
    m_refusedSymbol.clear();
    m_chartSwitchFailureSymbol.clear();
    m_chartSwitchFailureReason.clear();
    if (m_pendingSymbolSwitch != symbol)
        m_sink.supersede();
    m_heldRetryTimer.stop();
    m_heldRetryAttempt = 0;
    if (m_pendingSymbolSwitch != symbol) m_sink.clearMessage();
    if (m_sink.connected()) requestMainSymbol(symbol);
    else {
        m_offlineRequestedSymbol = symbol;
        m_pendingSymbolSwitch = symbol;
        m_symbolSwitchTimer.stop();
        m_sink.showMessage(QStringLiteral("Waiting to connect for %1...").arg(symbol));
    }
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
        if (sent) startPendingSymbolSwitch(symbol);
    } else {
        m_pendingSymbolSwitch.clear();
        m_symbolSwitchTimer.stop();
    }
    syncWatchlistChartState();
}

void SymbolSwitchController::syncWatchlistChartState() {
    const QString held = m_symbolSubscriptions.held("main");
    const QString pending = !m_pendingSymbolSwitch.isEmpty() ? m_pendingSymbolSwitch
        : m_sink.connected() && !m_userSubscribed && m_symbolSubscriptions.requested(held) ? held : QString{};
    m_sink.chartSwitchState(held, pending,
                            m_chartSwitchFailureSymbol, m_chartSwitchFailureReason);
}

void SymbolSwitchController::startPendingSymbolSwitch(const QString& symbol) {
    m_pendingSymbolSwitch = symbol;
    m_symbolSwitchTimer.start(m_symbolSwitchTimeoutMs);
    m_sink.showMessage(QStringLiteral("Switching to %1...").arg(symbol));
    syncWatchlistChartState();
}

void SymbolSwitchController::abandonPendingSymbolSwitch(const QString& code, const QString& message) {
    const QString symbol = m_pendingSymbolSwitch;
    if (symbol.isEmpty()) return;
    m_chartSwitchFailureSymbol = symbol;
    m_chartSwitchFailureReason = message;
    m_pendingSymbolSwitch.clear();
    m_symbolSwitchTimer.stop();
    if (m_sink.connected()) applySubscriptionActions(m_symbolSubscriptions.abandon("main"));
    else m_symbolSubscriptions.abandon("main");
    if (m_offlineRequestedSymbol == symbol) m_offlineRequestedSymbol.clear();
    m_sink.inputText(m_sink.currentSymbol());
    m_sink.fail(symbol, code, message);
    if (!armHeldRetry(message)) m_sink.showMessage(message);
    syncWatchlistChartState();
}

bool SymbolSwitchController::armHeldRetry(const QString& message) {
    const QString held = m_symbolSubscriptions.held("main");
    if (!m_sink.connected() || m_userSubscribed || held.isEmpty() || !m_pendingSymbolSwitch.isEmpty()
        || m_symbolSubscriptions.requested(held)) return false;
    if (m_heldRetryTimer.isActive()) return true;
    constexpr int delays[] = {5000, 15000, 60000};
    const int delay = delays[std::min(m_heldRetryAttempt, 2)];
    ++m_heldRetryAttempt;
    m_sink.showMessage(QStringLiteral("%1 Retrying %2 in %3 s...")
        .arg(message, held).arg(delay / 1000));
    m_heldRetryTimer.start(delay);
    return true;
}

void SymbolSwitchController::retryHeldSymbol() {
    const QString symbol = m_symbolSubscriptions.held("main");
    if (!m_sink.connected() || symbol.isEmpty() || !m_pendingSymbolSwitch.isEmpty()) return;
    m_sink.showMessage(QStringLiteral("Reconnecting %1...").arg(symbol));
    m_chartSwitchFailureSymbol.clear();
    m_chartSwitchFailureReason.clear();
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
            if (m_pendingSymbolSwitch == action.symbol) {
                m_pendingSymbolSwitch.clear();
                m_symbolSwitchTimer.stop();
                m_sink.clearMessage();
            }
            m_heldRetryTimer.stop();
            m_heldRetryAttempt = 0;
            m_userSubscribed = true;
            m_refusedSymbol.clear();
            m_chartSwitchFailureSymbol.clear();
            m_chartSwitchFailureReason.clear();
            m_sink.activated(action.symbol);
            m_sink.complete(action.symbol);
            break;
        case SymbolSubscriptionManager::Action::Refused:
            if (action.consumer == QLatin1String("main")) {
                m_refusedSymbol = action.symbol;
                m_pendingSymbolSwitch.clear();
                m_symbolSwitchTimer.stop();
                m_sink.inputText(m_sink.currentSymbol());
            }
            break;
        }
    }
    syncWatchlistChartState();
}

void SymbolSwitchController::subscriptionAcknowledged(const QString& symbol) {
    const auto actions = m_symbolSubscriptions.acknowledged(symbol);
    const bool activatedMain = std::any_of(actions.begin(), actions.end(), [](const auto& action) {
        return action.kind == SymbolSubscriptionManager::Action::Activate
            && action.consumer == QLatin1String("main");
    });
    applySubscriptionActions(actions);
    // An existing lease has no Activate action on reconnect.
    if (!activatedMain && !m_userSubscribed
        && symbol.trimmed().toUpper() == m_sink.currentSymbol().trimmed().toUpper()
        && m_symbolSubscriptions.held("main") == m_sink.currentSymbol()) {
        m_userSubscribed = true;
        m_refusedSymbol.clear();
        m_chartSwitchFailureSymbol.clear();
        m_chartSwitchFailureReason.clear();
        m_heldRetryTimer.stop();
        m_heldRetryAttempt = 0;
        if (m_pendingSymbolSwitch.isEmpty() && m_refusedSymbol.isEmpty())
            m_sink.clearMessage();
        m_sink.configuredHistory(m_sink.currentSymbol());
        m_sink.tpoHistory(m_sink.currentSymbol());
    }
    syncWatchlistChartState();
}

void SymbolSwitchController::subscriptionRefused(const QString& symbol, int cap, const QString& message) {
    const QString normalized = symbol.trimmed().toUpper();
    const bool heldReconnect = normalized == m_symbolSubscriptions.held("main")
        && !m_userSubscribed && m_symbolSubscriptions.requested(normalized);
    const auto actions = m_symbolSubscriptions.refused(symbol);
    const bool pendingRefused = std::any_of(actions.begin(), actions.end(), [](const auto& action) {
        return action.kind == SymbolSubscriptionManager::Action::Refused
            && action.consumer == QLatin1String("main");
    });
    m_lastSubscriptionRefusal = {{"symbol", pendingRefused ? actions.front().symbol : normalized},
                                 {"maxConnections", cap}, {"message", message}};
    applySubscriptionActions(actions);
    if (pendingRefused) {
        const QString refusedSymbol = actions.front().symbol;
        m_chartSwitchFailureSymbol = refusedSymbol;
        m_chartSwitchFailureReason = message;
        m_sink.fail(refusedSymbol, "connection_cap", message);
        if (!armHeldRetry(message)) m_sink.showMessage(message);
    } else if (heldReconnect && m_pendingSymbolSwitch.isEmpty()) {
        m_chartSwitchFailureSymbol = normalized;
        m_chartSwitchFailureReason = message;
        armHeldRetry(message);
    }
    syncWatchlistChartState();
}

void SymbolSwitchController::serverConfigUpdated(const std::vector<std::string>& defaultSymbols) {
    if (!defaultSymbols.empty() && !m_symbolSelectionRequested
        && m_refusedSymbol.isEmpty()
        && AgentHostMode::symbolAllowed(QString::fromStdString(defaultSymbols.front()).trimmed().toUpper())) {
        const QString defaultSymbol = QString::fromStdString(defaultSymbols.front()).trimmed().toUpper();
        sLog_App("Default symbol from server config: symbol=" << defaultSymbol
                 << " prev=" << m_sink.currentSymbol());
        m_sink.inputText(defaultSymbol);
        if (m_sink.currentSymbol() != defaultSymbol) {
            if (m_sink.connected()) {
                m_initialSubscriptionAttempted = true;
                requestMainSymbol(defaultSymbol);
            }
            else m_sink.setCurrentSymbol(defaultSymbol);
        }
    }
}

void SymbolSwitchController::onConnectionStatusChanged(bool connected, bool wasConnected) {
    if (!connected) {
        m_userSubscribed = false;
        m_heldRetryTimer.stop();
        m_heldRetryAttempt = 0;
        if (wasConnected && !m_pendingSymbolSwitch.isEmpty())
            abandonPendingSymbolSwitch("disconnected", QStringLiteral("Switch to %1 interrupted by disconnection")
                .arg(m_pendingSymbolSwitch));
    }

    m_sink.connectionControls(connected);
    if (connected && !wasConnected) {
        m_chartSwitchFailureSymbol.clear();
        m_chartSwitchFailureReason.clear();
        applySubscriptionActions(m_symbolSubscriptions.reconnect());
        if (m_offlineRequestedSymbol.isEmpty())
            m_sink.inputText(m_sink.currentSymbol());
        if (!m_offlineRequestedSymbol.isEmpty()) {
            const QString requested = m_offlineRequestedSymbol;
            m_offlineRequestedSymbol.clear();
            requestMainSymbol(requested);
        } else if (!m_initialSubscriptionAttempted && !m_sink.currentSymbol().isEmpty()
                   && m_symbolSubscriptions.held("main").isEmpty()) {
            m_initialSubscriptionAttempted = true;
            requestMainSymbol(m_sink.currentSymbol());
        }
    }
    syncWatchlistChartState();
}
