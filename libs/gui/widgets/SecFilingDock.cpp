#include "SecFilingDock.hpp"
#include "EmptyState.hpp"
#include "SecContact.hpp"
#include "SecFinancialOverview.hpp"
#include "SecUi.hpp"
#include "TableChrome.hpp"
#include <QCheckBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QScrollArea>
#include <QSplitter>
#include <QStackedWidget>
#include <QVBoxLayout>

namespace {
// An unbroken row of three intrinsic button widths must not force the dock
// wider. Measure the current font and put the secondary actions below when needed.
class ReportActions final : public QWidget {
public:
    ReportActions(QPushButton* filings, QPushButton* insiders, QPushButton* financials) : m_primary(filings) {
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        m_secondary->setSpacing(4);
        m_secondary->addWidget(insiders);
        m_secondary->addWidget(financials);
        m_layout->setContentsMargins(0, 0, 0, 0);
        m_layout->setSpacing(4);
        m_layout->setSizeConstraint(QLayout::SetNoConstraint);
        m_layout->addWidget(filings, 1);
        m_layout->addLayout(m_secondary, 2);
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        const auto needed = m_primary->minimumSizeHint().width() + m_secondary->minimumSize().width()
                            + m_layout->spacing();
        const auto direction = width() < needed ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight;
        if (m_layout->direction() == direction) return;
        m_layout->setDirection(direction);
        updateGeometry();
    }

private:
    QPushButton* m_primary;
    QHBoxLayout* m_secondary = new QHBoxLayout;
    QBoxLayout* m_layout = new QBoxLayout(QBoxLayout::TopToBottom, this);
};

using secUi::action;

QLabel* note(const QString& name) {
    auto* label = new QLabel;
    label->setObjectName(name);
    label->setWordWrap(true);
    label->setTextFormat(Qt::PlainText);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    label->setStyleSheet(theme::themed("color:@text2;"));
    return label;
}
}

SecFilingDock::SecFilingDock(QWidget* parent, ResearchProcess* runner)
    : DockablePanel("SecFilingDock", "SEC Filing Viewer", parent)
    , m_apiClient(new SecApiClient(this, runner))
    , m_filingsModel(new QStandardItemModel(this))
    , m_transactionsModel(new QStandardItemModel(this)) {
    buildUi();
    connect(m_apiClient, &SecApiClient::filingsReady, this, &SecFilingDock::displayFilings);
    connect(m_apiClient, &SecApiClient::transactionsReady, this, &SecFilingDock::displayTransactions);
    connect(m_apiClient, &SecApiClient::financialsReady, this, &SecFilingDock::displayFinancials);
    connect(m_apiClient, &SecApiClient::apiError, this, [this](const QString& error) {
        updateStatus(QStringLiteral("%1: %2").arg(m_apiClient->requestedTicker(), error), true);
    });
    connect(m_apiClient, &SecApiClient::statusUpdate, this, [this](const QString& message) {
        const auto source = m_apiClient->pending() ? m_apiClient->requestedTicker() + " · SEC EDGAR" : provenance();
        updateStatus(source + " · " + message);
    });
    connect(&SecContact::instance(), &SecContact::changed, this, [this] {
        refreshActions();
        if (!m_apiClient->retrievedAt().isValid()) updateEmptyHints();
    });
}

QSize SecFilingDock::minimumSizeHint() const { return QSize(340, 380); }

void SecFilingDock::buildUi() {
    auto* layout = new QVBoxLayout(m_contentWidget);
    layout->setContentsMargins(8, 6, 8, 6);
    m_pages = new QStackedWidget;
    layout->addWidget(m_pages);
    m_pages->addWidget(buildReports());
    m_pages->addWidget(buildContactEditor());
    updateStatus("AAPL · SEC EDGAR · Choose a report");
}

