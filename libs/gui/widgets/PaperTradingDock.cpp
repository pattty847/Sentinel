#include "../datasources/RemoteGridDataSource.hpp"
#include "PaperTradingDock.hpp"
#include "themes/ThemePalette.hpp"
#include "../models/PriceUnits.hpp"
#include "../render/PnlCurveItem.hpp"
#include "../datasources/IGridDataSource.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDateEdit>
#include <QComboBox>
#include "../../core/trading/MarketEventSource.hpp"
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QProcess>
#include <QTabWidget>
#include <QTabBar>
#include <QTableWidget>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QDoubleSpinBox>
#include <QToolButton>
#include <QButtonGroup>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QLocale>
#include <QTimer>
#include <QFrame>
#include <QSplitter>
#include <QStackedLayout>
#include <QUuid>
#include <cmath>
#include <algorithm>

namespace paper {
// Pure path policy; the caller checks existence and executability.
QStringList backtestBinaryCandidates(const QString& appDir, bool windows) {
    const QString binary = windows ? QStringLiteral("sentinel-backtest.exe")
                                   : QStringLiteral("sentinel-backtest");
    const QString leaf = QFileInfo(appDir).fileName();
    const bool configured = leaf == QStringLiteral("Release") || leaf == QStringLiteral("Debug") ||
                            leaf == QStringLiteral("RelWithDebInfo") || leaf == QStringLiteral("MinSizeRel");
    const QString sibling = configured
        ? QStringLiteral("../../sentinel-backtest/") + leaf + QLatin1Char('/') + binary
        : QStringLiteral("../sentinel-backtest/") + binary;
    QStringList paths;
    for (const auto& rel : {sibling, QStringLiteral("../../sentinel-backtest/") + binary,
                            QStringLiteral("../../../apps/sentinel-backtest/") + binary,
                            binary, QStringLiteral("../../apps/sentinel-backtest/") + binary})
        paths << QDir::cleanPath(appDir + QLatin1Char('/') + rel);
    return paths;
}
}

namespace {
// The shared palette has no text2 or compact sell-text role yet.
const QColor kText2("#B6C2CF");
const QColor kSmallSellText("#FF8C82");

QString formatFixedTrimmed(double value, QLocale displayLocale, int decimals, int minimumDecimals = 0) {
    displayLocale.setNumberOptions(displayLocale.numberOptions() & ~QLocale::OmitGroupSeparator);
    QString out = displayLocale.toString(value, 'f', decimals);
    const QString decimal = displayLocale.decimalPoint();
    while (out.contains(decimal) && out.endsWith('0') && out.size() - out.indexOf(decimal) - 1 > minimumDecimals)
        out.chop(1);
    if (out.endsWith(decimal)) out.chop(1);
    return out;
}

class TicketSpinBox final : public QDoubleSpinBox {
public:
    explicit TicketSpinBox(QWidget* parent) : QDoubleSpinBox(parent) {}
    void setMinimumDisplayDecimals(int count) { m_minimumDisplayDecimals = count; update(); }
protected:
    QString textFromValue(double value) const override {
        return formatFixedTrimmed(value, locale(), decimals(), m_minimumDisplayDecimals);
    }
private:
    int m_minimumDisplayDecimals = 0;
};

QString formatDollars(double value) {
    return QString("$%1").arg(value, 0, 'f', 2);
}

QString pnlStyle(double value, bool emphasize = false) {
    return QString("color: %1;%2")
        .arg(value >= 0.0 ? "#4caf50" : "#f44336")
        .arg(emphasize ? "font-weight: bold;" : "");
}

int priceDecimals(double price) {
    if (!std::isfinite(price) || price <= 0.0) return 2;
    // Keep small crypto prices visible even when no product increment is published.
    return std::clamp(2 - static_cast<int>(std::floor(std::log10(price))), 2, 8);
}

// A price of `symbol`: "$0.0000050" plain, "5.04 x1M" in a scaled display unit.
QString shownPrice(const QString& symbol, double price) {
    const auto unit = PriceUnits::instance().unitFor(symbol);
    QLocale displayLocale = QLocale::c();
    displayLocale.setNumberOptions(displayLocale.numberOptions() & ~QLocale::OmitGroupSeparator);
    if (!unit.scaled()) return QStringLiteral("$") + displayLocale.toString(price, 'f', priceDecimals(price));
    const double shown = unit.toDisplay(price);
    return displayLocale.toString(shown, 'f', priceDecimals(shown)) + QStringLiteral(" ") + QLatin1String(unit.tag());
}

double roundedDisplayedPrice(double price, int decimals) {
    const long double scale = std::pow(10.0L, decimals);
    return static_cast<double>(std::round(static_cast<long double>(price) * scale) / scale);
}
}

PaperTradingDock::PaperTradingDock(QWidget* parent)
    : QDockWidget(QStringLiteral("Paper Trading"), parent) {
    setObjectName(QStringLiteral("PaperTradingDock"));
    buildUi();
    m_healthTimer = new QTimer(this);
    m_healthTimer->setInterval(1000);
    connect(m_healthTimer, &QTimer::timeout, this, &PaperTradingDock::refreshMarketHealth);
    connect(&PriceUnits::instance(), &PriceUnits::unitChanged, this, [this](const QString& symbol) {
        if (symbol == m_symbol) reformatPrices();
    });
    connect(this, &QDockWidget::visibilityChanged, this, [this](bool exposed) {
        if (exposed) { refreshMarketHealth(); if (m_marketHealth) m_healthTimer->start(); }
        else m_healthTimer->stop();
    });
    setAlgoState(QStringLiteral("UNAVAILABLE"), QStringLiteral("No data source"), false, false);
    refreshEmptyStates();
}

void PaperTradingDock::setDataSource(IGridDataSource* source) {
    if (m_dataSource != source) m_account.invalidate();
    if (m_dataSource) disconnect(m_dataSource, nullptr, this, nullptr);
    if (m_marketHealth) disconnect(m_marketHealth, nullptr, this, nullptr);
    m_marketHealth = nullptr;
    if (auto* remote = qobject_cast<RemoteGridDataSource*>(source)) m_marketHealth = remote->marketHealth();
    if (m_marketHealth) connect(m_marketHealth, &MarketHealth::changed, this, [this] {
        if (m_healthTimer->isActive()) refreshMarketHealth();
    });
    if (isVisible() && m_marketHealth) m_healthTimer->start();
    else m_healthTimer->stop();
    m_dataSource = source;
    m_streamAvailable = source && source->isConnectionActive();
    if (m_waitingLabel) {
        m_waitingLabel->setText(!source ? QStringLiteral("No data source")
            : !m_streamAvailable ? QStringLiteral("Trading stream disconnected")
            : m_symbol.isEmpty() ? QStringLiteral("Select a symbol") : QStringLiteral("Awaiting update"));
        m_waitingLabel->show();
    }
    m_algoActivityEligible = false;
    if (source) {
        connect(source, &IGridDataSource::connectionStatusChanged, this,
                [this](bool connected) {
                    ++m_connectionGeneration;
                    cancelStopOperation();
                    m_streamAvailable = connected;
                    m_algoActivityEligible = false;
                    if (m_algoCommandTimer) m_algoCommandTimer->stop();
                    m_pendingAlgoAction.clear();
                    m_pendingAlgoCommandId.clear();
                    m_algoRunningConfirmed = false;
                    m_account.invalidate();
                    refreshManualReadiness();
                    refreshEmptyStates();
                    if (m_waitingLabel) {
                        m_waitingLabel->setText(!connected ? QStringLiteral("Trading stream disconnected")
                            : m_symbol.isEmpty() ? QStringLiteral("Select a symbol") : QStringLiteral("Awaiting update"));
                        m_waitingLabel->show();
                    }
                    m_lastPrice = m_shownLast = m_shownAvg = 0.0;
                    if (m_lastPriceLabel) {
                        m_lastPriceLabel->setText(QStringLiteral("—"));
                        m_lastPriceLabel->setStyleSheet(QStringLiteral("color: %1; font-size: 16px; font-weight: 500;")
                            .arg(theme::text3().name()));
                    }
                    for (auto* value : {m_posLabel, m_avgPriceLabel, m_uPnlLabel, m_rPnlLabel, m_totalPnlLabel}) {
                        if (!value) continue;
                        value->setText(QStringLiteral("—"));
                        value->setStyleSheet(QStringLiteral("color: %1;%2").arg(theme::text3().name(),
                            value == m_totalPnlLabel ? QStringLiteral(" font-size: 16px; font-weight: 500;") : QString()));
                    }
                    setAlgoState(connected ? QStringLiteral("UNCONFIRMED")
                                           : QStringLiteral("UNAVAILABLE"),
                                 connected ? QStringLiteral("Awaiting the server's trading snapshot")
                                           : QStringLiteral("Trading stream disconnected"),
                                 connected && !m_symbol.isEmpty(), false);
                }, Qt::QueuedConnection);
        // Queued like the connection status, so a reconnect's snapshot lands after its reset.
        connect(source, &IGridDataSource::tradingSnapshotReceived, this,
                &PaperTradingDock::onTradingSnapshot, Qt::QueuedConnection);
    }
    setAlgoState(m_streamAvailable ? QStringLiteral("UNCONFIRMED") : QStringLiteral("UNAVAILABLE"),
                 !source ? QStringLiteral("No data source")
                         : m_streamAvailable ? QStringLiteral("Awaiting the server's trading snapshot")
                                             : QStringLiteral("Trading stream disconnected"),
                 m_streamAvailable && !m_symbol.isEmpty(), false);
    refreshManualReadiness();
    refreshEmptyStates();
    refreshMarketHealth();
}

