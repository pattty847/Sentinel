#include "WatchlistDock.hpp"
#include "../config/TooltipHelp.hpp"
#include "TableChrome.hpp"
#include "EmptyState.hpp"
#include "../themes/ThemePalette.hpp"
#include <QPainter>

#include <QBrush>
#include <QEvent>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QLabel>
#include <QRegularExpression>
#include <QSettings>
#include <QScrollBar>
#include <QTimer>
#include <QVBoxLayout>
#include <functional>

namespace {
const QRegularExpression kCryptoPair(QStringLiteral("^[A-Z0-9]{2,20}-[A-Z0-9]{2,20}$"));
const QString kSettingsGroup = QStringLiteral("watchRail");

// One line that elides; text() keeps the whole message (also the tooltip).
class ElidedLabel final : public QLabel {
public:
    using QLabel::QLabel;
    QSize minimumSizeHint() const override { return {0, QLabel::minimumSizeHint().height()}; }
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setPen(palette().color(QPalette::WindowText));
        const QRect area = contentsRect();
        painter.drawText(area, Qt::AlignLeft | Qt::AlignVCenter,
                         fontMetrics().elidedText(text(), Qt::ElideRight, area.width()));
    }
};

class WatchTreeView final : public QTreeView {
public:
    using QTreeView::QTreeView;
    std::function<void(const QModelIndex&)> keyboardActivate;
protected:
    void drawRow(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override {
        QTreeView::drawRow(painter, option, index);
        if (index.siblingAtColumn(0).data(WatchlistDock::ActiveRole).toBool())
            painter->fillRect(QRect(option.rect.left(), option.rect.top(), 2, option.rect.height()), theme::accent());
    }
    void keyPressEvent(QKeyEvent* event) override {
        if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter ||
             event->key() == Qt::Key_Space) && currentIndex().isValid()) {
            if (keyboardActivate) keyboardActivate(currentIndex());
            event->accept();
            return;
        }
        QTreeView::keyPressEvent(event);
    }
};
}

WatchlistDock::WatchlistDock(QWidget* parent)
    : DockablePanel("WatchlistDock", "Watchlist", parent)
    , m_tree(new WatchTreeView(m_contentWidget))
    , m_model(new QStandardItemModel(this)) {
    connect(&TooltipHelp::instance(), &TooltipHelp::changed, this, &WatchlistDock::refreshRowState);
    initPresets();
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
    settings.beginGroup(kSettingsGroup);
    for (const QString& value : settings.value("pinnedSymbols").toStringList()) {
        const QString symbol = value.trimmed().toUpper();
        if (kCryptoPair.match(symbol).hasMatch() && !m_pinned.contains(symbol) && m_pinned.size() < 30)
            m_pinned.append(symbol);
    }
    const QString savedPreset = settings.value("preset", "Crypto").toString();
    settings.endGroup();

    buildUi();
    int index = m_presetCombo->findText(savedPreset);
    if (index < 0) index = 0;
    m_presetCombo->setCurrentIndex(index);
    loadPreset(index);
}

QVector<QPair<QString, QString>> WatchlistDock::cryptoPresets() {
    return {{"BTC-USD", "Bitcoin"}, {"ETH-USD", "Ethereum"}, {"SOL-USD", "Solana"},
            {"DOGE-USD", "Dogecoin"}, {"PEPE-USD", "Pepe"}, {"AVAX-USD", "Avalanche"},
            {"FARTCOIN-USD", "Fartcoin"}};
}