QWidget* SecFilingDock::buildReports() {
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(5);

    auto* fields = new QHBoxLayout;
    fields->addWidget(new QLabel("Ticker"));
    m_tickerInput = new QLineEdit("AAPL");
    m_tickerInput->setObjectName("secTicker");
    m_tickerInput->setAccessibleName("Equity ticker");
    m_tickerInput->setMinimumWidth(60);
    fields->addWidget(m_tickerInput, 1);
    fields->addWidget(new QLabel("Form"));
    m_formTypeCombo = new QComboBox;
    m_formTypeCombo->setObjectName("secFormType");
    m_formTypeCombo->setAccessibleName("Filing form");
    m_formTypeCombo->addItems({"10-K", "10-Q", "8-K", "Form 4", "All listed"});
    m_formTypeCombo->setToolTip("10-K covers 730 days, 10-Q covers 365 days and 8-K and Form 4 cover 90 days. "
                                "All listed searches all four over 730 days. Form 4 includes amendments.");
    fields->addWidget(m_formTypeCombo);
    layout->addLayout(fields);

    auto* access = new QHBoxLayout;
    m_tickerHint = new QLabel("Equity tickers only");
    m_tickerHint->setObjectName("secTickerHint");
    m_tickerHint->setStyleSheet(theme::themed("color:@text3;"));
    access->addWidget(m_tickerHint, 1);
    m_contact = action("Set SEC contact", "secContact");
    access->addWidget(m_contact);
    layout->addLayout(access);
    connect(m_contact, &QPushButton::clicked, this, &SecFilingDock::openContactEditor);

    m_fetchFilingsBtn = action("Fetch Filings", "secFetchFilings");
    m_fetchInsiderBtn = action("Fetch Insiders", "secFetchInsiders");
    m_fetchInsiderBtn->setToolTip("Fetch insider transactions from recent Forms 4 and 4/A.");
    m_fetchFinancialsBtn = action("Fetch Financials", "secFetchFinancials");
    layout->addWidget(new ReportActions(m_fetchFilingsBtn, m_fetchInsiderBtn, m_fetchFinancialsBtn));
    connect(m_tickerInput, &QLineEdit::textChanged, this, &SecFilingDock::tickerEdited);
    connect(m_formTypeCombo, &QComboBox::currentIndexChanged, this, [this] {
        if (m_report == Report::Filings) tickerEdited();
    });
    connect(m_fetchFilingsBtn, &QPushButton::clicked, this, &SecFilingDock::fetchFilings);
    connect(m_fetchInsiderBtn, &QPushButton::clicked, this, &SecFilingDock::fetchInsiderTransactions);
    connect(m_fetchFinancialsBtn, &QPushButton::clicked, this, &SecFilingDock::fetchFinancialSummary);
    connect(m_tickerInput, &QLineEdit::returnPressed, m_fetchFilingsBtn, &QPushButton::click);

    auto* tables = buildTables();
    layout->addWidget(tables, 1);
    m_statusLabel = note("secStatus");
    layout->addWidget(m_statusLabel);
    m_cancel = action("Cancel request", "secCancel");
    layout->addWidget(m_cancel, 0, Qt::AlignLeft);
    m_diagnostics = new secUi::Diagnostics(tables);
    layout->addWidget(m_diagnostics);
    connect(m_cancel, &QPushButton::clicked, this, [this] {
        m_apiClient->cancel();
        updateEmptyHints();
        updateStatus(m_apiClient->requestedTicker() + " · SEC EDGAR · Request cancelled");
    });
    return page;
}