void PaperTradingDock::setSymbol(const QString& symbol) {
    if (m_symbol == symbol) {
        return;
    }
    m_symbol = symbol;
    resetForSymbolChange();
    if (m_healthTimer->isActive()) refreshMarketHealth();
}

void PaperTradingDock::buildUi() {
    auto* root = new QWidget(this);
    auto* rootLayout = new QVBoxLayout(root);
    rootLayout->setContentsMargins(4, 4, 4, 4);
    rootLayout->setSpacing(4);

    m_marketHealthLabel = new QLabel("Initializing", root);
    m_marketHealthLabel->setObjectName("paperMarketHealth");
    m_marketHealthLabel->setWordWrap(true);
    m_marketHealthLabel->setStyleSheet("color: #b0b0b0;");
    rootLayout->addWidget(m_marketHealthLabel);

    // Tab bar
    auto* tabs = new QTabWidget(root);
    tabs->setObjectName(QStringLiteral("paperTabs"));
    tabs->setTabPosition(QTabWidget::North);
    tabs->tabBar()->setExpanding(false);
    tabs->setStyleSheet("QTabWidget::pane { border: 0; } QTabWidget::tab-bar { left: 0px; }");

    auto* manualTab = new QWidget(tabs);
    buildManualTab(manualTab);
    tabs->addTab(manualTab, QStringLiteral("Manual"));

    auto* algoTab = new QWidget(tabs);
    buildAlgoTab(algoTab);
    tabs->addTab(algoTab, QStringLiteral("Algorithms"));

    auto* backtestTab = new QWidget(tabs);
    buildBacktestTab(backtestTab);
    tabs->addTab(backtestTab, QStringLiteral("Backtest"));

    rootLayout->addWidget(tabs, 2);

    // PnL curve at the bottom (always visible)
    auto* pnlGroup = new QGroupBox(QStringLiteral("PnL Curve"), root);
    buildPnlPanel(pnlGroup);
    rootLayout->addWidget(pnlGroup, 1);

    setWidget(root);
    setMinimumWidth(280);
}

void PaperTradingDock::buildManualTab(QWidget* parent) {
    auto* layout = new QVBoxLayout(parent);
    layout->setContentsMargins(4, 4, 4, 4);

    // Position info grid
    auto* symbolRow = new QHBoxLayout;
    symbolRow->setContentsMargins(0, 0, 0, 0);
    auto* paperTag = new QLabel(QStringLiteral("PAPER"), parent);
    paperTag->setObjectName(QStringLiteral("paperTag"));
    paperTag->setStyleSheet(QStringLiteral("QLabel { color: %1; border: 1px solid %2; border-radius: 2px; padding: 1px 4px; font-size: 10px; }")
        .arg(theme::text3().name(), theme::line().name()));
    m_symbolLabel = new QLabel(QStringLiteral("No symbol"), parent);
    m_symbolLabel->setObjectName(QStringLiteral("paperSymbol"));
    m_symbolLabel->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(kText2.name()));
    symbolRow->addWidget(paperTag);
    symbolRow->addWidget(m_symbolLabel);
    symbolRow->addStretch();
    layout->addLayout(symbolRow);
    auto* posFrame = new QFrame(parent);
    posFrame->setObjectName(QStringLiteral("paperPositionFrame"));
    posFrame->setFrameStyle(QFrame::NoFrame);
    auto* posGrid = new QGridLayout(posFrame);
    posGrid->setSpacing(4);

    auto addRow = [&](int row, const QString& label, QLabel*& valueLabel) {
        auto* name = new QLabel(label, posFrame);
        name->setStyleSheet(QStringLiteral("color: %1;").arg(theme::text3().name()));
        posGrid->addWidget(name, row, 0);
        valueLabel = new QLabel(QStringLiteral("—"), posFrame);
        valueLabel->setStyleSheet(QStringLiteral("color: %1;").arg(theme::text3().name()));
        posGrid->addWidget(valueLabel, row, 1);
    };

    addRow(0, QStringLiteral("Last:"), m_lastPriceLabel);
    addRow(1, QStringLiteral("Position:"), m_posLabel);
    addRow(2, QStringLiteral("Avg Price:"), m_avgPriceLabel);
    m_lastPriceLabel->setObjectName(QStringLiteral("paperLastPrice"));
    m_avgPriceLabel->setObjectName(QStringLiteral("paperAvgPrice"));
    addRow(3, QStringLiteral("uPnL:"), m_uPnlLabel);
    addRow(4, QStringLiteral("rPnL:"), m_rPnlLabel);
    addRow(5, QStringLiteral("Total PnL:"), m_totalPnlLabel);
    m_lastPriceLabel->setStyleSheet(QStringLiteral("color: %1; font-size: 16px; font-weight: 500;").arg(theme::text().name()));
    m_totalPnlLabel->setStyleSheet(QStringLiteral("color: %1; font-size: 16px; font-weight: 500;").arg(theme::text().name()));

    layout->addWidget(posFrame);
    m_waitingLabel = new QLabel(QStringLiteral("Awaiting update"), parent);
    m_waitingLabel->setObjectName(QStringLiteral("paperWaiting"));
    m_waitingLabel->setStyleSheet(QStringLiteral("color: %1;").arg(theme::text3().name()));
    layout->addWidget(m_waitingLabel);

    auto* ticketFrame = new QFrame(parent);
    ticketFrame->setFrameStyle(QFrame::NoFrame);
    auto* ticketGrid = new QGridLayout(ticketFrame);
    ticketGrid->setSpacing(4);

    ticketGrid->addWidget(new QLabel(QStringLiteral("Base qty"), ticketFrame), 0, 0);
    m_manualQtySpin = new TicketSpinBox(ticketFrame);
    m_manualQtySpin->setObjectName(QStringLiteral("paperBaseQty"));
    m_manualQtySpin->setDecimals(8);
    m_manualQtySpin->setRange(0.00000001, 1000000000.0);
    m_manualQtySpin->setSingleStep(0.0001);
    static_cast<TicketSpinBox*>(m_manualQtySpin)->setMinimumDisplayDecimals(4);
    m_manualQtySpin->setSuffix(QStringLiteral(" ") + QStringLiteral("base"));
    m_manualQtySpin->setValue(0.01);
    ticketGrid->addWidget(m_manualQtySpin, 0, 1);

    ticketGrid->addWidget(new QLabel(QStringLiteral("Limit / quote"), ticketFrame), 0, 2);
    m_limitPriceSpin = new TicketSpinBox(ticketFrame);
    m_limitPriceSpin->setObjectName(QStringLiteral("paperLimitPrice"));
    m_limitPriceSpin->setRange(0.0, 100000000.0);
    m_limitPriceSpin->setDecimals(8);
    static_cast<TicketSpinBox*>(m_limitPriceSpin)->setMinimumDisplayDecimals(2);
    m_limitPriceSpin->setSuffix(QStringLiteral(" quote"));
    m_limitPriceSpin->setValue(0.0);
    ticketGrid->addWidget(m_limitPriceSpin, 0, 3);
    m_useLastBtn = new QPushButton(QStringLiteral("Use Last"), ticketFrame);
    m_useLastBtn->setObjectName(QStringLiteral("paperUseLast"));
    ticketGrid->addWidget(m_useLastBtn, 1, 2, 1, 2);
    m_notionalLabel = new QLabel(QStringLiteral("Est. quote notional: —"), ticketFrame);
    ticketGrid->addWidget(m_notionalLabel, 1, 0, 1, 2);
    connect(m_limitPriceSpin, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this] {
        m_limitUserOwned = true;
        updateNotional();
    });
    connect(m_limitPriceSpin->findChild<QLineEdit*>(), &QLineEdit::textChanged, this,
            &PaperTradingDock::updateNotional);
    connect(m_limitPriceSpin, &QDoubleSpinBox::editingFinished, this,
            &PaperTradingDock::updateNotional);
    connect(m_manualQtySpin, qOverload<double>(&QDoubleSpinBox::valueChanged), this,
            &PaperTradingDock::updateNotional);
    connect(m_useLastBtn, &QPushButton::clicked, this, [this] {
        if (m_lastPrice > 0.0) {
            // setValue(same displayed value) leaves a manually cleared editor blank.
            if (m_limitPriceSpin->value() == roundedDisplayedPrice(m_lastPrice, m_limitPriceSpin->decimals()))
                m_limitPriceSpin->setValue(0.0);
            m_limitPriceSpin->setValue(m_lastPrice);
            m_limitUserOwned = true;
            updateNotional();
        }
    });

    m_buyMarketBtn = new QPushButton(QStringLiteral("Buy Mkt"), ticketFrame);
    m_sellMarketBtn = new QPushButton(QStringLiteral("Sell Mkt"), ticketFrame);
    m_buyLimitBtn = new QPushButton(QStringLiteral("Buy Limit"), ticketFrame);
    m_sellLimitBtn = new QPushButton(QStringLiteral("Sell Limit"), ticketFrame);
    m_buyMarketBtn->setObjectName(QStringLiteral("paperBuyMarket"));
    m_sellMarketBtn->setObjectName(QStringLiteral("paperSellMarket"));
    m_buyLimitBtn->setObjectName(QStringLiteral("paperBuyLimit"));
    m_sellLimitBtn->setObjectName(QStringLiteral("paperSellLimit"));
    m_flattenBtn = new QPushButton(QStringLiteral("Flatten"), ticketFrame);
    m_cancelAllBtn = new QPushButton(QStringLiteral("Cancel All"), ticketFrame);
    m_flattenBtn->setObjectName(QStringLiteral("paperFlatten"));
    m_cancelAllBtn->setObjectName(QStringLiteral("paperCancelAll"));

    const auto orderStyle = [](const QColor& side, const QColor& ink, bool market) {
        const QString color = side.name();
        const auto fillAt = [&side](int alpha) {
            return QStringLiteral("rgba(%1, %2, %3, %4)")
                .arg(side.red()).arg(side.green()).arg(side.blue()).arg(alpha);
        };
        const QString fill = market
            ? fillAt(64)
            : QStringLiteral("transparent");
        return QStringLiteral(
            "QPushButton { background-color: %1; color: %2; border: 1px solid %3; "
            "border-radius: 3px; padding: 3px 8px; }"
            "QPushButton:hover { background-color: %4; border-color: %6; }"
            "QPushButton:pressed { background-color: %5; color: %7; }"
            "QPushButton:disabled { background-color: transparent; color: %8; border-color: %9; }")
            .arg(fill, ink.name(), color, fillAt(market ? 64 : 24),
                 fillAt(market ? 96 : 48), side.lighter(130).name(),
                 theme::text().name(), theme::textOff().name(), theme::line().name());
    };
    m_buyMarketBtn->setStyleSheet(orderStyle(theme::positive(), theme::positive(), true));
    m_buyLimitBtn->setStyleSheet(orderStyle(theme::positive(), theme::positive(), false));
    m_sellMarketBtn->setStyleSheet(orderStyle(theme::negative(), kSmallSellText, true));
    m_sellLimitBtn->setStyleSheet(orderStyle(theme::negative(), theme::negative(), false));

    auto* orderGrid = new QGridLayout;
    orderGrid->setContentsMargins(0, 0, 0, 0);
    orderGrid->setSpacing(4);
    orderGrid->setColumnStretch(0, 1);
    orderGrid->setColumnStretch(1, 1);
    for (auto* button : {m_buyMarketBtn, m_sellMarketBtn, m_buyLimitBtn, m_sellLimitBtn})
        button->setFixedHeight(28);
    orderGrid->addWidget(m_buyMarketBtn, 0, 0);
    orderGrid->addWidget(m_sellMarketBtn, 0, 1);
    orderGrid->addWidget(m_buyLimitBtn, 1, 0);
    orderGrid->addWidget(m_sellLimitBtn, 1, 1);
    ticketGrid->addLayout(orderGrid, 2, 0, 1, 4);
    auto* actionDivider = new QFrame(ticketFrame);
    actionDivider->setObjectName(QStringLiteral("paperActionDivider"));
    actionDivider->setFrameShape(QFrame::HLine);
    actionDivider->setStyleSheet(QStringLiteral("color: %1;").arg(theme::divider().name()));
    ticketGrid->addWidget(actionDivider, 3, 0, 1, 4);
    ticketGrid->setRowMinimumHeight(3, 12);
    const QString actionStyle = QStringLiteral("QPushButton { background: transparent; color: %1; border: 1px solid %2; padding: 3px 8px; } QPushButton:disabled { color: %3; }")
        .arg(kText2.name(), theme::line().name(), theme::textOff().name());
    m_flattenBtn->setStyleSheet(actionStyle);
    m_cancelAllBtn->setStyleSheet(actionStyle);
    ticketGrid->addWidget(m_flattenBtn, 4, 2);
    ticketGrid->addWidget(m_cancelAllBtn, 4, 3);

    layout->addWidget(ticketFrame);

    connect(m_buyMarketBtn, &QPushButton::clicked, this, &PaperTradingDock::onBuyMarketClicked);
    connect(m_sellMarketBtn, &QPushButton::clicked, this, &PaperTradingDock::onSellMarketClicked);
    connect(m_buyLimitBtn, &QPushButton::clicked, this, &PaperTradingDock::onBuyLimitClicked);
    connect(m_sellLimitBtn, &QPushButton::clicked, this, &PaperTradingDock::onSellLimitClicked);
    connect(m_flattenBtn, &QPushButton::clicked, this, &PaperTradingDock::onFlattenClicked);
    connect(m_cancelAllBtn, &QPushButton::clicked, this, &PaperTradingDock::onCancelAllClicked);
    updateNotional();

    // Order log table
    m_orderLog = new QTableWidget(parent);
    m_orderLog->setObjectName(QStringLiteral("paperOrderLog"));
    m_orderLog->setColumnCount(6);
    m_orderLog->setHorizontalHeaderLabels({
        QStringLiteral("ID"), QStringLiteral("Side"), QStringLiteral("Qty"),
        QStringLiteral("Fill"), QStringLiteral("Price"), QStringLiteral("Status")});
    auto* orderHeader = m_orderLog->horizontalHeader();
    for (int column = 0; column < 5; ++column)
        orderHeader->setSectionResizeMode(column, QHeaderView::ResizeToContents);
    orderHeader->setSectionResizeMode(5, QHeaderView::Stretch);
    m_orderLog->verticalHeader()->setMinimumSectionSize(22);
    m_orderLog->verticalHeader()->setMaximumSectionSize(22);
    m_orderLog->verticalHeader()->setDefaultSectionSize(22);
    m_orderLog->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    m_orderLog->verticalHeader()->setVisible(false);
    m_orderLog->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_orderLog->setMaximumHeight(120);
    auto* orderArea = new QWidget(parent);
    auto* orderStack = new QStackedLayout(orderArea);
    orderStack->setStackingMode(QStackedLayout::StackAll);
    orderStack->setContentsMargins(0, 0, 0, 0);
    orderStack->addWidget(m_orderLog);
    m_orderEmptyLabel = new QLabel(orderArea);
    m_orderEmptyLabel->setObjectName(QStringLiteral("paperOrderEmpty"));
    m_orderEmptyLabel->setAlignment(Qt::AlignCenter);
    m_orderEmptyLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_orderEmptyLabel->setAttribute(Qt::WA_TranslucentBackground);
    m_orderEmptyLabel->setStyleSheet(QStringLiteral("color: %1;").arg(theme::text3().name()));
    orderStack->addWidget(m_orderEmptyLabel);
    m_orderEmptyLabel->raise();
    layout->addWidget(orderArea);
    refreshEmptyStates();

    layout->addStretch();
}

