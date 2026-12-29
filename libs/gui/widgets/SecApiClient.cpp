#include "SecApiClient.hpp"
#include "SecContact.hpp"
#include "LogString.hpp"
#include "SentinelLogging.hpp"
#include <QDir>
#include <QJsonParseError>

namespace {
// Reserve space for the helper's bounded Unicode detail and all 256 KiB of
// stderr, including when a JSON error and a failing exit arrive together.
constexpr qsizetype kDiagnosticLimit = 640 * 1024;

QString boundedDetails(const QString& text) {
    if (text.size() <= kDiagnosticLimit) return text;
    return text.left(kDiagnosticLimit) + "\n[Diagnostic exceeded the character limit.]";
}
}

SecApiClient::SecApiClient(QObject* parent, ResearchProcess* runner)
    : QObject(parent), m_runner(runner ? runner : new ResearchProcess(this)) {
    connect(m_runner, &ResearchProcess::completed, this, &SecApiClient::acceptResult);
    connect(&SecContact::instance(), &SecContact::changed, this, [this] {
        if (!m_pending) return;
        cancel();
        fail("SEC contact changed. Request the report again.");
    });
}

SecApiClient::~SecApiClient() { cancel(); }

bool SecApiClient::isReady() const {
    return m_runner && SecContact::instance().current().ready();
}

void SecApiClient::cancel() {
    ++m_request;
    m_pending = false;
    m_retrievedAt = {};
    m_diagnostics.clear();
    m_userAgent.clear();
    if (m_runner) m_runner->cancel();
}

void SecApiClient::fetchFilings(const QString& ticker, const QString& formType) {
    QStringList args{ticker};
    if (!formType.isEmpty()) args << formType;
    runSecScript("sec/sec_fetch_filings.py", args, "filings");
}
void SecApiClient::fetchInsiderTransactions(const QString& ticker) {
    runSecScript("sec/sec_fetch_transactions.py", {ticker}, "transactions");
}
void SecApiClient::fetchInsiderSignals(const QString& ticker, int daysBack) {
    runSecScript("sec/sec_fetch_signals.py", {ticker, QString::number(daysBack)}, "insider signals");
}
void SecApiClient::fetchFinancialSummary(const QString& ticker) {
    runSecScript("sec/sec_fetch_financials.py", {ticker}, "financials");
}

void SecApiClient::runSecScript(const QString& scriptName, const QStringList& args, const QString& operation) {
    cancel();
    m_ticker = args.value(0).trimmed().toUpper();
    m_currentOperation = operation;
    m_report = operation == "filings" ? args.value(1, "All listed") + " filings" : operation;
    if (!ResearchProcess::isEquityTicker(m_ticker)) {
        emit apiError("SEC requires an equity ticker. Crypto pairs are unavailable.");
        return;
    }
    if (!m_runner) { fail("SEC request provider unavailable."); return; }
    const auto identity = SecContact::instance().current();
    if (!identity.ready()) {
        fail("Set your name and email in SEC Filing Viewer.", identity.source == SecContact::Source::InvalidEnvironment
             ? "Invalid SEC_API_USER_AGENT. Correct the environment or enter a session contact."
             : "SEC requires an identifying name or organization and a contact email. No request was sent.");
        return;
    }
    const auto request = m_request;
    m_pending = true;
    m_userAgent = identity.userAgent;
    emit statusUpdate(QString("Loading %1…").arg(m_report));
    if (request != m_request || !m_runner) return;
    QStringList normalized = args;
    normalized[0] = m_ticker;
    m_runner->run(request, QDir(ResearchProcess::scriptsPath()).filePath(scriptName), normalized, identity.userAgent);
}

void SecApiClient::fail(const QString& summary, const QString& details) {
    m_retrievedAt = {};
    QString message = SecContact::redact(summary, m_userAgent);
    QString body = details;
    if (message.size() > 240 || message.contains('\n') || message.contains('\r')) {
        body = summary + '\n' + body;
        message = "SEC request failed. Review the details and try again.";
    }
    m_diagnostics = QString("SEC EDGAR · %1 · %2\n%3").arg(m_ticker, m_report, message);
    if (!body.isEmpty()) m_diagnostics += '\n' + boundedDetails(SecContact::redact(body, m_userAgent));
    m_userAgent.clear();
    // Neither provider output nor the contact belongs in the run log.
    sLog_Warning("SEC request failed operation=" << sentinel::logging::logString(m_currentOperation.toStdString())
                 << " ticker=" << sentinel::logging::logString(m_ticker.toStdString()));
    emit apiError(message);
}