QWidget* SecFilingDock::buildContactEditor() {
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* page = new QWidget;
    scroll->setWidget(page);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);
    auto* title = new QHBoxLayout;
    auto* heading = new QLabel("SEC contact");
    heading->setStyleSheet(theme::themed("font-weight:600;color:@text;"));
    title->addWidget(heading, 1);
    auto* back = action("Back", "secContactBack");
    title->addWidget(back);
    layout->addLayout(title);
    m_contactHint = note("secContactHint");
    layout->addWidget(m_contactHint);

    m_contactFields = new QWidget;
    layout->addWidget(m_contactFields);
    auto* inputs = new QVBoxLayout(m_contactFields);
    inputs->setContentsMargins(0, 0, 0, 0);
    auto field = [inputs](const QString& label, const QString& name) {
        auto* caption = new QLabel(label);
        auto* edit = new QLineEdit;
        caption->setBuddy(edit);
        edit->setObjectName(name);
        edit->setAccessibleName(label);
        edit->setInputMethodHints(Qt::ImhNoPredictiveText | Qt::ImhSensitiveData);
        inputs->addSpacing(3);
        inputs->addWidget(caption);
        inputs->addWidget(edit);
        return edit;
    };
    m_name = field("Name or organization", "secContactName");
    m_email = field("Contact email", "secContactEmail");
    m_remember = new QCheckBox("Remember on this device (plain text)");
    m_remember->setObjectName("secRememberContact");
    layout->addWidget(m_remember);
    m_validation = note("secContactValidation");
    m_validation->setStyleSheet(QStringLiteral("color:%1;").arg(theme::error().name()));
    layout->addWidget(m_validation);

    auto* actions = new QHBoxLayout;
    m_apply = action("Use contact", "secApplyContact");
    m_forget = action("Forget contact", "secForgetContact");
    actions->addWidget(m_apply);
    actions->addWidget(m_forget);
    actions->addStretch();
    layout->addLayout(actions);
    layout->addStretch();
    connect(back, &QPushButton::clicked, this, &SecFilingDock::closeContactEditor);
    connect(m_name, &QLineEdit::returnPressed, m_email, [this] { m_email->setFocus(); });
    connect(m_email, &QLineEdit::returnPressed, m_apply, &QPushButton::click);
    connect(m_apply, &QPushButton::clicked, this, [this] {
        const auto error = SecContact::instance().apply(m_name->text(), m_email->text(), m_remember->isChecked());
        if (error.isEmpty()) closeContactEditor();
        else m_validation->setText(error);
    });
    connect(m_forget, &QPushButton::clicked, this, [this] {
        const auto error = SecContact::instance().forget();
        if (error.isEmpty()) closeContactEditor();
        else m_validation->setText(error);
    });
    return scroll;
}

void SecFilingDock::openContactEditor() {
    using Source = SecContact::Source;
    const auto contact = SecContact::instance().current();
    const bool managed = contact.source == Source::Environment;
    const bool invalidEnv = contact.invalidEnvironment;
    QString hint = "Sentinel sends your name and email to the SEC in the User-Agent header for reports "
                   "and stock chart insider data.";
    if (managed) hint += " This contact comes from SEC_API_USER_AGENT. Change it outside Sentinel and restart.";
    else if (invalidEnv) hint += " SEC_API_USER_AGENT is invalid. Enter a session contact or correct it and restart.";
    else if (contact.source == Source::Saved) hint += " Uncheck Remember and apply to remove the saved copy.";
    else hint += " Leave Remember off to use it for this session only.";
    m_contactHint->setText(hint);
    m_contactFields->setVisible(!managed);
    m_apply->setVisible(!managed);
    m_remember->setVisible(!managed && !invalidEnv);
    m_remember->setChecked(contact.source == Source::Saved);
    m_forget->setVisible(contact.stored || contact.source == Source::Session);
    m_forget->setText(managed ? "Forget local contact" : "Forget contact");
    if (!managed && contact.ready()) {
        const auto split = contact.userAgent.lastIndexOf(' ');
        m_name->setText(contact.userAgent.left(split));
        m_email->setText(contact.userAgent.mid(split + 1));
    }
    m_validation->clear();
    m_pages->setCurrentIndex(1);
    if (!managed) m_name->setFocus();
}