void WatchlistDock::initPresets() {
    auto make = [](const QString& name, AssetType type,
                   QVector<QPair<QString, QString>> symbols) -> WatchlistPreset {
        return {name, type, std::move(symbols)};
    };
    m_presets = {
        // Navigation suggestions from configured/captured products. They are not a recording catalog.
        make("Crypto", AssetType::Crypto, cryptoPresets()),
        make("Pinned", AssetType::Crypto, {}),
        make("Major Indices", AssetType::Stock, {
            {"SPY", "S&P 500 ETF"}, {"QQQ", "NASDAQ 100 ETF"}, {"DIA", "Dow Jones ETF"},
            {"IWM", "Russell 2000 ETF"}, {"MDY", "S&P MidCap 400 ETF"},
            {"VTI", "Total Stock Market ETF"}, {"VEA", "Developed Markets ETF"},
            {"VWO", "Emerging Markets ETF"}, {"EFA", "iShares MSCI EAFE ETF"},
            {"EEM", "iShares MSCI EM ETF"},
        }),
        make("XL Sectors", AssetType::Stock, {
            {"XLK", "Technology"}, {"XLF", "Financials"}, {"XLV", "Health Care"},
            {"XLY", "Consumer Discretionary"}, {"XLP", "Consumer Staples"},
            {"XLE", "Energy"}, {"XLI", "Industrials"}, {"XLB", "Materials"},
            {"XLRE", "Real Estate"}, {"XLU", "Utilities"}, {"XLC", "Communication Services"},
        }),
        make("Commodities", AssetType::Stock, {
            {"GLD", "Gold ETF"}, {"SLV", "Silver ETF"}, {"USO", "US Oil Fund"},
            {"UNG", "Natural Gas ETF"}, {"CORN", "Corn ETF"}, {"WEAT", "Wheat ETF"},
            {"SOYB", "Soybeans ETF"}, {"CPER", "Copper ETF"}, {"PALL", "Palladium ETF"},
            {"PPLT", "Platinum ETF"}, {"DBA", "Agri Commodity ETF"},
            {"DJP", "Bloomberg Commodity"},
        }),
        make("Top Stocks", AssetType::Stock, {
            {"AAPL", "Apple"}, {"NVDA", "NVIDIA"}, {"MSFT", "Microsoft"},
            {"AMZN", "Amazon"}, {"GOOGL", "Alphabet"}, {"META", "Meta Platforms"},
            {"TSLA", "Tesla"}, {"AVGO", "Broadcom"}, {"JPM", "JPMorgan Chase"},
            {"V", "Visa"}, {"UNH", "UnitedHealth"}, {"LLY", "Eli Lilly"},
            {"XOM", "ExxonMobil"}, {"JNJ", "Johnson & Johnson"}, {"WMT", "Walmart"},
            {"MA", "Mastercard"}, {"PG", "Procter & Gamble"}, {"HD", "Home Depot"},
            {"COST", "Costco"}, {"ORCL", "Oracle"},
        }),
        make("Fixed Income", AssetType::Stock, {
            {"TLT", "20yr Treasury ETF"}, {"IEF", "7-10yr Treasury ETF"},
            {"SHY", "1-3yr Treasury ETF"}, {"BND", "Vanguard Bond ETF"},
            {"AGG", "US Agg Bond ETF"}, {"HYG", "High Yield Corp ETF"},
            {"LQD", "Invest Grade Corp ETF"}, {"TIP", "TIPS ETF"},
            {"MBB", "Mortgage-Backed ETF"}, {"VCSH", "Short-Term Corp ETF"},
            {"VCIT", "Interm-Term Corp ETF"},
        }),
    };
}