void PaperTradingDock::buildAlgoTab(QWidget* parent) {
    auto* layout = new QVBoxLayout(parent);
    layout->setContentsMargins(4, 4, 4, 4);

    auto* algoGroup = new QGroupBox(QStringLiteral("AvendellaMM"), parent);
    auto* algoLayout = new QVBoxLayout(algoGroup);

    // Status row
    auto* statusRow = new QHBoxLayout();
    m_algoStatusLabel = new QLabel(QStringLiteral("STOPPED"), algoGroup);
    m_algoStatusLabel->setObjectName(QStringLiteral("paperAlgoStatus"));
    m_algoStatusLabel->setStyleSheet("QLabel { color: #888; font-weight: bold; }");
    m_algoFillCountLabel = new QLabel(QStringLiteral("Fills: 0"), algoGroup);
    m_algoFillCountLabel->setStyleSheet("QLabel { color: #aaa; }");
    m_algoPnlLabel = new QLabel(QStringLiteral("PnL: $0.00"), algoGroup);
    m_algoPnlLabel->setStyleSheet("QLabel { color: #aaa; }");
    statusRow->addWidget(m_algoStatusLabel);
    statusRow->addWidget(m_algoFillCountLabel);
    statusRow->addWidget(m_algoPnlLabel);
    statusRow->addStretch();
    algoLayout->addLayout(statusRow);

    // Parameters grid
    auto* paramGrid = new QGridLayout();
    paramGrid->setSpacing(4);

    auto addParam = [&](int row, const QString& label, QDoubleSpinBox*& spin,
                        double min, double max, double step, double defVal, const QString& suffix) {
        paramGrid->addWidget(new QLabel(label, algoGroup), row, 0);
        spin = new QDoubleSpinBox(algoGroup);
        spin->setRange(min, max);
        spin->setSingleStep(step);
        spin->setValue(defVal);
        spin->setSuffix(suffix);
        spin->setDecimals(4);
        paramGrid->addWidget(spin, row, 1);
    };

    addParam(0, QStringLiteral("Spread (bps):"), m_spreadSpin, 1.0, 500.0, 1.0, 10.0, QStringLiteral(" bps"));
    addParam(1, QStringLiteral("Order Qty:"),    m_orderQtySpin, 0.0001, 100.0, 0.001, 0.01, {});
    addParam(2, QStringLiteral("Max Pos:"),      m_maxPosSpin,   0.001, 100.0, 0.01,  0.1,  {});

    paramGrid->addWidget(new QLabel(QStringLiteral("On algo stop:"), algoGroup), 3, 0);
    m_onAlgoStopCombo = new QComboBox(algoGroup);
    m_onAlgoStopCombo->setObjectName(QStringLiteral("paperOnAlgoStop"));
    m_onAlgoStopCombo->addItem(QStringLiteral("Ask"), QString::fromLatin1(paper::settingValue(paper::OnAlgoStop::Ask)));
    m_onAlgoStopCombo->addItem(QStringLiteral("Always"), QString::fromLatin1(paper::settingValue(paper::OnAlgoStop::Always)));
    m_onAlgoStopCombo->addItem(QStringLiteral("Never"), QString::fromLatin1(paper::settingValue(paper::OnAlgoStop::Never)));
    m_onAlgoStopCombo->setToolTip(QStringLiteral(
        "After Stop: Ask offers to flatten the position, Always flattens it, Never keeps it."));
    {
        QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
        const auto stored = settings.value("PaperTradingDock/onAlgoStop").toString().toStdString();
        const QString value = QString::fromLatin1(paper::settingValue(paper::onAlgoStopFromSetting(stored)));
        m_onAlgoStopCombo->setCurrentIndex(std::max(0, m_onAlgoStopCombo->findData(value)));
    }
    connect(m_onAlgoStopCombo, &QComboBox::currentIndexChanged, this, [this] {
        QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
        settings.setValue("PaperTradingDock/onAlgoStop", m_onAlgoStopCombo->currentData().toString());
    });
    paramGrid->addWidget(m_onAlgoStopCombo, 3, 1);

    algoLayout->addLayout(paramGrid);

    // Start / Stop buttons
    auto* btnRow = new QHBoxLayout();
    m_startBtn = new QPushButton(QStringLiteral("▶ Start"), algoGroup);
    m_startBtn->setObjectName(QStringLiteral("paperAlgoStart"));
    m_startBtn->setStyleSheet(QStringLiteral("QPushButton { background: %1; color: %2; border: 1px solid %3; padding: 3px 8px; } QPushButton:disabled { color: %4; border-color: %3; }")
        .arg(theme::raised().name(), theme::positive().name(), theme::line().name(), theme::textOff().name()));
    m_stopBtn = new QPushButton(QStringLiteral("■ Stop"), algoGroup);
    m_stopBtn->setObjectName(QStringLiteral("paperAlgoStop"));
    m_stopBtn->setStyleSheet(QStringLiteral("QPushButton { background: %1; color: %2; border: 1px solid %3; padding: 3px 8px; } QPushButton:disabled { color: %4; border-color: %3; }")
        .arg(theme::raised().name(), kSmallSellText.name(), theme::line().name(), theme::textOff().name()));
    m_stopBtn->setEnabled(false);
    btnRow->addWidget(m_startBtn);
    btnRow->addWidget(m_stopBtn);
    btnRow->addStretch();
    algoLayout->addLayout(btnRow);

    layout->addWidget(algoGroup);
    layout->addStretch();

    connect(m_startBtn, &QPushButton::clicked, this, &PaperTradingDock::onStartAlgoClicked);
    connect(m_stopBtn, &QPushButton::clicked, this, &PaperTradingDock::onStopAlgoClicked);
    m_algoCommandTimer = new QTimer(this);
    m_algoCommandTimer->setObjectName(QStringLiteral("paperAlgoTimeout"));
    m_algoCommandTimer->setSingleShot(true);
    connect(m_algoCommandTimer, &QTimer::timeout, this, [this] {
        cancelStopOperation(); // no acknowledgement, no flatten
        if (m_pendingAlgoAction.isEmpty()) return;
        const bool stopping = m_pendingAlgoAction == QStringLiteral("stop");
        m_pendingAlgoAction.clear();
        setAlgoState(QStringLiteral("UNCONFIRMED"),
                     stopping ? QStringLiteral("No stop acknowledgement; server state unknown")
                              : QStringLiteral("No start acknowledgement or order activity; server state unknown"),
                     true, true);
    });
}