void SecFilingDock::closeContactEditor() {
    // Discard the editor's undo history too, including after Forget contact.
    m_name->setText({});
    m_email->setText({});
    m_validation->clear();
    m_pages->setCurrentIndex(0);
    refreshActions();
    if (!m_apiClient->pending() && !m_apiClient->retrievedAt().isValid() && m_apiClient->diagnostics().isEmpty())
        updateStatus(m_tickerInput->text().trimmed().toUpper() + " · SEC EDGAR · Choose a report");
    m_contact->setFocus();
}

void SecFilingDock::refreshActions() {
    using Source = SecContact::Source;
    const auto contact = SecContact::instance().current();
    switch (contact.source) {
    case Source::Saved: m_contact->setText("Contact · Saved"); break;
    case Source::Session: m_contact->setText("Contact · Session"); break;
    case Source::Environment: m_contact->setText("Contact · System"); break;
    case Source::Missing: m_contact->setText("Set SEC contact"); break;
    case Source::InvalidEnvironment:
    case Source::InvalidSaved: m_contact->setText("Check SEC contact"); break;
    }
    if (m_contact->property("required").toBool() != !contact.ready()) {
        m_contact->setProperty("required", !contact.ready());
        m_contact->setStyleSheet(m_contact->styleSheet());
    }
    m_contact->setToolTip(contact.source == Source::Environment
        ? "SEC requests use SEC_API_USER_AGENT from the launch environment."
        : "Manage the identifying name and email included with SEC requests.");
    const bool supported = ResearchProcess::isEquityTicker(m_tickerInput->text());
    for (auto* button : {m_fetchFilingsBtn, m_fetchInsiderBtn, m_fetchFinancialsBtn})
        button->setEnabled(supported && contact.ready() && !m_apiClient->pending());
}

QWidget* SecFilingDock::buildTables() {
    auto* splitter = new QSplitter(Qt::Vertical);
    auto section = [splitter](const QString& title, QWidget* body) {
        auto* box = new QWidget(splitter);
        auto* column = new QVBoxLayout(box);
        column->setContentsMargins(0, 4, 0, 0);
        column->setSpacing(4);
        auto* label = new QLabel(title, box);
        label->setStyleSheet(QStringLiteral("color:%1;").arg(theme::text2().name()));
        column->addWidget(label);
        body->setParent(box);
        column->addWidget(body, 1);
        splitter->addWidget(box);
    };
    m_filingsTable = new QTableView;
    m_filingsModel->setHorizontalHeaderLabels({"Date", "Form Type", "Description"});
    m_filingsTable->setObjectName("secFilings");
    m_filingsTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_filingsTable->setModel(m_filingsModel);
    tableChrome::apply(m_filingsTable);
    m_filingsTable->horizontalHeader()->setStretchLastSection(true);
    section("Filings", m_filingsTable);
    m_transactionsTable = new QTableView;
    m_transactionsModel->setHorizontalHeaderLabels({"Date", "Insider", "Transaction", "Shares", "Price"});
    tableChrome::align(m_transactionsModel, 3, true);
    tableChrome::align(m_transactionsModel, 4, true);
    m_transactionsTable->setObjectName("secTransactions");
    m_transactionsTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_transactionsTable->setModel(m_transactionsModel);
    tableChrome::apply(m_transactionsTable);
    m_transactionsTable->horizontalHeader()->setStretchLastSection(true);
    section("Insider transactions", m_transactionsTable);
    m_financialsDisplay = new QTextEdit;
    m_financialsDisplay->setObjectName("secFinancials");
    m_financialsDisplay->setReadOnly(true);
    m_financialPages = new QStackedWidget;
    m_financialPages->addWidget(m_financialsDisplay);
    section("Financial summary", m_financialPages);
    for (auto* table : {m_filingsTable, m_transactionsTable}) fitEmptyColumns(table);
    // Give each note the full viewport width. Constraining a wrapped label to
    // its centre size hint can need two lines even when one would fit.
    auto emptyNote = [](QTableView* table) {
        auto* state = new EmptyState(table, {});
        state->layout()->setAlignment(Qt::AlignVCenter);
        state->layout()->setContentsMargins(4, 1, 4, 1);
        return state;
    };
    m_filingsEmpty = emptyNote(m_filingsTable);
    m_transactionsEmpty = emptyNote(m_transactionsTable);
    updateEmptyHints();

    splitter->setStretchFactor(0, 1);
    splitter->setStretchFactor(1, 1);
    splitter->setStretchFactor(2, 1);
    return splitter;
}

