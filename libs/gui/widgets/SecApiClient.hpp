#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonDocument>
#include "ResearchProcess.hpp"
#include "SecFinancialData.hpp"
#include <QDateTime>
#include <optional>

// Request identity, validation and decoding for the dock and stock-chart overlay.
class SecApiClient : public QObject {
    Q_OBJECT

public:
    explicit SecApiClient(QObject* parent = nullptr, ResearchProcess* runner = nullptr);
    ~SecApiClient();

    struct Filing {
        QString date;
        QString formType;
        QString description;
        QString url;
    };

    struct Transaction {
        QString date;
        QString insiderName;
        QString transactionType;
        std::optional<double> shares;
        std::optional<double> price;
    };

    bool isReady() const;
    QString diagnostics() const { return m_diagnostics; }
    bool pending() const { return m_pending; }
    void cancel();
    QString requestedTicker() const { return m_ticker; }
    QDateTime retrievedAt() const { return m_retrievedAt; }
    quint64 requestId() const { return m_request; }

public slots:
    void fetchFilings(const QString& ticker, const QString& formType = QString());
    void fetchInsiderTransactions(const QString& ticker);
    void fetchInsiderSignals(const QString& ticker, int daysBack = 180);
    void fetchFinancialSummary(const QString& ticker);

signals:
    void filingsReady(const QList<Filing>& filings);
    void transactionsReady(const QList<Transaction>& transactions);
    void insiderSignalsReady(const QJsonObject& payload);
    void financialsReady(const secFinancials::Report& report);
    void apiError(const QString& error);
    void statusUpdate(const QString& message);

private:
    void runSecScript(const QString& scriptName, const QStringList& args, const QString& operation);
    void parseFilingsData(const QJsonObject& page);
    void parseTransactionsData(const QJsonArray& array);
    void parseInsiderSignalsData(const QJsonObject& signalsData);
    void parseFinancialsData(const QJsonObject& obj);
    void fail(const QString& summary, const QString& details = {});
    void acceptResult(quint64 request, const QByteArray& output, const QString& error, const QString& diagnostics);
    QPointer<ResearchProcess> m_runner;
    quint64 m_request = 0;
    bool m_pending = false;
    QString m_currentOperation, m_ticker, m_report;
    QString m_diagnostics, m_userAgent;
    QDateTime m_retrievedAt;
};