void PaperTradingDock::buildBacktestTab(QWidget* parent) {
    auto* layout = new QVBoxLayout(parent);
    layout->setContentsMargins(6, 6, 6, 6);
    layout->setSpacing(6);

    auto* sourceRow = new QHBoxLayout();
    auto* sourceLabel = new QLabel(QStringLiteral("Source:"), parent);
    m_btSource = new QComboBox(parent);
    m_btSource->setObjectName("backtestSource");
    m_btSource->addItems({QStringLiteral("Journal"), QStringLiteral("File")});
    sourceLabel->setBuddy(m_btSource);
    sourceRow->addWidget(sourceLabel);
    sourceRow->addWidget(m_btSource, 1);
    layout->addLayout(sourceRow);

    auto* journalGroup = new QWidget(parent);
    auto* journalGrid = new QGridLayout(journalGroup);
    journalGrid->setContentsMargins(0, 0, 0, 0);
    journalGrid->setSpacing(4);
    const auto today = QDateTime::currentDateTimeUtc().date();
    m_btFrom = new QDateEdit(today.addDays(-1), journalGroup);
    m_btTo = new QDateEdit(today, journalGroup);
    m_btFrom->setObjectName("backtestFrom");
    m_btTo->setObjectName("backtestTo");
    int column = 0;
    for (auto* edit : {m_btFrom, m_btTo}) {
        edit->setDisplayFormat("yyyy-MM-dd");
        edit->setCalendarPopup(true);
        auto* label = new QLabel(column == 0 ? QStringLiteral("From (UTC):") : QStringLiteral("To (UTC):"), journalGroup);
        label->setBuddy(edit);
        journalGrid->addWidget(label, 0, column++);
        journalGrid->addWidget(edit, 0, column++);
    }
    m_btTo->setToolTip(QStringLiteral("Exclusive end date in UTC"));
    m_btJournalRoot = new QLineEdit(QString::fromUtf8(trading::DefaultJournalRoot), journalGroup);
    m_btJournalRoot->setObjectName("backtestJournalRoot");
    auto* rootLabel = new QLabel(QStringLiteral("Journal root:"), journalGroup);
    rootLabel->setBuddy(m_btJournalRoot);
    journalGrid->addWidget(rootLabel, 1, 0);
    journalGrid->addWidget(m_btJournalRoot, 1, 1, 1, 3);
    layout->addWidget(journalGroup);

    // ── Trade log file picker ───────────────────────────────────────────────
    auto* fileGroup = new QGroupBox(QStringLiteral("Trade Log"), parent);
    auto* fileLayout = new QHBoxLayout(fileGroup);
    fileLayout->setSpacing(4);
    m_btFilePath = new QLineEdit(fileGroup);
    m_btFilePath->setPlaceholderText(QStringLiteral("/path/to/trades.csv"));
    fileLayout->addWidget(m_btFilePath, 1);
    auto* browseBtn = new QPushButton(QStringLiteral("Browse"), fileGroup);
    browseBtn->setFixedWidth(60);
    fileLayout->addWidget(browseBtn);
    layout->addWidget(fileGroup);
    fileGroup->hide();
    connect(m_btSource, &QComboBox::currentIndexChanged, this, [journalGroup, fileGroup](int index) {
        journalGroup->setVisible(index == 0);
        fileGroup->setVisible(index == 1);
    });

    // ── Parameters ─────────────────────────────────────────────────────────
    auto* paramGroup = new QGroupBox(QStringLiteral("Parameters"), parent);
    auto* paramGrid = new QGridLayout(paramGroup);
    paramGrid->setSpacing(4);

    auto addLabeledSpin = [&](int row, const QString& label, QDoubleSpinBox*& spin,
                              double min, double max, double step, double def,
                              const QString& suffix) {
        paramGrid->addWidget(new QLabel(label, paramGroup), row, 0);
        spin = new QDoubleSpinBox(paramGroup);
        spin->setRange(min, max);
        spin->setSingleStep(step);
        spin->setValue(def);
        spin->setSuffix(suffix);
        spin->setDecimals(4);
        paramGrid->addWidget(spin, row, 1);
    };

    paramGrid->addWidget(new QLabel(QStringLiteral("Symbol:"), paramGroup), 0, 0);
    m_btSymbol = new QLineEdit(QStringLiteral("BTC-USD"), paramGroup);
    m_btSymbol->setAccessibleName(QStringLiteral("Backtest product"));
    m_btSymbol->setObjectName("backtestProduct");
    paramGrid->addWidget(m_btSymbol, 0, 1);

    addLabeledSpin(1, QStringLiteral("Spread (bps):"), m_btSpread,  1.0, 500.0, 1.0, 10.0, QStringLiteral(" bps"));
    addLabeledSpin(2, QStringLiteral("Order Qty:"),    m_btQty,     0.0001, 100.0, 0.001, 0.01, {});
    addLabeledSpin(3, QStringLiteral("Max Pos:"),      m_btMaxPos,  0.001, 100.0, 0.01,  0.1,  {});
    layout->addWidget(paramGroup);

    // ── Run button + status ─────────────────────────────────────────────────
    auto* runRow = new QHBoxLayout();
    m_btRunBtn = new QPushButton(QStringLiteral("▶ Run Backtest"), parent);
    m_btRunBtn->setStyleSheet("QPushButton { background: #1a3a6a; color: #82b4ff; border: 1px solid #4478cc; padding: 4px 12px; }");
    m_btStatus = new QLabel(QStringLiteral("Choose a UTC range and press Run."), parent);
    m_btStatus->setStyleSheet("QLabel { color: #888; }");
    m_btStatus->setObjectName("backtestStatus");
    connect(m_btSource, &QComboBox::currentIndexChanged, this, [this](int index) {
        if (m_btProcess && m_btProcess->state() != QProcess::NotRunning) return;
        m_btStatus->setText(index == 0 ? QStringLiteral("Choose a UTC range and press Run.")
                                      : QStringLiteral("Select a trade log and press Run."));
        m_btStatus->setStyleSheet("QLabel { color: #888; }");
    });
    runRow->addWidget(m_btRunBtn);
    runRow->addWidget(m_btStatus, 1);
    layout->addLayout(runRow);

    // ── Output area ─────────────────────────────────────────────────────────
    m_btOutput = new QPlainTextEdit(parent);
    m_btOutput->setReadOnly(true);
    m_btOutput->setStyleSheet(
        theme::themed("QPlainTextEdit { background: @surface; color: #c0c8d4; border: 1px solid @divider; }"));
    m_btOutput->setMinimumHeight(120);
    layout->addWidget(m_btOutput, 1);

    // ── Browse handler ─────────────────────────────────────────────────────
    connect(browseBtn, &QPushButton::clicked, this, [this]() {
        const QString path = QFileDialog::getOpenFileName(
            this,
            QStringLiteral("Select Trade Log"),
            QDir::homePath(),
            QStringLiteral("CSV Trade Logs (*.csv)"));
        if (!path.isEmpty()) {
            m_btFilePath->setText(path);
        }
    });

    // ── Run handler ────────────────────────────────────────────────────────
    connect(m_btRunBtn, &QPushButton::clicked, this, [this]() {
        const QString inputPath = m_btFilePath->text().trimmed();
        const bool journal = m_btSource->currentIndex() == 0;
        if (journal && (m_btFrom->date() >= m_btTo->date() || m_btJournalRoot->text().trimmed().isEmpty())) {
            m_btStatus->setText(QStringLiteral("Error: select a journal root and a valid UTC range."));
            m_btStatus->setStyleSheet("QLabel { color: #f44336; }");
            return;
        }
        if (journal && !QFileInfo::exists(m_btJournalRoot->text().trimmed())) {
            m_btStatus->setText(QStringLiteral("Error: journal root not found."));
            m_btStatus->setStyleSheet("QLabel { color: #f44336; }");
            return;
        }
        if (!journal && inputPath.isEmpty()) {
            m_btStatus->setText(QStringLiteral("Error: no trade log selected."));
            m_btStatus->setStyleSheet("QLabel { color: #f44336; }");
            return;
        }
        if (!journal && !QFileInfo::exists(inputPath)) {
            m_btStatus->setText(QStringLiteral("Error: file not found."));
            m_btStatus->setStyleSheet("QLabel { color: #f44336; }");
            return;
        }

        // Locate sentinel-backtest binary relative to the running application.
        const QString appDir = QCoreApplication::applicationDirPath();
        const QStringList candidates = paper::backtestBinaryCandidates(appDir,
#ifdef Q_OS_WIN
                                                                        true
#else
                                                                        false
#endif
        );

        QString backtestBin;
        for (const auto& c : candidates) {
            if (QFileInfo::exists(c) && QFileInfo(c).isExecutable()) {
                backtestBin = QDir::cleanPath(c);
                break;
            }
        }

        if (backtestBin.isEmpty()) {
            m_btStatus->setText(QStringLiteral("Error: sentinel-backtest binary not found."));
            m_btStatus->setStyleSheet("QLabel { color: #f44336; }");
            return;
        }

        // Kill any previous run.
        if (m_btProcess && m_btProcess->state() != QProcess::NotRunning) {
            m_btProcess->kill();
            m_btProcess->waitForFinished(500);
        }

        m_btStderr.clear();
        m_btOutput->clear();
        m_btStatus->setText(QStringLiteral("Running..."));
        m_btStatus->setStyleSheet("QLabel { color: #ffc107; }");
        m_btRunBtn->setEnabled(false);

        const QString symbol  = m_btSymbol->text().trimmed().isEmpty()
                                    ? QStringLiteral("BTC-USD")
                                    : m_btSymbol->text().trimmed();
        const QString spread  = QString::number(m_btSpread->value(), 'f', 2);
        const QString qty     = QString::number(m_btQty->value(), 'f', 4);
        const QString maxPos  = QString::number(m_btMaxPos->value(), 'f', 4);

        if (!m_btProcess) {
            m_btProcess = new QProcess(this);
            connect(m_btProcess, &QProcess::readyReadStandardOutput, this, [this]() {
                m_btOutput->appendPlainText(QString::fromLocal8Bit(m_btProcess->readAllStandardOutput()).trimmed());
            });
            connect(m_btProcess, &QProcess::readyReadStandardError, this, [this]() {
                const auto text = QString::fromLocal8Bit(m_btProcess->readAllStandardError());
                m_btStderr += text;
                m_btOutput->appendPlainText(QStringLiteral("[stderr] ") + text.trimmed());
            });
            connect(m_btProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
                if (error != QProcess::FailedToStart) return;
                m_btRunBtn->setEnabled(true);
                m_btStatus->setText(QStringLiteral("Error: backtest failed to start."));
                m_btStatus->setStyleSheet("QLabel { color: #f44336; }");
                m_btOutput->appendPlainText(m_btProcess->errorString());
            });
            connect(m_btProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                    this, [this](int code, QProcess::ExitStatus status) {
                const auto remaining = QString::fromLocal8Bit(m_btProcess->readAllStandardError());
                m_btStderr += remaining;
                if (!remaining.isEmpty()) {
                    m_btOutput->appendPlainText(QStringLiteral("[stderr] ") + remaining.trimmed());
                }
                m_btRunBtn->setEnabled(true);
                if (status == QProcess::CrashExit || code != 0) {
                    m_btStatus->setText(m_btStderr.contains(QStringLiteral("no trades in range"))
                        ? QStringLiteral("Error: no trades in range.") : QString("Exited with code %1").arg(code));
                    m_btStatus->setStyleSheet("QLabel { color: #f44336; }");
                } else {
                    m_btStatus->setText(QStringLiteral("Done."));
                    m_btStatus->setStyleSheet("QLabel { color: #4caf50; }");
                }
            });
        }

        const QStringList arguments = journal
            ? QStringList{"--product", symbol, "--from", m_btFrom->date().toString("yyyy-MM-dd"),
                          "--to", m_btTo->date().toString("yyyy-MM-dd"), "--journal",
                          m_btJournalRoot->text().trimmed(), "--spread", spread, "--qty", qty, "--maxpos", maxPos}
            : QStringList{inputPath, symbol, spread, qty, maxPos};
        m_btProcess->start(backtestBin, arguments);
    });
}