bool SecFilingDock::beginRequest(Report report) {
    if (m_tickerInput->text().trimmed().isEmpty()) {
        updateStatus("Enter a ticker", true);
        return false;
    }
    if (!SecContact::instance().current().ready()) {
        openContactEditor();
        return false;
    }
    clearResults();
    m_report = report;
    return true;
}

void SecFilingDock::fetchFilings() {
    if (!beginRequest(Report::Filings)) return;
    const auto form = m_formTypeCombo->currentText();
    m_apiClient->fetchFilings(m_tickerInput->text(), form == "All listed" ? QString{} : form);
}

void SecFilingDock::fetchInsiderTransactions() {
    if (beginRequest(Report::Transactions)) m_apiClient->fetchInsiderTransactions(m_tickerInput->text());
}

void SecFilingDock::fetchFinancialSummary() {
    if (beginRequest(Report::Financials)) m_apiClient->fetchFinancialSummary(m_tickerInput->text());
}

void SecFilingDock::displayFilings(const QList<SecApiClient::Filing>& filings) {
    m_filingsModel->clear();
    if (filings.isEmpty()) m_filingsEmpty->setText("No matching filings returned");
    m_filingsModel->setHorizontalHeaderLabels({"Date", "Form Type", "Description"});

    for (const auto& filing : filings) {
        QList<QStandardItem*> row;
        row << new QStandardItem(filing.date);
        row << new QStandardItem(filing.formType);
        row << new QStandardItem(filing.description);
        for (auto* item : row) item->setEditable(false);
        m_filingsModel->appendRow(row);
    }
    m_filingsTable->resizeColumnsToContents();
    fitEmptyColumns(m_filingsTable);
}

void SecFilingDock::displayTransactions(const QList<SecApiClient::Transaction>& transactions) {
    m_transactionsModel->clear();
    if (transactions.isEmpty()) m_transactionsEmpty->setText("No transactions returned");
    m_transactionsModel->setHorizontalHeaderLabels({"Date", "Insider", "Transaction", "Shares", "Price"});
    tableChrome::align(m_transactionsModel, 3, true);
    tableChrome::align(m_transactionsModel, 4, true);

    for (const auto& tx : transactions) {
        QList<QStandardItem*> row;
        row << new QStandardItem(tx.date);
        row << new QStandardItem(tx.insiderName);
        row << new QStandardItem(tx.transactionType);
        row << new QStandardItem(tx.shares ? QString::number(*tx.shares, 'g', 12) : QStringLiteral("Unknown"));
        row << new QStandardItem(tx.price ? QString::number(*tx.price, 'g', 12) : QStringLiteral("Unknown"));
        for (auto* item : row) item->setEditable(false);
        row[3]->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        row[4]->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        m_transactionsModel->appendRow(row);
    }
    m_transactionsTable->resizeColumnsToContents();
    fitEmptyColumns(m_transactionsTable);
}

void SecFilingDock::displayFinancials(const secFinancials::Report& report) {
    // Each fetch clears the other reports. Reuse their empty space for the
    // financials until the ticker changes or a new report is requested.
    m_filingsTable->parentWidget()->hide();
    m_transactionsTable->parentWidget()->hide();
    m_overview = new secFinancials::Overview(report);
    m_financialPages->addWidget(m_overview);
    m_financialPages->setCurrentWidget(m_overview);
}