void WatchlistDock::buildUi() {
    auto* layout = new QVBoxLayout(m_contentWidget);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->setSpacing(4);

    auto* top = new QHBoxLayout;
    top->setSpacing(4);
    m_presetCombo = new QComboBox(m_contentWidget);
    m_presetCombo->setObjectName("watchPreset");
    for (const auto& preset : m_presets) m_presetCombo->addItem(preset.name);
    m_presetCombo->setToolTip("Choose a crypto or equity watchlist");
    top->addWidget(m_presetCombo, 1);
    m_pinButton = new QToolButton(m_contentWidget);
    m_pinButton->setObjectName("watchPin");
    m_pinButton->setText("Pin");
    m_pinButton->setToolTip("Pin the selected crypto pair");
    m_pinButton->setEnabled(false);
    top->addWidget(m_pinButton);
    layout->addLayout(top);

    auto* addRow = new QHBoxLayout;
    addRow->setSpacing(4);
    m_symbolEdit = new QLineEdit(m_contentWidget);
    m_symbolEdit->setObjectName("watchSymbolEntry");
    m_symbolEdit->setPlaceholderText("Add pair, e.g. BTC-USD");
    m_symbolEdit->setToolTip("Pin a crypto pair. Availability is checked when selected.");
    addRow->addWidget(m_symbolEdit, 1);
    m_addButton = new QToolButton(m_contentWidget);
    m_addButton->setObjectName("watchAdd");
    m_addButton->setText("+");
    m_addButton->setToolTip("Add pair to Pinned");
    const QString actionStyle = QStringLiteral(
        "QToolButton { background:%1; color:%2; border:1px solid %3; border-radius:3px; padding:3px 8px; }"
        "QToolButton:hover { border-color:%4; }"
        "QToolButton:pressed { background:%5; }"
        "QToolButton:disabled { color:%6; border-color:%3; }")
        .arg(theme::raised().name(), theme::text().name(), theme::line().name(),
             theme::accent().name(), theme::sel().name(), theme::textOff().name());
    m_pinButton->setStyleSheet(actionStyle);
    m_addButton->setStyleSheet(actionStyle);
    addRow->addWidget(m_addButton);
    layout->addLayout(addRow);

    m_model->setHorizontalHeaderLabels({"Symbol", "Name"});
    m_tree->setObjectName("watchRows");
    m_tree->setProperty("toolTipBesideRow", true);
    m_tree->setMouseTracking(true);
    m_tree->setModel(m_model);
    m_tree->setRootIsDecorated(false);
    m_tree->setUniformRowHeights(true);
    m_tree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_tree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_tree->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_tree->setAlternatingRowColors(false);
    m_tree->setStyleSheet(QStringLiteral(
        "QTreeView { background:%1; alternate-background-color:%2; color:#e0e0e0; }"
        "QTreeView::item { height:22px; }"
        "QTreeView::item:hover { background:%3; }"
        "QTreeView::item:selected { background:#3a4652; color:#fff; }"
        "QHeaderView::section { background:%2; color:#aaa; border:none; padding:3px; }")
            .arg(theme::surface().name(), theme::raised().name(), theme::hover().name()));
    tableChrome::header(m_tree->header());
    m_tree->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_tree->header()->setStretchLastSection(true);
    layout->addWidget(m_tree, 1);

    m_empty = new EmptyState(m_tree, QStringLiteral("No pinned pairs · add one above"));

    // The footer speaks only for a problem (refusal, unavailable pair, bad entry): chart state
    // and switching live in the status bar, so a healthy rail has no footer at all.
    m_status = new ElidedLabel(m_contentWidget);
    m_status->setObjectName("watchStatus");
    m_status->setWordWrap(false);
    m_status->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_status->setStyleSheet(QStringLiteral("color:%1;").arg(theme::warn().name()));
    m_status->hide();
    layout->addWidget(m_status);

    connect(m_presetCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &WatchlistDock::onPresetChanged);
    connect(m_tree, &QTreeView::clicked, this, &WatchlistDock::onRowActivated);
    static_cast<WatchTreeView*>(m_tree)->keyboardActivate = [this](const QModelIndex& index) {
        onRowActivated(index);
    };
    connect(m_tree->selectionModel(), &QItemSelectionModel::currentChanged,
            this, [this] { updatePinButton(); });
    connect(m_addButton, &QToolButton::clicked, this, &WatchlistDock::addPinnedSymbol);
    connect(m_symbolEdit, &QLineEdit::returnPressed, this, &WatchlistDock::addPinnedSymbol);
    connect(m_pinButton, &QToolButton::clicked, this, &WatchlistDock::toggleSelectedPin);
}

void WatchlistDock::changeEvent(QEvent* event) {
    DockablePanel::changeEvent(event);
    if (event->type() != QEvent::ApplicationFontChange && event->type() != QEvent::FontChange) return;
    if (m_fontRefreshPending) return;
    m_fontRefreshPending = true;
    QTimer::singleShot(0, this, [this] {
        m_fontRefreshPending = false;
        if (!m_tree) return;
        const int horizontalScroll = m_tree->horizontalScrollBar()->value();
        const int verticalScroll = m_tree->verticalScrollBar()->value();
        m_tree->header()->resizeSections(QHeaderView::ResizeToContents);
        m_tree->horizontalScrollBar()->setValue(horizontalScroll);
        m_tree->verticalScrollBar()->setValue(verticalScroll);
    });
}