void PaperTradingDock::buildPnlPanel(QWidget* parent) {
    auto* layout = new QVBoxLayout(parent);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->setSpacing(2);

    // Window buttons
    auto* windowRow = new QHBoxLayout();
    auto* windowButtons = new QButtonGroup(parent);
    windowButtons->setExclusive(true);
    auto addWinBtn = [&](const QString& label, PnlCurveItem::Window w) {
        auto* btn = new QToolButton(parent);
        btn->setText(label);
        btn->setCheckable(true);
        btn->setFixedWidth(32);
        btn->setStyleSheet(QStringLiteral("QToolButton { background: transparent; color: %1; border: 1px solid %2; } QToolButton:checked { background: %3; color: %4; border-color: %5; }")
            .arg(kText2.name(), theme::line().name(), theme::sel().name(), theme::text().name(), theme::selLine().name()));
        windowButtons->addButton(btn);
        if (w == PnlCurveItem::Window::All) btn->setChecked(true);
        connect(btn, &QToolButton::clicked, this, [this, w]() {
            if (m_pnlCurve) m_pnlCurve->setWindow(w);
        });
        windowRow->addWidget(btn);
    };
    addWinBtn(QStringLiteral("1m"), PnlCurveItem::Window::Min1);
    addWinBtn(QStringLiteral("5m"), PnlCurveItem::Window::Min5);
    addWinBtn(QStringLiteral("1h"), PnlCurveItem::Window::Hour1);
    addWinBtn(QStringLiteral("All"), PnlCurveItem::Window::All);
    windowRow->addStretch();
    layout->addLayout(windowRow);

    m_pnlCurve = new PnlCurveItem(parent);
    m_pnlCurve->setMinimumHeight(80);
    layout->addWidget(m_pnlCurve);
}

void PaperTradingDock::resetForSymbolChange() {
    m_lastPrice = 0.0;
    // A limit belongs to one product. A new symbol requires its own price or a new tick.
    if (m_limitPriceSpin) {
        QSignalBlocker blocker(m_limitPriceSpin);
        m_limitPriceSpin->setValue(0.0);
    }
    m_limitUserOwned = false;
    m_algoActivityEligible = false;
    if (m_symbolLabel) m_symbolLabel->setText(m_symbol.isEmpty() ? QStringLiteral("No symbol") : m_symbol);
    if (m_manualQtySpin) m_manualQtySpin->setSuffix(QStringLiteral(" ") + (m_symbol.isEmpty() ? QStringLiteral("base") : m_symbol.section('-', 0, 0)));
    if (m_limitPriceSpin) m_limitPriceSpin->setSuffix(QStringLiteral(" ") + (m_symbol.isEmpty() ? QStringLiteral("quote") : m_symbol.section('-', 1, 1)));
    updateNotional();
    m_shownLast = m_shownAvg = 0.0;
    if (m_waitingLabel) {
        m_waitingLabel->setText(!m_dataSource ? QStringLiteral("No data source")
            : !m_streamAvailable ? QStringLiteral("Trading stream disconnected")
            : m_symbol.isEmpty() ? QStringLiteral("Select a symbol") : QStringLiteral("Awaiting update"));
        m_waitingLabel->show();
    }
    if (m_lastPriceLabel) {
        m_lastPriceLabel->setStyleSheet(QStringLiteral("color: %1; font-size: 16px; font-weight: 500;").arg(theme::text3().name()));
        m_lastPriceLabel->setText(QStringLiteral("—"));
    }
    if (m_posLabel) {
        m_posLabel->setText(QStringLiteral("—"));
    }
    if (m_avgPriceLabel) {
        m_avgPriceLabel->setText(QStringLiteral("—"));
    }
    if (m_uPnlLabel) {
        m_uPnlLabel->setStyleSheet(QStringLiteral("color: %1;").arg(theme::text3().name()));
        m_uPnlLabel->setText(QStringLiteral("—"));
    }
    if (m_rPnlLabel) {
        m_rPnlLabel->setStyleSheet(QStringLiteral("color: %1;").arg(theme::text3().name()));
        m_rPnlLabel->setText(QStringLiteral("—"));
    }
    if (m_totalPnlLabel) {
        m_totalPnlLabel->setStyleSheet(QStringLiteral("color: %1; font-size: 16px; font-weight: 500;").arg(theme::text3().name()));
        m_totalPnlLabel->setText(QStringLiteral("—"));
    }
    if (m_orderLog) {
        m_orderLog->setRowCount(0);
        m_orderIdToRow.clear();
    }
    if (m_pnlCurve) {
        m_pnlCurve->clear();
    }
    m_algoFillCount = 0;
    m_algoCumPnl = 0.0;
    m_countedAlgoFillIds.clear();
    if (m_algoFillCountLabel) m_algoFillCountLabel->setText(QStringLiteral("Fills: —"));
    if (m_algoPnlLabel) m_algoPnlLabel->setText(QStringLiteral("PnL: awaiting update"));
    // The account is not per symbol: show this symbol's part of it.
    if (!m_symbol.isEmpty()) {
        const std::string symbol = m_symbol.toStdString();
        for (const auto& order : m_account.openOrdersFor(symbol)) onOrderUpdated(order);
        if (const auto position = m_account.positionFor(symbol)) onPositionUpdated(*position);
        else if (m_account.known()) showFlatPosition();
    }
    refreshAlgoView();
    refreshManualReadiness();
    refreshEmptyStates();
}