void SecFilingDock::updateStatus(const QString& message, bool isError) {
    const bool needsContact = !isError && ResearchProcess::isEquityTicker(m_tickerInput->text())
        && !SecContact::instance().current().ready();
    const QString text = isError ? "× " + message : needsContact
        ? "Set your SEC contact to enable reports and insider data." : message;
    m_statusLabel->setText(text);
    m_statusLabel->setToolTip(m_apiClient->retrievedAt().isValid()
        ? "Retrieval time is when the report was assembled. Results can include cached SEC data." : "");
    m_statusLabel->setStyleSheet(QStringLiteral("color:%1;")
        .arg((isError ? theme::error() : needsContact ? theme::text2() : theme::text3()).name()));
    m_cancel->setVisible(m_apiClient->pending());
    if (isError || m_apiClient->pending()) updateEmptyHints();
    m_diagnostics->setDetails(m_apiClient->diagnostics());
    refreshActions();
}

void SecFilingDock::clearResults() {
    if (m_overview) {
        m_financialPages->setCurrentWidget(m_financialsDisplay);
        delete m_overview; // Includes any open comparison for the old symbol.
        m_overview = nullptr;
        m_filingsTable->parentWidget()->show();
        m_transactionsTable->parentWidget()->show();
    }
    m_filingsModel->removeRows(0, m_filingsModel->rowCount());
    m_transactionsModel->removeRows(0, m_transactionsModel->rowCount());
    m_financialsDisplay->clear();
    updateEmptyHints();
    for (auto* table : {m_filingsTable, m_transactionsTable}) fitEmptyColumns(table);
}

void SecFilingDock::fitEmptyColumns(QTableView* table) {
    if (table->model()->rowCount() != 0) return;
    // Empty columns take their header width, so every header fits and the last one stretches.
    for (int column = 0; column < table->model()->columnCount(); ++column)
        table->setColumnWidth(column, table->horizontalHeader()->sectionSizeHint(column));
}

void SecFilingDock::updateEmptyHints() {
    const bool supported = ResearchProcess::isEquityTicker(m_tickerInput->text());
    const bool busy = m_apiClient->pending();
    const bool ready = supported && !busy && m_apiClient->isReady();
    auto hint = [&](Report report, const QString& empty, const QString& call) -> QString {
        if (!supported) return {};
        if (busy && m_report == report) return "Loading…";
        return ready ? call : empty;
    };
    m_filingsEmpty->setText(hint(Report::Filings, "No filings loaded", "Fetch Filings to see reports"));
    m_transactionsEmpty->setText(hint(Report::Transactions, "No transactions loaded", "Fetch Insiders to see transactions"));
    m_financialsDisplay->setPlaceholderText(hint(Report::Financials, "No summary loaded", "Fetch Financials to see metrics"));
}

QString SecFilingDock::provenance() const {
    const auto received = m_apiClient->retrievedAt();
    return QString("%1 · SEC EDGAR · Retrieved: %2").arg(m_tickerInput->text().trimmed().toUpper(),
        received.isValid() ? received.toString("yyyy-MM-dd HH:mm:ss 'UTC'") : QStringLiteral("Unknown"));
}
void SecFilingDock::tickerEdited() {
    m_apiClient->cancel();
    m_report = Report::None;
    clearResults();
    const bool supported = ResearchProcess::isEquityTicker(m_tickerInput->text());
    m_tickerHint->setText(supported ? QStringLiteral("Equity tickers only")
                                    : QStringLiteral("! Equity tickers only"));
    m_tickerHint->setStyleSheet(QStringLiteral("color:%1;").arg((supported ? theme::text3() : theme::warn()).name()));
    updateStatus(provenance() + (supported ? " · Choose a report" : QString()));
}
void SecFilingDock::onSymbolChanged(const QString& symbol) {
    m_tickerInput->setText(symbol.trimmed().toUpper());
}