void WatchlistDock::loadPreset(int index) {
    if (index < 0 || index >= m_presets.size()) return;
    const QString selected = selectedSymbol();
    m_model->removeRows(0, m_model->rowCount());
    const auto& preset = m_presets[index];
    QVector<QPair<QString, QString>> symbols = preset.symbols;
    if (index == 1) {
        for (const QString& symbol : m_pinned) symbols.append({symbol, {}});
    }
    const QString asset = preset.assetType == AssetType::Crypto ? "crypto" : "stock";
    for (const auto& entry : symbols) {
        auto* ticker = new QStandardItem(entry.first);
        ticker->setData(entry.first, TickerRole);
        ticker->setData(asset, AssetTypeRole);
        auto* name = new QStandardItem(entry.second);
        name->setForeground(QBrush(QColor("#aaa")));
        if (m_model->rowCount() % 2) {
            // Composite the hover fill at half opacity over the surface; the full fill remains the hover cue.
            const auto base = theme::surface();
            const auto hover = theme::hover();
            const QColor stripe((base.red() + hover.red() + 1) / 2,
                                (base.green() + hover.green() + 1) / 2,
                                (base.blue() + hover.blue() + 1) / 2);
            ticker->setBackground(stripe);
            name->setBackground(stripe);
        }
        m_model->appendRow({ticker, name});
        if (entry.first == selected) m_tree->setCurrentIndex(m_model->index(m_model->rowCount() - 1, 0));
    }
    refreshRowState();
    updatePinButton();
}

void WatchlistDock::onPresetChanged(int index) {
    loadPreset(index);
    savePreferences();
}

QString WatchlistDock::selectedSymbol() const {
    const QModelIndex index = m_tree->currentIndex();
    return index.isValid() ? m_model->index(index.row(), 0).data(TickerRole).toString() : QString();
}

void WatchlistDock::onRowActivated(const QModelIndex& index) {
    if (!index.isValid()) return;
    const QModelIndex symbolIndex = m_model->index(index.row(), 0);
    const QString symbol = symbolIndex.data(TickerRole).toString();
    const QString asset = symbolIndex.data(AssetTypeRole).toString();
    if (symbol.isEmpty() || asset.isEmpty()) return;
    if (asset == "crypto") {
        if (m_catalogAuthoritative && !m_supported.contains(symbol)) {
            showProblem(QStringLiteral("%1 is unavailable in the current market catalog").arg(symbol));
            return;
        }
        if (symbol == m_pendingSymbol) return;
        m_pendingSymbol = symbol;
        m_refusedSymbol.clear();
        m_refusalReason.clear();
        refreshRowState();
    } else {
        refreshFooter();
    }
    emit symbolSelected(symbol, asset);
}

void WatchlistDock::setChartSwitchState(const QString& activeSymbol, const QString& pendingSymbol,
                                        const QString& refusedSymbol, const QString& refusalReason) {
    m_activeSymbol = activeSymbol.trimmed().toUpper();
    m_pendingSymbol = pendingSymbol.trimmed().toUpper();
    m_refusedSymbol = refusedSymbol.trimmed().toUpper();
    m_refusalReason = refusalReason;
    refreshRowState();
}

void WatchlistDock::setCryptoAvailability(const QStringList& supportedSymbols, bool authoritative,
                                          const QString& /*source*/) {
    m_catalogAuthoritative = authoritative;
    m_supported.clear();
    if (authoritative) {
        for (const QString& symbol : supportedSymbols) m_supported.insert(symbol.trimmed().toUpper());
    }
    refreshRowState();
}