// The algo panel from the account state; a command in flight keeps its pending text.
void PaperTradingDock::refreshAlgoView(const QString& stoppedReason) {
    if (!m_streamAvailable) {
        m_algoActivityEligible = false;
        m_algoRunningConfirmed = false;
        setAlgoState(QStringLiteral("UNAVAILABLE"), QStringLiteral("Trading stream unavailable"), false, false);
        return;
    }
    if (m_pendingAlgoAction == QStringLiteral("start")) {
        setAlgoState(QStringLiteral("START PENDING"),
                     QStringLiteral("Awaiting the server's acknowledgement or algo activity"), false, true);
        return;
    }
    if (m_pendingAlgoAction == QStringLiteral("stop")) {
        setAlgoState(QStringLiteral("STOPPING / UNCONFIRMED"),
                     QStringLiteral("Awaiting the server's stop acknowledgement"), false, false);
        return;
    }
    if (!m_account.known()) {
        m_algoActivityEligible = false;
        m_algoRunningConfirmed = false;
        setAlgoState(QStringLiteral("UNCONFIRMED"), QStringLiteral("Awaiting the server's trading snapshot"),
                     !m_symbol.isEmpty(), false);
        return;
    }
    const auto* algo = m_account.runningAlgo("AvendellaMM");
    if (!algo) {
        m_algoActivityEligible = false;
        m_algoRunningConfirmed = false;
        setAlgoState(QStringLiteral("STOPPED"),
                     stoppedReason.isEmpty() ? QStringLiteral("The server reports the algo is not running")
                                             : stoppedReason,
                     !m_symbol.isEmpty(), false);
        return;
    }
    const QString algoSymbol = QString::fromStdString(algo->symbol);
    m_algoActivityEligible = algoSymbol == m_symbol;
    m_algoRunningConfirmed = true;
    setAlgoState(algoSymbol == m_symbol ? QStringLiteral("RUNNING") : QStringLiteral("RUNNING ON %1").arg(algoSymbol),
                 QStringLiteral("The server reports the algo running on %1").arg(algoSymbol), false, true);
}

void PaperTradingDock::updateNotional() {
    if (!m_notionalLabel || !m_manualQtySpin) return;
    refreshManualReadiness();
    const double price = m_limitPriceSpin && m_limitPriceSpin->value() > 0.0
        ? m_limitPriceSpin->value() : m_lastPrice;
    const QString quote = m_symbol.section('-', 1, 1);
    const double notional = price * m_manualQtySpin->value();
    m_notionalLabel->setText(price > 0.0
        ? QStringLiteral("Est. quote notional: %1 %2").arg(
              QString::number(notional, 'f', priceDecimals(notional)),
              quote.isEmpty() ? QStringLiteral("quote") : quote)
        : QStringLiteral("Est. quote notional: —"));
}

void PaperTradingDock::refreshManualReadiness() {
    if (!m_manualQtySpin || !m_limitPriceSpin) return;
    bool displayedValid = false;
    const double displayed = m_limitPriceSpin->locale().toDouble(m_limitPriceSpin->cleanText(), &displayedValid);
    const bool connected = m_dataSource && m_streamAvailable && !m_symbol.isEmpty();
    const bool ready = connected && m_account.known();
    const bool hasLimit = displayedValid && std::isfinite(displayed) && displayed > 0.0
        && std::isfinite(m_limitPriceSpin->value()) && m_limitPriceSpin->value() > 0.0;
    const QString connectedReason = !m_dataSource ? QStringLiteral("No data source.")
        : !m_streamAvailable ? QStringLiteral("Trading stream disconnected.")
        : m_symbol.isEmpty() ? QStringLiteral("Select a symbol to trade.") : QString();
    const QString reason = !connectedReason.isEmpty() ? connectedReason
        : !m_account.known() ? QStringLiteral("Awaiting the server's trading snapshot.") : QString();
    for (auto* button : {m_buyMarketBtn, m_sellMarketBtn}) {
        if (!button) continue;
        button->setEnabled(ready);
        button->setToolTip(reason);
    }
    for (auto* button : {m_flattenBtn, m_cancelAllBtn}) {
        if (!button) continue;
        button->setEnabled(connected);
        button->setToolTip(connectedReason);
    }
    for (auto* button : {m_buyLimitBtn, m_sellLimitBtn}) {
        if (!button) continue;
        button->setEnabled(ready && hasLimit);
        button->setToolTip(!reason.isEmpty() ? reason : hasLimit ? QString()
            : QStringLiteral("Enter a positive limit price to place a limit order."));
    }
}

void PaperTradingDock::refreshEmptyStates() {
    const QString state = !m_streamAvailable ? QStringLiteral("Trading stream disconnected")
        : m_symbol.isEmpty() ? QStringLiteral("Select a symbol")
        : !m_account.known() ? QStringLiteral("Awaiting update")
        : QStringLiteral("No orders this session");
    if (m_orderEmptyLabel) {
        m_orderEmptyLabel->setText(state);
        m_orderEmptyLabel->setVisible(m_orderLog && m_orderLog->rowCount() == 0);
    }
    if (m_pnlCurve) m_pnlCurve->setEmptyText(!m_streamAvailable ? QStringLiteral("Trading stream disconnected")
        : m_symbol.isEmpty() ? QStringLiteral("Select a symbol")
        : !m_account.known() ? QStringLiteral("Awaiting update") : QStringLiteral("No PnL this session"));
}

void PaperTradingDock::showFlatPosition() {
    if (m_posLabel) m_posLabel->setText(QStringLiteral("0.00000000"));
    if (m_avgPriceLabel) m_avgPriceLabel->setText(QStringLiteral("—"));
    if (m_uPnlLabel) { m_uPnlLabel->setText(QStringLiteral("$0.00")); m_uPnlLabel->setStyleSheet(QStringLiteral("color: %1;").arg(theme::text().name())); }
    if (m_rPnlLabel) { m_rPnlLabel->setText(QStringLiteral("$0.00")); m_rPnlLabel->setStyleSheet(QStringLiteral("color: %1;").arg(theme::text().name())); }
    if (m_totalPnlLabel) { m_totalPnlLabel->setText(QStringLiteral("$0.00")); m_totalPnlLabel->setStyleSheet(QStringLiteral("color: %1; font-size: 16px; font-weight: 500;").arg(theme::text().name())); }
    if (m_waitingLabel) m_waitingLabel->hide();
}

void PaperTradingDock::updatePricePrecision(double price) {
    if (!m_limitPriceSpin) return;
    const int decimals = priceDecimals(price);
    if (decimals > m_limitPriceSpin->decimals()) m_limitPriceSpin->setDecimals(decimals);
    m_limitPriceSpin->setSingleStep(std::pow(10.0, -decimals));
    static_cast<TicketSpinBox*>(m_limitPriceSpin)->setMinimumDisplayDecimals(decimals);
}

void PaperTradingDock::setAlgoState(const QString& text, const QString& reason,
                                    bool canStart, bool canStop) {
    if (m_algoStatusLabel) {
        m_algoStatusLabel->setText(text);
        m_algoStatusLabel->setToolTip(reason);
        const char* color = text.startsWith(QStringLiteral("RUNNING")) ? "#4caf50"
                          : text == QStringLiteral("UNAVAILABLE") ? "#f44336" : "#ffcc80";
        m_algoStatusLabel->setStyleSheet(QStringLiteral("QLabel { color: %1; font-weight: bold; }").arg(color));
    }
    if (m_startBtn) { m_startBtn->setEnabled(canStart); m_startBtn->setToolTip(reason); }
    if (m_stopBtn) { m_stopBtn->setEnabled(canStop); m_stopBtn->setToolTip(reason); }
}

// ─── Slots ──────────────────────────────────────────────────────────────────

void PaperTradingDock::onTradeReceived(const Trade& trade) {
    if (m_symbol.isEmpty() || QString::fromStdString(trade.product_id) != m_symbol) {
        return;
    }
    if (!std::isfinite(trade.price) || trade.price <= 0.0) return;
    if (m_lastPriceLabel) {
        m_lastPriceLabel->setStyleSheet(QStringLiteral("color: %1; font-size: 16px; font-weight: 500;").arg(theme::text().name()));
        updatePricePrecision(trade.price);
        m_shownLast = trade.price;
        m_lastPriceLabel->setText(shownPrice(m_symbol, trade.price));
    }
    if (std::isfinite(trade.price) && trade.price > 0.0) {
        m_lastPrice = trade.price;
        if (m_limitPriceSpin && !m_limitUserOwned) {
            QSignalBlocker blocker(m_limitPriceSpin);
            m_limitPriceSpin->setValue(trade.price);
        }
        updateNotional();
    }
}