void SecApiClient::acceptResult(quint64 request, const QByteArray& output, const QString& error,
                                const QString& diagnostics) {
    if (request != m_request || !m_pending) return;
    m_pending = false;
    const QByteArrayView marker = m_currentOperation == "filings" ? "FILINGS_DATA:"
        : m_currentOperation == "transactions" ? "TRANSACTIONS_DATA:"
        : m_currentOperation == "insider signals" ? "INSIDER_SIGNALS_DATA:" : "FINANCIALS_DATA:";
    constexpr QByteArrayView errorMarker("ERROR_DATA:");
    QByteArrayView payload, providerError;
    for (QByteArrayView remaining(output); !remaining.empty();) {
        const auto end = remaining.indexOf('\n');
        const auto line = end < 0 ? remaining : remaining.first(end);
        if (line.startsWith(marker)) payload = line.sliced(marker.size()).trimmed();
        if (line.startsWith(errorMarker)) providerError = line.sliced(errorMarker.size()).trimmed();
        if (end < 0) break;
        remaining = remaining.sliced(end + 1);
    }
    if (!providerError.isNull()) {
        const auto obj = QJsonDocument::fromJson(providerError.toByteArray()).object();
        QStringList details;
        if (obj.isEmpty()) details << QString::fromUtf8(providerError);
        else if (!obj["details"].toString().isEmpty()) details << obj["details"].toString();
        if (!error.isEmpty()) details << error;
        if (!diagnostics.isEmpty()) details << diagnostics;
        fail(obj["error"].toString("SEC returned an invalid error. Review the details."), details.join('\n'));
        return;
    }
    if (!error.isEmpty()) {
        const auto summary = error.section('\n', 0, 0);
        QStringList details;
        if (summary != error) details << error.section('\n', 1);
        if (!diagnostics.isEmpty()) details << diagnostics;
        if (error.startsWith("Research process failed")) {
            details.prepend(summary);
            fail("SEC helper failed. Check the Python installation and review the details.", details.join('\n'));
        } else {
            fail(summary, details.join('\n'));
        }
        return;
    }
    if (payload.isEmpty()) {
        fail("SEC returned no matching response. Check the helper installation.", diagnostics);
        return;
    }
    QJsonParseError parse;
    const auto doc = QJsonDocument::fromJson(payload.toByteArray(), &parse);
    if (parse.error != QJsonParseError::NoError ||
        (m_currentOperation == "transactions" ? !doc.isArray() : !doc.isObject())) {
        const auto reason = parse.error == QJsonParseError::NoError ? QStringLiteral("Unexpected JSON type")
            : QString("%1 at byte %2").arg(parse.errorString()).arg(parse.offset);
        fail("SEC returned an invalid response. Review the details.", reason + '\n' + diagnostics);
        return;
    }
    m_userAgent.clear();
    if (m_currentOperation == "filings") parseFilingsData(doc.object());
    else if (m_currentOperation == "transactions") parseTransactionsData(doc.array());
    else if (m_currentOperation == "insider signals") parseInsiderSignalsData(doc.object());
    else parseFinancialsData(doc.object());
}

void SecApiClient::parseFilingsData(const QJsonObject& page) {
    const auto meta = page["metadata"].toObject();
    const auto received = QDateTime::fromString(meta["retrievedAt"].toString(), Qt::ISODate);
    const int days = meta["daysBack"].toInt();
    if (page["symbol"].toString() != m_ticker || !page["items"].isArray() ||
        !received.isValid() || days < 1 || !meta["warnings"].isArray() || !meta["truncated"].isBool()) {
        fail("SEC returned invalid filing metadata. Check the ticker and helper version.");
        return;
    }
    QList<Filing> filings;
    const auto array = page["items"].toArray();
    for (const auto& value : array) {
        const auto obj = value.toObject();
        Filing filing;
        filing.date = obj["filing_date"].toString();
        filing.formType = obj["form"].toString();
        if (filing.formType.isEmpty() || !QDate::fromString(filing.date, Qt::ISODate).isValid()) {
            fail("SEC returned a filing without a valid date or form.");
            return;
        }
        filing.description = obj["primary_document_description"].toString().trimmed();
        if (filing.description.isEmpty()) filing.description = obj["primary_document"].toString();
        if (filing.description.isEmpty()) filing.description = obj["accession_no"].toString();
        filing.url = obj["url"].toString();
        filings.append(filing);
    }
    QStringList warnings;
    if (meta["truncated"].toBool()) warnings << "Only the newest 500 matching filings are shown.";
    for (const auto& value : meta["warnings"].toArray()) warnings << value.toString();
    QString message = QString("%1 · %2 days").arg(filings.size() == 1
        ? QStringLiteral("1 filing") : QString("%1 filings").arg(filings.size())).arg(days);
    if (!warnings.isEmpty()) {
        message += " · Partial results";
        m_diagnostics = QString("SEC EDGAR · %1 · %2\n%3\n").arg(m_ticker, m_report, message)
                        + boundedDetails(warnings.join('\n'));
    }
    m_retrievedAt = received.toUTC();
    const auto request = m_request;
    emit filingsReady(filings);
    if (request == m_request) emit statusUpdate(message);
}

void SecApiClient::parseTransactionsData(const QJsonArray& array) {
    QList<Transaction> transactions;
    for (const auto& value : array) {
        const auto obj = value.toObject();
        Transaction tx;
        tx.date = obj["date"].toString();
        tx.insiderName = obj["filer"].toString();
        tx.transactionType = obj["type"].toString();
        if (obj["shares"].isDouble()) tx.shares = obj["shares"].toDouble();
        if (obj["price"].isDouble()) tx.price = obj["price"].toDouble();
        transactions.append(tx);
    }
    m_retrievedAt = QDateTime::currentDateTimeUtc();
    const auto request = m_request;
    emit transactionsReady(transactions);
    if (request == m_request) emit statusUpdate(QString("Loaded %1 transactions").arg(transactions.size()));
}

void SecApiClient::parseInsiderSignalsData(const QJsonObject& signalsData) {
    if (signalsData["symbol"].toString().trimmed().toUpper() != m_ticker) {
        fail("SEC signal response symbol did not match the request.");
        return;
    }
    m_retrievedAt = QDateTime::currentDateTimeUtc();
    const auto request = m_request;
    emit insiderSignalsReady(signalsData);
    if (request == m_request) emit statusUpdate("Insider signals loaded");
}

void SecApiClient::parseFinancialsData(const QJsonObject& obj) {
    if (obj["ticker"].toString().trimmed().toUpper() != m_ticker) {
        fail("SEC financial response symbol did not match the request.");
        return;
    }
    QString error;
    const auto report = secFinancials::decode(obj, error);
    if (!report) { fail(error); return; }
    const auto request = m_request;
    m_retrievedAt = report->assembled;
    emit financialsReady(*report);
    if (request == m_request) emit statusUpdate("Financials loaded");
}
