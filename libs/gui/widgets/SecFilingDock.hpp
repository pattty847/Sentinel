#pragma once

#include "DockablePanel.hpp"
#include "SecApiClient.hpp"
#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QStandardItemModel>
#include <QTableView>
#include <QTextEdit>

class EmptyState;
class QCheckBox;
class QStackedWidget;
namespace secUi { class Diagnostics; }
namespace secFinancials { class Overview; }

class SecFilingDock : public DockablePanel {
    Q_OBJECT

public:
    explicit SecFilingDock(QWidget* parent = nullptr, ResearchProcess* runner = nullptr);
    void buildUi() override;
    void onSymbolChanged(const QString& symbol) override;
    QSize minimumSizeHint() const override;

private slots:
    void fetchFilings();
    void fetchInsiderTransactions();
    void fetchFinancialSummary();

private:
    enum class Report { None, Filings, Transactions, Financials };
    QWidget* buildReports();
    QWidget* buildContactEditor();
    QWidget* buildTables();
    void openContactEditor();
    void closeContactEditor();
    void refreshActions();
    void clearResults();
    void tickerEdited();
    bool beginRequest(Report report);
    QString provenance() const;
    void updateStatus(const QString& message, bool isError = false);
    void fitEmptyColumns(QTableView* table);
    void updateEmptyHints();
    void displayFilings(const QList<SecApiClient::Filing>& filings);
    void displayTransactions(const QList<SecApiClient::Transaction>& transactions);
    void displayFinancials(const secFinancials::Report& report);

    SecApiClient* m_apiClient;
    QStackedWidget* m_pages;
    QLineEdit* m_tickerInput;
    QComboBox* m_formTypeCombo;
    Report m_report = Report::None;
    QPushButton* m_fetchFilingsBtn;
    QPushButton* m_fetchInsiderBtn;
    QPushButton* m_fetchFinancialsBtn;
    QPushButton* m_cancel;
    QPushButton* m_contact;

    QWidget* m_contactFields;
    QLineEdit* m_name;
    QLineEdit* m_email;
    QCheckBox* m_remember;
    QLabel* m_contactHint;
    QLabel* m_validation;
    QPushButton* m_apply;
    QPushButton* m_forget;

    QTableView* m_filingsTable;
    QStandardItemModel* m_filingsModel;
    QTableView* m_transactionsTable;
    QStandardItemModel* m_transactionsModel;
    QTextEdit* m_financialsDisplay;
    QStackedWidget* m_financialPages;
    secFinancials::Overview* m_overview = nullptr;
    QLabel* m_statusLabel;
    QLabel* m_tickerHint;
    EmptyState* m_filingsEmpty;
    EmptyState* m_transactionsEmpty;
    secUi::Diagnostics* m_diagnostics;
};