void PaperTradingDock::onOrderUpdated(const trading::OrderUpdate& update) {
    m_account.apply(update);
    if (m_symbol.isEmpty() || QString::fromStdString(update.symbol) != m_symbol) {
        return;
    }

    const bool follow = m_orderLog->verticalScrollBar()->value()
        >= m_orderLog->verticalScrollBar()->maximum() - 1;
    const QString oid = QString::fromStdString(update.orderId);
    int row = m_orderIdToRow.value(oid, -1);
    if (row < 0) {
        row = m_orderLog->rowCount();
        m_orderLog->insertRow(row);
        m_orderLog->setItem(row, 0, new QTableWidgetItem(oid));
        m_orderIdToRow.insert(oid, row);
        for (int c = 1; c < 6; ++c) {
            auto* item = new QTableWidgetItem(QString());
            if (c >= 2 && c <= 4) item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            m_orderLog->setItem(row, c, item);
        }
    }
    const bool isAlgo = !update.algoId.empty();
    const QColor rowColor = isAlgo ? QColor(20, 40, 60) : theme::surface(); // algo rows keep their blue
    QColor statusColor = QColor(210, 220, 240);
    switch (update.status) {
    case trading::OrderStatus::Filled:
        statusColor = QColor(91, 227, 155);
        break;
    case trading::OrderStatus::Partial:
    case trading::OrderStatus::Open:
    case trading::OrderStatus::New:
        statusColor = QColor(120, 170, 255);
        break;
    case trading::OrderStatus::Canceled:
        statusColor = QColor(255, 183, 94);
        break;
    case trading::OrderStatus::Rejected:
        statusColor = QColor(255, 120, 120);
        break;
    }
    for (int c = 0; c < 6; ++c) {
        if (m_orderLog->item(row, c)) {
            m_orderLog->item(row, c)->setBackground(rowColor);
            m_orderLog->item(row, c)->setForeground(statusColor);
        }
    }
    m_orderLog->item(row, 1)->setText(QString::fromUtf8(trading::toString(update.side)));
    m_orderLog->item(row, 2)->setText(formatFixedTrimmed(update.qty, QLocale::c(), 8));
    m_orderLog->item(row, 3)->setText(formatFixedTrimmed(update.filledQty, QLocale::c(), 8));
    const double logPrice = update.limitPrice > 0.0 ? update.limitPrice : update.avgPrice;
    m_orderLog->item(row, 4)->setData(Qt::UserRole, logPrice);
    m_orderLog->item(row, 4)->setText(shownPrice(m_symbol, logPrice));
    m_orderLog->item(row, 5)->setText(QString::fromUtf8(trading::toString(update.status)));
    if (follow) m_orderLog->scrollToBottom();
    refreshEmptyStates();

    if (!update.algoId.empty() && update.status == trading::OrderStatus::Filled) {
        if (!m_countedAlgoFillIds.contains(oid)) {
            m_countedAlgoFillIds.insert(oid);
            ++m_algoFillCount;
            if (m_algoFillCountLabel) {
                m_algoFillCountLabel->setText(QString("Fills: %1").arg(m_algoFillCount));
            }
        }
    }
}

void PaperTradingDock::reformatPrices() {
    if (m_lastPriceLabel && m_shownLast > 0.0) m_lastPriceLabel->setText(shownPrice(m_symbol, m_shownLast));
    if (m_avgPriceLabel && m_shownAvg != 0.0) m_avgPriceLabel->setText(shownPrice(m_symbol, m_shownAvg));
    for (int row = 0; row < m_orderLog->rowCount(); ++row)
        if (auto* item = m_orderLog->item(row, 4); item && item->data(Qt::UserRole).isValid())
            item->setText(shownPrice(m_symbol, item->data(Qt::UserRole).toDouble()));
}

void PaperTradingDock::onPositionUpdated(const trading::PositionUpdate& update) {
    m_account.apply(update);
    if (m_symbol.isEmpty() || QString::fromStdString(update.symbol) != m_symbol) {
        return;
    }

    if (m_posLabel)
        m_posLabel->setText(QString::number(update.positionQty, 'f', 8));
    if (m_waitingLabel) m_waitingLabel->hide();
    if (m_avgPriceLabel) {
        m_shownAvg = update.avgPrice;
        m_avgPriceLabel->setText(shownPrice(m_symbol, update.avgPrice));
    }

    if (m_uPnlLabel) {
        m_uPnlLabel->setStyleSheet(pnlStyle(update.unrealizedPnl));
        m_uPnlLabel->setText(formatDollars(update.unrealizedPnl));
    }
    if (m_rPnlLabel) {
        m_rPnlLabel->setStyleSheet(pnlStyle(update.realizedPnl));
        m_rPnlLabel->setText(formatDollars(update.realizedPnl));
    }
    const double total = update.unrealizedPnl + update.realizedPnl;
    if (m_totalPnlLabel) {
        m_totalPnlLabel->setStyleSheet(pnlStyle(total) + QStringLiteral("font-size: 16px; font-weight: 500;"));
        m_totalPnlLabel->setText(formatDollars(total));
    }
}

// Late order activity after stop/disconnect cannot restore RUNNING. Accept it
// again only after a new start command or a server snapshot confirming the algo runs.
void PaperTradingDock::onAlgoOrderEvent(const trading::AlgoOrderEvent& event) {
    if (m_symbol.isEmpty() || QString::fromStdString(event.symbol) != m_symbol) {
        return;
    }
    if (event.algoId != "AvendellaMM") return;
    if (!m_algoActivityEligible) return;
    // An order event proves algo execution, including an order rejection. It does not
    // acknowledge the command or confirm a stop request.
    if (m_pendingAlgoAction == QStringLiteral("stop")) return;
    // The server's snapshot already confirmed it; activity adds nothing.
    if (m_algoRunningConfirmed && m_pendingAlgoAction.isEmpty()) return;
    if (m_algoCommandTimer) m_algoCommandTimer->stop();
    m_pendingAlgoAction.clear();
    setAlgoState(QStringLiteral("RUNNING / ACTIVITY OBSERVED"),
                 event.status == trading::OrderStatus::Rejected
                     ? QStringLiteral("Algo emitted a rejected order; lifecycle has no acknowledgement")
                     : QStringLiteral("Algo order activity observed; lifecycle has no acknowledgement"),
                 false, true);
}

void PaperTradingDock::onPnlSnapshot(const trading::PnlSnapshot& snap) {
    if (m_symbol.isEmpty() || QString::fromStdString(snap.symbol) != m_symbol) {
        return;
    }
    if (!m_pnlCurve) return;
    m_pnlCurve->appendPoint(snap.timestampMs, snap.totalPnl, QString::fromStdString(snap.algoId));

    // Update algo pnl label if this is an algo snapshot
    if (!snap.algoId.empty() && m_algoPnlLabel) {
        m_algoCumPnl = snap.totalPnl;
        const QString style = snap.totalPnl >= 0 ? "color: #4caf50;" : "color: #f44336;";
        m_algoPnlLabel->setStyleSheet(style);
        m_algoPnlLabel->setText(QString("PnL: %1").arg(formatDollars(snap.totalPnl)));
    }
}

void PaperTradingDock::onBuyMarketClicked() {
    sendManualCommand(trading::TradeAction::PlaceOrder, trading::OrderSide::Buy, trading::OrderType::Market);
}

void PaperTradingDock::onSellMarketClicked() {
    sendManualCommand(trading::TradeAction::PlaceOrder, trading::OrderSide::Sell, trading::OrderType::Market);
}

void PaperTradingDock::onBuyLimitClicked() {
    sendManualCommand(trading::TradeAction::PlaceOrder, trading::OrderSide::Buy, trading::OrderType::Limit, true,
                      m_limitPriceSpin ? m_limitPriceSpin->value() : 0.0);
}

void PaperTradingDock::onSellLimitClicked() {
    sendManualCommand(trading::TradeAction::PlaceOrder, trading::OrderSide::Sell, trading::OrderType::Limit, true,
                      m_limitPriceSpin ? m_limitPriceSpin->value() : 0.0);
}

void PaperTradingDock::onFlattenClicked() {
    sendManualCommand(trading::TradeAction::Flatten, trading::OrderSide::Unknown, trading::OrderType::Market);
}

void PaperTradingDock::onCancelAllClicked() {
    sendManualCommand(trading::TradeAction::CancelAll, trading::OrderSide::Unknown, trading::OrderType::Market);
}

void PaperTradingDock::onStartAlgoClicked() {
    if (!m_dataSource || !m_streamAvailable || m_symbol.isEmpty()) return;

    trading::AlgoParams params;
    params.spreadBps = m_spreadSpin ? m_spreadSpin->value() : 10.0;
    params.orderQty = m_orderQtySpin ? m_orderQtySpin->value() : 0.01;
    params.maxPositionQty = m_maxPosSpin ? m_maxPosSpin->value() : 0.1;

    m_pendingAlgoCommandId = sendAlgoCommand("start", params, m_symbol);
    m_algoActivityEligible = true;
    m_algoRunningConfirmed = false;
    m_pendingAlgoAction = QStringLiteral("start");
    setAlgoState(QStringLiteral("START PENDING"),
                 QStringLiteral("Awaiting the server's acknowledgement or algo activity"),
                 false, true);
    m_algoCommandTimer->start(5000);
    m_algoFillCount = 0;
    m_countedAlgoFillIds.clear();
    if (m_algoFillCountLabel) {
        m_algoFillCountLabel->setText(QStringLiteral("Fills: 0"));
    }
}