void WatchlistDock::refreshRowState() {
    const bool isCrypto = m_presetCombo->currentIndex() < 2;
    for (int row = 0; row < m_model->rowCount(); ++row) {
        auto* item = m_model->item(row, 0);
        const QString symbol = item->data(TickerRole).toString();
        const bool unavailable = isCrypto && m_catalogAuthoritative && !m_supported.contains(symbol);
        const bool active = (isCrypto ? symbol : "EQ:" + symbol) == m_activeSymbol;
        const bool pending = isCrypto && symbol == m_pendingSymbol;
        const bool refused = isCrypto && symbol == m_refusedSymbol;
        const QString marker = pending ? QStringLiteral("… ") : refused ? QStringLiteral("! ")
                               : QString();
        item->setText(marker + symbol);
        item->setData(active, ActiveRole);
        for (int column = 0; column < m_model->columnCount(); ++column) {
            auto* cell = m_model->item(row, column);
            QFont font; // Resolve family and size from the view, including later font changes.
            font.setWeight(active ? QFont::Medium : QFont::Normal);
            cell->setFont(font);
            if (column > 0) cell->setForeground(active ? theme::text() : theme::text3());
        }
        item->setForeground(QBrush(QColor(pending ? "#e6c07b" : refused ? "#ef8178"
                                         : active ? theme::text().name() : unavailable ? "#777" : "#e0e0e0")));
        // Markers already identify the state; a refusal reason is live data, not help.
        const QString shortTip = !pending && refused ? m_refusalReason : QString();
        item->setToolTip(TooltipHelp::instance().text(shortTip, pending ? QStringLiteral("Waiting for chart confirmation")
                          : refused ? m_refusalReason
                          : unavailable ? QStringLiteral("Not in the current market catalog")
                          : active ? QString()
                          : isCrypto ? QStringLiteral("Availability unverified until selected") : QString()));
    }
    refreshFooter();
}

// Entry warnings are transient: any later successful action returns the footer to the one
// lasting problem, a subscription refusal, or hides it.
void WatchlistDock::refreshFooter() {
    if (!m_refusedSymbol.isEmpty())
        showProblem(m_refusalReason.isEmpty() ? QStringLiteral("%1 unavailable").arg(m_refusedSymbol) : m_refusalReason);
    else
        clearProblem();
}

void WatchlistDock::clearProblem() {
    m_status->clear();
    m_status->setToolTip(QString());
    m_status->hide();
}

void WatchlistDock::showProblem(const QString& message) {
    m_status->setText(QStringLiteral("! ") + message);
    m_status->setToolTip(message);
    m_status->show();
}

void WatchlistDock::updatePinButton() {
    const QString symbol = selectedSymbol();
    const bool crypto = m_presetCombo->currentIndex() < 2;
    m_pinButton->setEnabled(crypto && !symbol.isEmpty());
    const bool pinned = m_pinned.contains(symbol);
    m_pinButton->setText(pinned ? QStringLiteral("Unpin") : QStringLiteral("Pin"));
    m_pinButton->setToolTip(pinned ? QStringLiteral("Remove selected pair from Pinned")
                                : QStringLiteral("Pin selected pair"));
}

void WatchlistDock::addPinnedSymbol() {
    const QString symbol = m_symbolEdit->text().trimmed().toUpper();
    if (!kCryptoPair.match(symbol).hasMatch()) {
        showProblem(QStringLiteral("Enter a pair such as BTC-USD"));
        return;
    }
    if (!m_pinned.contains(symbol)) {
        if (m_pinned.size() >= 30) {
            showProblem(QStringLiteral("Pinned list is full (30 pairs)"));
            return;
        }
        m_pinned.append(symbol);
        savePreferences();
    }
    m_symbolEdit->clear();
    m_presetCombo->setCurrentIndex(1);
    loadPreset(1);
    for (int row = 0; row < m_model->rowCount(); ++row) {
        if (m_model->index(row, 0).data(TickerRole).toString() == symbol) {
            m_tree->setCurrentIndex(m_model->index(row, 0));
            break;
        }
    }
    updatePinButton();
}

void WatchlistDock::toggleSelectedPin() {
    const QString symbol = selectedSymbol();
    if (symbol.isEmpty() || m_presetCombo->currentIndex() >= 2) return;
    if (m_pinned.contains(symbol)) {
        m_pinned.removeAll(symbol);
    } else if (m_pinned.size() < 30) {
        m_pinned.append(symbol);
    } else {
        showProblem(QStringLiteral("Pinned list is full (30 pairs)"));
        return;
    }
    savePreferences();
    refreshFooter();
    if (m_presetCombo->currentIndex() == 1) loadPreset(1);
    else updatePinButton();
}

void WatchlistDock::savePreferences() {
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
    settings.beginGroup(kSettingsGroup);
    settings.setValue("pinnedSymbols", m_pinned);
    settings.setValue("preset", m_presetCombo->currentText());
    settings.endGroup();
}
