#include "StatusBar.hpp"
#include "../config/TooltipHelp.hpp"
#include "BookAgeText.hpp"
#include "Version.hpp"
#include "../themes/ThemePalette.hpp"
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QShowEvent>
#include <QHideEvent>

StatusBar::StatusBar(QWidget* parent) : QWidget(parent) {
    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(8, 2, 8, 2);
    layout->setSpacing(8);
    m_symbolLabel = new QLabel("No symbol", this);
    m_symbolLabel->setObjectName("marketSymbol");
    m_stateLabel = new QLabel("Initializing", this);
    m_stateLabel->setObjectName("marketState");
    m_ageLabel = new QLabel(bookAgeText(std::nullopt), this);
    m_ageLabel->setObjectName("marketBookAge");
    TooltipHelp::instance().setToolTip(m_ageLabel, {}, "Time since the last accepted book message. A quiet market is not necessarily stale.");
    m_messageLabel = new QLabel(this);
    m_messageLabel->setObjectName("marketMessage");
    m_messageLabel->setTextFormat(Qt::PlainText);
    m_messageLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_versionLabel = new QLabel(QString::fromStdString(Sentinel::getVersionString()), this);
    m_versionLabel->hide();
    setStyleSheet(QStringLiteral("StatusBar QLabel { color:%1; font-size:11px; font-weight:400; }"
                                "QLabel#marketSymbol { color:%2; }")
                      .arg(theme::text3().name(), theme::text().name()));
    const auto separator = [this, layout] {
        auto* line = new QFrame(this);
        line->setObjectName("statusSeparator");
        line->setFixedSize(1, 12);
        line->setStyleSheet(QStringLiteral("background:%1;").arg(theme::divider().name()));
        layout->addWidget(line);
    };
    layout->addWidget(m_symbolLabel);
    separator();
    layout->addWidget(m_stateLabel);
    separator();
    layout->addWidget(m_ageLabel);
    layout->addWidget(m_messageLabel, 1);
    layout->addWidget(m_versionLabel);
    m_ageTimer.setInterval(1000);
    connect(&m_ageTimer, &QTimer::timeout, this, &StatusBar::refresh);
}
void StatusBar::setMessage(const QString& message) {
    m_message = message;
    refreshMessage();
}
void StatusBar::refreshMessage() {
    const auto s = m_health ? m_health->snapshot() : MarketHealth::Snapshot{};
    const auto message = s.transport == MarketHealth::Transport::Disconnected && !s.reason.isEmpty()
        ? s.reason : m_message;
    m_messageLabel->setText(message);
    m_messageLabel->setToolTip(message);
}
void StatusBar::setOffline(const QString& symbol, const QString& state) {
    m_offline = true;
    setMarketHealth(nullptr);
    m_symbolLabel->setText(symbol);
    m_stateLabel->setText(state);
    m_ageLabel->hide();
}
void StatusBar::setMarketHealth(MarketHealth* health) {
    if (m_health) disconnect(m_health, nullptr, this, nullptr);
    m_health = health;
    if (health) {
        connect(health, &MarketHealth::changed, this, [this] { if (isVisible()) refresh(); });
        connect(health, &QObject::destroyed, this, [this] { m_ageTimer.stop(); if (isVisible()) refresh(); });
    }
    if (isVisible() && health) m_ageTimer.start();
    else m_ageTimer.stop();
    if (isVisible()) refresh();
}
void StatusBar::refresh() {
    if (m_offline || !isVisible() || window()->isMinimized()) return;
    if (!m_health) {
        m_symbolLabel->setText("No symbol");
        m_stateLabel->setText("Unavailable");
        m_stateLabel->setStyleSheet("color: #b0b0b0;");
        m_ageLabel->setText(bookAgeText(std::nullopt));
        refreshMessage();
        return;
    }
    m_health->refreshChartState();
    const auto s = m_health->snapshot();
    m_symbolLabel->setText(s.symbol.isEmpty() ? "No symbol" : s.symbol);
    m_stateLabel->setText(s.text());
    m_stateLabel->setToolTip(s.reason);
    const bool degraded = s.state == MarketHealth::State::Stale || s.state == MarketHealth::State::HistoryPartial || s.state == MarketHealth::State::Unavailable;
    const bool disconnected = s.state == MarketHealth::State::Disconnected || s.state == MarketHealth::State::Reconnecting;
    m_stateLabel->setStyleSheet(QString("color: %1;").arg(
        s.state == MarketHealth::State::Live ? theme::positive().name()
        : disconnected ? "#e57373" : degraded ? "#ffcc80" : "#b0b0b0"));
    m_ageLabel->setText(bookAgeText(s.bookAgeMs));
    refreshMessage();
}
void StatusBar::showEvent(QShowEvent* event) { QWidget::showEvent(event); refresh(); if (m_health) m_ageTimer.start(); }
void StatusBar::hideEvent(QHideEvent* event) { m_ageTimer.stop(); QWidget::hideEvent(event); }
void StatusBar::setConnectionStatus(bool connected) { if (!m_health) m_stateLabel->setText(connected ? "Waiting for subscription" : "Disconnected"); }
void StatusBar::setConnectionConnecting() { if (!m_health) m_stateLabel->setText("Initializing"); }
void StatusBar::showVersion() { m_versionLabel->setVisible(!m_versionLabel->isVisible()); }