void PaperTradingDock::onStopAlgoClicked() {
    // The stop names the running algo's own symbol, not the one on screen.
    const auto* algo = m_account.runningAlgo("AvendellaMM");
    const QString algoSymbol = algo ? QString::fromStdString(algo->symbol) : m_symbol;
    if (!m_dataSource || !m_streamAvailable || algoSymbol.isEmpty()) return;
    m_pendingAlgoCommandId = sendAlgoCommand("stop", trading::AlgoParams{}, algoSymbol);
    m_algoActivityEligible = false;
    m_algoRunningConfirmed = false;

    m_pendingAlgoAction = QStringLiteral("stop");
    setAlgoState(QStringLiteral("STOPPING / UNCONFIRMED"),
                 QStringLiteral("Awaiting the server's stop acknowledgement"), false, false);
    m_algoCommandTimer->start(5000);
    // Nothing else is decided now: the acknowledgement names the positions to flatten.
    cancelStopOperation();
    m_stopOperation = StopOperation{m_pendingAlgoCommandId, m_connectionGeneration, m_account.epoch()};
}

QString PaperTradingDock::sendAlgoCommand(const std::string& action, const trading::AlgoParams& params,
                                          const QString& symbol) {
    const QString commandId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_dataSource->sendAlgoCommand("AvendellaMM", action, symbol.toStdString(), params, commandId.toStdString());
    return commandId;
}

paper::OnAlgoStop PaperTradingDock::onAlgoStopPolicy() const {
    const auto value = m_onAlgoStopCombo ? m_onAlgoStopCombo->currentData().toString().toStdString() : std::string();
    return paper::onAlgoStopFromSetting(value);
}

bool PaperTradingDock::stopOperationCurrent(const StopOperation& op) const {
    return op.generation == m_connectionGeneration && op.epoch == m_account.epoch();
}

void PaperTradingDock::cancelStopOperation() {
    m_stopOperation.reset();
    if (m_flattenPrompt) {
        // Closing it must not send anything: drop the handler first.
        m_flattenPrompt->disconnect(this);
        m_flattenPrompt->reject();
        m_flattenPrompt->deleteLater();
        m_flattenPrompt = nullptr;
    }
}

// The stop's acknowledgement on the connection and server session that sent it: every
// position still open after the stop (fills that raced it included) is a target.
void PaperTradingDock::onStopAcknowledged(const trading::TradingSnapshot& ack) {
    m_stopOperation->acknowledged = true;
    const StopOperation op = *m_stopOperation;
    QStringList targets;
    for (const auto& p : ack.positions) {
        if (std::abs(p.positionQty) > 1e-12) targets << QString::fromStdString(p.symbol);
    }
    targets.sort();
    const auto policy = onAlgoStopPolicy();
    if (targets.isEmpty() || paper::stepAfterAlgoStop(policy) == paper::AlgoStopStep::Keep) {
        m_stopOperation.reset();
        return;
    }
    if (paper::stepAfterAlgoStop(policy) == paper::AlgoStopStep::Flatten) {
        m_stopOperation.reset();
        flattenSymbols(targets);
        return;
    }
    // The operation stays recorded while the prompt is open, so a connection or epoch
    // change still finds it and closes the prompt.
    auto* box = new QMessageBox(QMessageBox::Question, QStringLiteral("Stop algo"),
                                QStringLiteral("Flatten all? %1").arg(targets.join(QStringLiteral(", "))),
                                QMessageBox::Yes | QMessageBox::No, this);
    box->setObjectName(QStringLiteral("paperFlattenPrompt"));
    box->setInformativeText(QStringLiteral("The algo's resting quotes are canceled. Yes closes every open "
                                           "paper position at market; No keeps them."));
    box->setDefaultButton(QMessageBox::No);
    box->setAttribute(Qt::WA_DeleteOnClose);
    m_flattenPrompt = box;
    connect(box, &QMessageBox::finished, this, [this, box, op, targets](int result) {
        if (m_flattenPrompt == box) m_flattenPrompt = nullptr;
        const bool current = m_stopOperation && m_stopOperation->commandId == op.commandId && stopOperationCurrent(op);
        if (current) m_stopOperation.reset();
        if (result != QMessageBox::Yes || !current) return;
        flattenSymbols(targets);
    });
    box->open();
}

void PaperTradingDock::flattenSymbols(const QStringList& symbols) {
    for (const auto& symbol : symbols)
        sendManualCommand(trading::TradeAction::Flatten, trading::OrderSide::Unknown, trading::OrderType::Market,
                          false, 0.0, symbol);
}

void PaperTradingDock::onTradingSnapshot(const trading::TradingSnapshot& snapshot) {
    if (m_stopOperation && snapshot.epoch != m_stopOperation->epoch) cancelStopOperation();
    const bool stopAcknowledged = m_stopOperation && !m_stopOperation->acknowledged
        && snapshot.reason == "algo_command"
        && snapshot.commandId == m_stopOperation->commandId.toStdString()
        && m_stopOperation->generation == m_connectionGeneration;
    if (m_account.replace(snapshot)) {
        // A new server session: order ids restart, so nothing shown before can be matched.
        clearOrderHistory();
    } else {
        dropOrderRowsNotIn(snapshot);
    }
    for (const auto& order : snapshot.openOrders) onOrderUpdated(order);
    if (!m_symbol.isEmpty()) {
        if (const auto position = m_account.positionFor(m_symbol.toStdString())) onPositionUpdated(*position);
        else if (m_account.known()) showFlatPosition();
    }
    applyAlgoSnapshot(snapshot);
    refreshManualReadiness();
    refreshEmptyStates();
    if (stopAcknowledged) onStopAcknowledged(snapshot);
}

void PaperTradingDock::clearOrderHistory() {
    if (m_orderLog) m_orderLog->setRowCount(0);
    refreshEmptyStates();
    m_orderIdToRow.clear();
    if (m_pnlCurve) m_pnlCurve->clear();
    m_algoFillCount = 0;
    m_algoCumPnl = 0.0;
    m_countedAlgoFillIds.clear();
    if (m_algoFillCountLabel) m_algoFillCountLabel->setText(QStringLiteral("Fills: 0"));
    if (m_algoPnlLabel) {
        m_algoPnlLabel->setStyleSheet(QStringLiteral("QLabel { color: #aaa; }"));
        m_algoPnlLabel->setText(QStringLiteral("PnL: $0.00"));
    }
}

// Rows still shown as working that the server no longer holds were filled or canceled
// while this client was not listening; the snapshot cannot say which, so they go.
void PaperTradingDock::dropOrderRowsNotIn(const trading::TradingSnapshot& snapshot) {
    if (!m_orderLog) return;
    QSet<QString> open;
    for (const auto& order : snapshot.openOrders) open.insert(QString::fromStdString(order.orderId));
    bool removed = false;
    for (int row = m_orderLog->rowCount() - 1; row >= 0; --row) {
        const auto* id = m_orderLog->item(row, 0);
        const auto* status = m_orderLog->item(row, 5);
        if (!id || !status || open.contains(id->text())) continue;
        if (!trading::isActiveOrderStatus(trading::orderStatusFromString(status->text().toStdString()))) continue;
        m_orderLog->removeRow(row);
        removed = true;
    }
    if (!removed) return;
    m_orderIdToRow.clear();
    for (int row = 0; row < m_orderLog->rowCount(); ++row)
        if (const auto* id = m_orderLog->item(row, 0)) m_orderIdToRow.insert(id->text(), row);
}

void PaperTradingDock::applyAlgoSnapshot(const trading::TradingSnapshot& snapshot) {
    const bool acknowledges = !m_pendingAlgoCommandId.isEmpty() && snapshot.reason == "algo_command"
        && snapshot.commandId == m_pendingAlgoCommandId.toStdString();
    // A command in flight waits for its own acknowledgement (or the timeout).
    if (!m_pendingAlgoAction.isEmpty() && !acknowledges) return;
    const bool startAcknowledged = acknowledges && m_pendingAlgoAction == QStringLiteral("start");
    if (m_algoCommandTimer) m_algoCommandTimer->stop();
    m_pendingAlgoAction.clear();
    m_pendingAlgoCommandId.clear();
    refreshAlgoView(startAcknowledged ? QStringLiteral("The server did not start the algo") : QString());
}

void PaperTradingDock::sendManualCommand(trading::TradeAction action,
                                         trading::OrderSide side,
                                         trading::OrderType orderType,
                                         bool hasPrice,
                                         double price,
                                         const QString& symbolOverride) {
    const QString symbol = symbolOverride.isEmpty() ? m_symbol : symbolOverride;
    if (!m_dataSource || !m_streamAvailable || symbol.isEmpty()) {
        return;
    }
    if (hasPrice && (!std::isfinite(price) || price <= 0.0 || !m_limitPriceSpin)) return;
    trading::TradeCommand cmd;
    cmd.commandId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    cmd.action = action;
    cmd.symbol = symbol.toStdString();
    cmd.side = side;
    cmd.orderType = orderType;
    cmd.qty = m_manualQtySpin ? m_manualQtySpin->value() : 0.01;
    cmd.timestamp = QDateTime::currentMSecsSinceEpoch();
    if (hasPrice) {
        cmd.hasPrice = true;
        cmd.price = roundedDisplayedPrice(price, m_limitPriceSpin->decimals());
    }
    m_dataSource->sendTradeCommand(cmd);
}

void PaperTradingDock::refreshMarketHealth() {
    if (!isVisible() || window()->isMinimized()) return;
    if (!m_marketHealth) {
        m_marketHealthLabel->setToolTip({});
        m_marketHealthLabel->setText(m_streamAvailable ? "Waiting for book" : "Unavailable");
        return;
    }
    const auto health = m_marketHealth->snapshot(m_symbol);
    m_marketHealthLabel->setText(health.compact());
    m_marketHealthLabel->setToolTip(health.reason + "\nMarket data state; account and algorithm confirmations are independent.");
}
