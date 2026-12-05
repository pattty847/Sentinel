#include <gtest/gtest.h>
#include "widgets/StockChartDock.hpp"
#include "config/TooltipHelp.hpp"
#include "widgets/SecFilingDock.hpp"
#include "themes/ThemePalette.hpp"
#include "render/CandlestickBatched.hpp"
#include "themes/ThemeManager.hpp"
#include "themes/FontManager.hpp"
#include <QSettings>
#include <QApplication>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTest>
#include <QElapsedTimer>
#include <QTemporaryDir>
#include <QFile>
#include <QLabel>
#include <QQmlEngine>
#include <QJSValue>
#include <QScopeGuard>
#include <QPainter>
#include <QDir>
#include <QSplitter>
#include <QGroupBox>
#include <QHeaderView>
#include <QPushButton>
#include <QScrollBar>
#include <QTableView>
#include <QTextEdit>
#include <QLineEdit>
#include <memory>
#include <cmath>
#include <QToolButton>
#ifdef Q_OS_UNIX
#include <cerrno>
#include <signal.h>
#endif
#ifdef Q_OS_MACOS
#include <sys/proc.h>
#include <sys/sysctl.h>
#endif

class FixtureProvider : public ResearchProcess {
public:
    struct Request { quint64 id; QString script; QStringList args; };
    QList<Request> requests;
    int cancellations = 0;
    void run(quint64 id, const QString& script, const QStringList& args) override { requests.append({id, script, args}); }
    void cancel() override { ++cancellations; }
    void reply(int index, const QByteArray& data, const QString& error = {}) { emit completed(requests.at(index).id, data, error); }
};
static QByteArray candles(const QString& symbol, const QString& period = "5y") {
    QJsonObject c{{"date", "2026-09-30"}, {"ts_ms", 1790726400000.0}, {"open", 10}, {"high", 12}, {"low", 9}, {"close", 11}, {"volume", 100}};
    return "OHLCV_DATA:" + QJsonDocument(QJsonObject{{"ticker", symbol}, {"period", period}, {"candles", QJsonArray{c}}}).toJson(QJsonDocument::Compact) + '\n';
}
static QByteArray financials() {
    // get_financial_summary's cleaned histories omit unit, even for currency values.
    return R"(FINANCIALS_DATA:{"ticker":"AAPL","entityName":"Fixture company","cik":"123","source_form":"10-Q","period_end":"2026-09-30","revenue":{"quarterly":[{"period":"2026Q2","date":"2026-06-30","value":1234,"form":"10-Q"}],"annual":[{"period":"2025","date":"2025-12-31","value":9999,"form":"10-K"}]},"net_income":{"quarterly":[{"period":"2026Q3","date":"2026-09-30","value":0,"form":"10-Q"}],"annual":[]},"assets":{"quarterly":[{"period":"2026Q1","date":"2026-03-31","value":5,"form":"10-Q"}],"annual":[{"period":"2026","date":"2026-09-30","value":20,"form":"10-K"}]},"earnings_per_share":null,"debt":{"quarterly":[],"annual":[]},"shares":{"quarterly":[{"period":"2026Q2","date":"2026-06-30","value":null,"form":"10-Q"}],"annual":[]}})";
}
static bool waitUntil(const std::function<bool()>& predicate, int timeoutMs = 3000) {
    QElapsedTimer timer; timer.start();
    while (!predicate() && timer.elapsed() < timeoutMs) QTest::qWait(10);
    return predicate();
}
#ifdef Q_OS_UNIX
// True once `pid` runs no more code: gone, or a zombie that its new parent (launchd or
// init, after the uv wrapper exits) has not reaped yet. kill(pid, 0) alone still succeeds
// on a zombie, which made these checks wait on another process's scheduling under load.
static bool processGone(qint64 pid) {
    if (::kill(pid_t(pid), 0) != 0) return true;
#ifdef Q_OS_MACOS
    kinfo_proc info{};
    size_t size = sizeof(info);
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, int(pid)};
    if (::sysctl(mib, 4, &info, &size, nullptr, 0) != 0) return errno == ESRCH;
    return size == 0 || info.kp_proc.p_stat == SZOMB;
#else
    QFile stat(QString("/proc/%1/stat").arg(pid));
    if (!stat.open(QIODevice::ReadOnly)) return true;
    const auto text = stat.readAll();
    const auto end = text.lastIndexOf(')');
    return end >= 0 && end + 2 < text.size() && (text[end + 2] == 'Z' || text[end + 2] == 'X');
#endif
}
// Process launch and exit wait on the OS; under a loaded host that takes seconds.
// The waits return as soon as the state is reached; this only bounds a hang.
constexpr int kProcessHangMs = 30000;
#endif
static int count(QObject* root) {
    const auto data = root->property("candleData");
    return (data.metaType() == QMetaType::fromType<QJSValue>() ? data.value<QJSValue>().toVariant() : data).toList().size();
}

TEST(StockResearch, ClearsOldCandlesAndRejectsOldRequestsIncludingSameTickerRetry) {
    FixtureProvider provider, sec;
    StockChartDock dock(nullptr, &provider, &sec);
    auto* root = dock.qquickView()->rootObject();
    ASSERT_NE(root, nullptr);
    dock.loadSymbol("AAPL", "Apple");
    EXPECT_TRUE(root->property("loading").toBool());
    EXPECT_EQ(root->property("asOf").toString(), "Unknown");
    provider.reply(0, candles("AAPL"));
    EXPECT_EQ(count(root), 1);
    EXPECT_EQ(root->property("dataSymbol").toString(), "AAPL");
    EXPECT_EQ(root->property("asOf").toString(), "2026-09-30");
    EXPECT_NE(root->property("retrievedAt").toString(), "Unknown");
    dock.loadSymbol("MSFT");
    EXPECT_EQ(count(root), 0);
    EXPECT_EQ(root->property("ticker").toString(), "MSFT");
    EXPECT_EQ(root->property("dataSymbol").toString(), "");
    EXPECT_TRUE(root->property("loading").toBool());
    provider.reply(0, candles("AAPL"));
    EXPECT_EQ(count(root), 0);
    EXPECT_TRUE(root->property("loading").toBool());
    dock.loadSymbol("MSFT");
    provider.reply(1, candles("MSFT"));
    EXPECT_EQ(count(root), 0);
    provider.reply(2, {}, "fixture unavailable");
    EXPECT_FALSE(root->property("loading").toBool());
    EXPECT_TRUE(root->property("statusMsg").toString().contains("fixture unavailable"));
    EXPECT_EQ(root->property("asOf").toString(), "Unknown");
}
TEST(StockResearch, SignalCardNoteIsLearningModeHelp) {
    // W-0188: the zero-value explanation in the signal card shows only in learning mode,
    // and follows the menu toggle on an open dock.
    auto& help = TooltipHelp::instance();
    help.setExplanatory(false);
    const auto restore = qScopeGuard([&] { help.setExplanatory(false); });
    FixtureProvider provider, sec;
    StockChartDock dock(nullptr, &provider, &sec);
    auto* root = dock.qquickView()->rootObject();
    ASSERT_NE(root, nullptr);
    const QVariantMap marker{{"key_events", QVariantList{QVariantMap{{"signal_class", "option_exercise"}, {"gross_value", 0}}}}};
    const auto note = [&] {
        QVariant text;
        EXPECT_TRUE(QMetaObject::invokeMethod(root, "signalNoteText", Q_RETURN_ARG(QVariant, text), Q_ARG(QVariant, marker)));
        return text.toString();
    };
    EXPECT_TRUE(note().isEmpty()) << note().toStdString();
    help.setExplanatory(true);
    EXPECT_TRUE(note().startsWith("$0 on some neutral/derivative rows")) << note().toStdString();
    help.setExplanatory(false);
    EXPECT_TRUE(note().isEmpty());
}
TEST(StockResearch, RejectsWrongPayloadIdentityAndIncompletePricesAndSeparatesSecError) {
    FixtureProvider provider, sec;
    StockChartDock dock(nullptr, &provider, &sec);
    auto* root = dock.qquickView()->rootObject(); ASSERT_NE(root, nullptr);
    dock.loadSymbol("AAPL"); provider.reply(0, candles("MSFT"));
    EXPECT_EQ(count(root), 0);
    EXPECT_TRUE(root->property("statusMsg").toString().contains("match"));
    dock.loadSymbol("AAPL"); provider.reply(1, candles("AAPL", "1y"));
    EXPECT_EQ(count(root), 0);
    dock.loadSymbol("AAPL");
    auto bad = candles("AAPL"); bad.replace("\"open\":10", "\"open\":null");
    provider.reply(2, bad);
    EXPECT_EQ(count(root), 0);
    EXPECT_EQ(root->property("asOf").toString(), "Unknown");
    dock.loadSymbol("AAPL"); provider.reply(3, candles("AAPL"));
    sec.reply(3, {}, "SEC fixture down");
    EXPECT_EQ(count(root), 1);
    EXPECT_TRUE(root->property("statusMsg").toString().isEmpty());
    EXPECT_TRUE(root->property("secStatus").toString().contains("SEC fixture down"));
}
TEST(StockResearch, PeriodChangeAndTypedTickerClearAndHiddenResultsRemainCorrect) {
    FixtureProvider provider, sec;
    StockChartDock dock(nullptr, &provider, &sec);
    auto* root = dock.qquickView()->rootObject(); ASSERT_NE(root, nullptr);
    dock.loadSymbol("AAPL"); provider.reply(0, candles("AAPL"));
    QMetaObject::invokeMethod(&dock, "onPeriodChanged", Q_ARG(QString, "1y"));
    EXPECT_EQ(count(root), 0);
    provider.reply(0, candles("AAPL")); EXPECT_EQ(count(root), 0);
    provider.reply(1, candles("AAPL", "1y")); EXPECT_EQ(count(root), 1);
    auto* input = dock.findChild<QLineEdit*>("stockTicker"); ASSERT_NE(input, nullptr);
    input->setText("MSFT"); emit input->textEdited("MSFT");
    EXPECT_EQ(count(root), 0);
    EXPECT_EQ(root->property("company").toString(), "");
    provider.reply(1, candles("AAPL", "1y")); EXPECT_EQ(count(root), 0);
    dock.hide(); dock.loadSymbol("NVDA"); provider.reply(2, candles("NVDA", "1y"));
    EXPECT_EQ(root->property("dataSymbol").toString(), "NVDA");
    EXPECT_EQ(count(root), 1);
    dock.resize(480, 320); dock.show(); QCoreApplication::processEvents();
    EXPECT_LE(dock.qmlContainer()->width(), dock.width());
}
TEST(StockResearch, RejectsCryptoBeforePythonAndAllowsEquityClassSuffix) {
    FixtureProvider candlesProvider, secProvider;
    StockChartDock dock(nullptr, &candlesProvider, &secProvider);
    auto* root = dock.qquickView()->rootObject(); ASSERT_NE(root, nullptr);
    for (const auto& ticker : {"BTC-USD", "ETH-USDT", "DOGE/USD"}) {
        dock.loadSymbol(ticker);
        EXPECT_TRUE(candlesProvider.requests.isEmpty());
        EXPECT_TRUE(secProvider.requests.isEmpty());
        EXPECT_FALSE(root->property("loading").toBool());
        EXPECT_TRUE(root->property("statusMsg").toString().contains("unsupported"));
        EXPECT_EQ(count(root), 0);
    }
    dock.loadSymbol("BRK-B");
    ASSERT_EQ(candlesProvider.requests.size(), 1);
    EXPECT_EQ(candlesProvider.requests[0].args[0], "BRK-B");
    EXPECT_TRUE(root->property("loading").toBool());
}
TEST(StockResearch, HoverUsesDailyDateFromMatchingCandleAndSwitchClearsIt) {
    FixtureProvider provider, sec;
    StockChartDock dock(nullptr, &provider, &sec);
    auto* root = dock.qquickView()->rootObject(); ASSERT_NE(root, nullptr);
    dock.loadSymbol("AAPL"); provider.reply(0, candles("AAPL"));
    auto* renderer = root->findChild<CandlestickBatched*>(); ASSERT_NE(renderer, nullptr);
    auto* date = root->findChild<QObject*>("stockHoverDate"); ASSERT_NE(date, nullptr);
    emit renderer->hoveredCandleChanged(0);
    EXPECT_EQ(date->property("text").toString(), "2026-09-30");
    EXPECT_EQ(renderer->candleCount(), 1);
    EXPECT_DOUBLE_EQ(root->property("fontScale").toDouble(), 1.0);
    dock.loadSymbol("MSFT");
    EXPECT_EQ(date->property("text").toString(), "");
    EXPECT_EQ(renderer->candleCount(), 0);
}
TEST(StockResearch, EmptyHintNamesTheTickerFieldAndHeaderAndFooterWaitForData) {
    FixtureProvider provider, sec;
    StockChartDock dock(nullptr, &provider, &sec);
    auto* root = dock.qquickView()->rootObject(); ASSERT_NE(root, nullptr);
    auto* header = root->findChild<QQuickItem*>("stockHeader");
    auto* footer = root->findChild<QQuickItem*>("stockFooter");
    ASSERT_TRUE(header && footer);
    EXPECT_EQ(root->property("statusMsg").toString(), "Type a ticker above or pick one in the Watchlist");
    EXPECT_FALSE(header->isVisible());
    EXPECT_FALSE(footer->isVisible());
    EXPECT_EQ(header->height(), 0);
    dock.loadSymbol("AAPL");
    EXPECT_FALSE(header->isVisible()) << "loading shows the centred status only";
    provider.reply(0, candles("AAPL"));
    EXPECT_TRUE(header->isVisible());
    EXPECT_TRUE(footer->isVisible());
    EXPECT_GT(header->height(), 0);
    dock.loadSymbol("MSFT");
    EXPECT_FALSE(header->isVisible());
    EXPECT_FALSE(footer->isVisible());
}
TEST(StockResearch, RangeButtonsReadAtTheDimTokenAndUseTheSharedOnLook) {
    FixtureProvider provider, sec;
    StockChartDock dock(nullptr, &provider, &sec);
    dock.show(); QCoreApplication::processEvents();
    auto luminance = [](const QColor& c) {
        auto channel = [](double v) { v /= 255.0; return v <= 0.03928 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
        return 0.2126 * channel(c.red()) + 0.7152 * channel(c.green()) + 0.0722 * channel(c.blue());
    };
    int ranges = 0;
    for (auto* button : dock.findChildren<QToolButton*>()) {
        if (!QStringList({"1y", "2y", "5y", "10y", "max"}).contains(button->text())) continue;
        ++ranges;
        const QColor ink = button->palette().color(QPalette::Active, QPalette::ButtonText);
        EXPECT_EQ(ink, QColor("#93A1AF")) << button->text().toStdString();
        const double a = luminance(ink), b = luminance(theme::raised()); // the button fill
        EXPECT_GE((std::max(a, b) + 0.05) / (std::min(a, b) + 0.05), 4.5);
        EXPECT_TRUE(button->styleSheet().contains("#2a4a6a") && button->styleSheet().contains("#3a6a9a"))
            << "checked range uses sel and selLine";
    }
    EXPECT_EQ(ranges, 5);
}
TEST(SecResearch, FinancialHistoriesDisplayActualObservationWithoutInventingUnits) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.onSymbolChanged("AAPL");
    QMetaObject::invokeMethod(&dock, "fetchFinancialSummary");
    provider.reply(0, financials());
    auto* display = dock.findChild<QTextEdit*>("secFinancials"); ASSERT_NE(display, nullptr);
    const auto text = display->toPlainText();
    EXPECT_TRUE(text.contains("revenue: 1234 [quarterly · 2026Q2 · 2026-06-30 · unit: Unknown]"));
    EXPECT_TRUE(text.contains("net_income: 0 [quarterly · 2026Q3 · 2026-09-30"));
    EXPECT_TRUE(text.contains("assets: 20 [annual · 2026 · 2026-09-30"));
    EXPECT_TRUE(text.contains("earnings_per_share: Unknown"));
    EXPECT_TRUE(text.contains("debt: Unknown"));
    EXPECT_TRUE(text.contains("shares: Unknown [quarterly · 2026Q2 · 2026-06-30"));
    EXPECT_FALSE(text.contains("USD")); EXPECT_FALSE(text.contains("$"));
    EXPECT_TRUE(display->isReadOnly());
    dock.onSymbolChanged("MSFT");
    EXPECT_TRUE(display->toPlainText().isEmpty());
    provider.reply(0, financials());
    EXPECT_TRUE(display->toPlainText().isEmpty());
}
TEST(SecResearch, UnsupportedPairsNeverStartAndStaleSwitchRetryResultsAreRejected) {
    FixtureProvider provider;
    SecApiClient client(nullptr, &provider);
    QSignalSpy results(&client, &SecApiClient::filingsReady), errors(&client, &SecApiClient::apiError);
    for (const auto& symbol : {"BTC-USD", "ETH-USDT", "DOGE/USD"}) client.fetchFilings(symbol);
    EXPECT_TRUE(provider.requests.isEmpty()); EXPECT_EQ(errors.count(), 3);
    client.fetchFilings("BRK-B"); ASSERT_EQ(provider.requests.size(), 1);
    client.fetchFilings("MSFT");
    provider.reply(0, "FILINGS_DATA:[]\n"); EXPECT_EQ(results.count(), 0);
    client.fetchFilings("MSFT");
    provider.reply(1, "FILINGS_DATA:[]\n"); EXPECT_EQ(results.count(), 0);
    provider.reply(2, "FILINGS_DATA:[]\n"); EXPECT_EQ(results.count(), 1);
    EXPECT_TRUE(client.retrievedAt().isValid());
    client.cancel(); provider.reply(2, "FILINGS_DATA:[]\n"); EXPECT_EQ(results.count(), 1);
}
TEST(SecResearch, SwitchClearsResultsAndNumericCellsAreReadOnlyWithUnknownMissingValues) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    auto* status = dock.findChild<QLabel*>("secStatus");
    auto* table = dock.findChild<QTableView*>("secTransactions");
    ASSERT_NE(status, nullptr); ASSERT_NE(table, nullptr);
    dock.onSymbolChanged("AAPL");
    QMetaObject::invokeMethod(&dock, "fetchInsiderTransactions");
    EXPECT_TRUE(status->text().contains("Loading"));
    provider.reply(0, "TRANSACTIONS_DATA:[{\"date\":\"2026-09-30\",\"filer\":\"Fixture\",\"type\":\"P\",\"shares\":0,\"price\":null}]\n");
    EXPECT_EQ(table->model()->rowCount(), 1);
    EXPECT_EQ(table->model()->index(0,3).data().toString(), "0");
    EXPECT_EQ(table->model()->index(0,4).data().toString(), "Unknown");
    EXPECT_FALSE(table->model()->flags(table->model()->index(0,3)).testFlag(Qt::ItemIsEditable));
    EXPECT_EQ(table->editTriggers(), QAbstractItemView::NoEditTriggers);
    EXPECT_TRUE(status->text().contains("AAPL · SEC EDGAR · Retrieved:"));
    EXPECT_FALSE(status->text().contains("Unknown"));
    dock.onSymbolChanged("BTC-USD");
    EXPECT_EQ(dock.findChild<QLineEdit*>("secTicker")->text(), "BTC-USD");
    EXPECT_EQ(table->model()->rowCount(), 0);
    EXPECT_EQ(dock.findChild<QLabel*>("secTickerHint")->text(), "! Equity tickers only");
    EXPECT_TRUE(status->text().contains("Unknown"));
    provider.reply(0, "TRANSACTIONS_DATA:[{\"shares\":123}]\n");
    EXPECT_EQ(table->model()->rowCount(), 0);
    dock.onSymbolChanged("MSFT"); QMetaObject::invokeMethod(&dock, "fetchFilings");
    provider.reply(1, {}, "fixture offline");
    EXPECT_TRUE(status->text().contains("MSFT")); EXPECT_TRUE(status->text().contains("fixture offline"));
    EXPECT_EQ(table->model()->rowCount(), 0);
    dock.resize(340, 380); dock.show(); QCoreApplication::processEvents();
    EXPECT_LE(status->width(), dock.width());
}
TEST(SecResearch, FetchReasonSitsUnderTheTickerAndDisabledFetchesUseTheDisabledToken) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.resize(500, 620); dock.show(); QCoreApplication::processEvents();
    auto* ticker = dock.findChild<QLineEdit*>("secTicker");
    auto* hint = dock.findChild<QLabel*>("secTickerHint");
    ASSERT_TRUE(ticker && hint);
    QList<QPushButton*> fetches;
    for (auto* button : dock.findChildren<QPushButton*>())
        if (button->text().startsWith("Fetch")) fetches.append(button);
    ASSERT_EQ(fetches.size(), 3);
    EXPECT_EQ(hint->text(), "Equity tickers only");
    EXPECT_GT(hint->mapTo(&dock, QPoint()).y(), ticker->mapTo(&dock, QPoint()).y());
    EXPECT_LT(hint->mapTo(&dock, QPoint()).y(), fetches.front()->mapTo(&dock, QPoint()).y());
    dock.onSymbolChanged("BTC-USD"); QCoreApplication::processEvents();
    EXPECT_EQ(hint->text(), "! Equity tickers only");
    EXPECT_TRUE(hint->styleSheet().contains("#e6c07b"));
    for (auto* button : fetches) {
        ASSERT_FALSE(button->isEnabled());
        EXPECT_EQ(button->palette().color(QPalette::Disabled, QPalette::ButtonText), QColor("#6E7580"));
    }
    EXPECT_FALSE(dock.findChild<QLabel*>("secStatus")->text().contains("equity"))
        << "the reason is said once, under the ticker";
    dock.onSymbolChanged("AAPL");
    for (auto* button : fetches) {
        ASSERT_TRUE(button->isEnabled());
        EXPECT_EQ(button->palette().color(QPalette::Active, QPalette::ButtonText), QColor("#E6EDF3"));
    }
}
TEST(SecResearch, SectionsAreTitlesOverOneTableBorderAndEmptyTablesFitTheirHeaders) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.resize(340, 480); dock.show(); QCoreApplication::processEvents();
    EXPECT_TRUE(dock.findChildren<QGroupBox*>().isEmpty());
    for (const char* name : {"secFilings", "secTransactions"}) {
        auto* table = dock.findChild<QTableView*>(name);
        ASSERT_NE(table, nullptr);
        auto* header = table->horizontalHeader();
        EXPECT_TRUE(header->stretchLastSection());
        EXPECT_FALSE(table->horizontalScrollBar()->isVisible()) << name;
        const int last = header->logicalIndex(header->count() - 1);
        EXPECT_LE(header->sectionViewportPosition(last) + header->sectionSize(last), table->viewport()->width()) << name;
    }
    dock.onSymbolChanged("AAPL");
    QMetaObject::invokeMethod(&dock, "fetchInsiderTransactions");
    provider.reply(0, "TRANSACTIONS_DATA:[{\"date\":\"2026-09-30\",\"filer\":\"Fixture\",\"type\":\"P\",\"shares\":1,\"price\":2}]\n");
    EXPECT_EQ(dock.findChild<QTableView*>("secTransactions")->horizontalScrollBarPolicy(), Qt::ScrollBarAsNeeded);
}
TEST(SecResearch, ErrorsUseTheErrorRoleInOneClause) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    auto* status = dock.findChild<QLabel*>("secStatus");
    dock.onSymbolChanged("MSFT");
    EXPECT_FALSE(status->styleSheet().contains("#f07a6a"));
    QMetaObject::invokeMethod(&dock, "fetchFilings");
    provider.reply(0, {}, "fixture offline");
    EXPECT_EQ(status->text(), QString::fromUtf8("× MSFT: fixture offline"));
    EXPECT_TRUE(status->styleSheet().contains("#f07a6a"));
    dock.onSymbolChanged("AAPL");
    EXPECT_FALSE(status->styleSheet().contains("#f07a6a")) << "a new ticker clears the error look";
    dock.findChild<QLineEdit*>("secTicker")->setText(" ");
    QMetaObject::invokeMethod(&dock, "fetchFilings");
    EXPECT_EQ(status->text(), QString::fromUtf8("× Enter a ticker"));
    EXPECT_TRUE(status->styleSheet().contains("#f07a6a"));
}
TEST(SecResearch, EmptyResultsSayWhatToFetch) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.resize(500, 620); dock.show();
    dock.onSymbolChanged("AAPL"); QCoreApplication::processEvents();
    auto* filings = dock.findChild<QTableView*>("secFilings");
    auto* empty = filings->viewport()->findChild<QWidget*>("secFilingsEmpty");
    ASSERT_NE(empty, nullptr);
    EXPECT_TRUE(empty->isVisible());
    EXPECT_TRUE(empty->findChild<QLabel*>()->text().contains("Fetch Filings"));
    EXPECT_TRUE(dock.findChild<QTextEdit*>("secFinancials")->placeholderText().contains("Fetch Financials"));
    QMetaObject::invokeMethod(&dock, "fetchFilings");
    provider.reply(0, "FILINGS_DATA:[{\"filingDate\":\"2026-09-30\",\"form\":\"10-K\",\"description\":\"Annual\"}]\n");
    ASSERT_EQ(filings->model()->rowCount(), 1);
    EXPECT_FALSE(empty->isVisible());
    dock.onSymbolChanged("BTC-USD");
    EXPECT_TRUE(empty->findChild<QLabel*>()->text().isEmpty()) << "no fetch hint where nothing can be fetched";
}
TEST(ResearchProcess, CancellationDoesNotWaitAndDestructionDoesNotCallBack) {
#ifdef Q_OS_UNIX
    QTemporaryDir directory;
    QFile uv(directory.filePath("uv")); ASSERT_TRUE(uv.open(QIODevice::WriteOnly));
    uv.write("#!/bin/sh\ntrap '' TERM\nsleep 30 &\necho $! > \"$4\"\nwait\n"); uv.close();
    uv.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    const auto oldPath = qgetenv("PATH");
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); }); qputenv("PATH", directory.path().toUtf8() + ':' + oldPath);
    auto runner = std::make_unique<ResearchProcess>();
    QSignalSpy completed(runner.get(), &ResearchProcess::completed);
    runner->run(1, "fixture", {directory.filePath("child.pid")});
    QPointer<QProcess> process;
    for (auto* child : qApp->findChildren<QProcess*>()) if (child->program() == "uv") process = child;
    ASSERT_TRUE(process);
    ASSERT_TRUE(waitUntil([&] { return process && process->state() == QProcess::Running; }));
    QFile pidFile(directory.filePath("child.pid"));
    ASSERT_TRUE(waitUntil([&] { return pidFile.exists() && pidFile.size() > 0; }, 15000));
    ASSERT_TRUE(pidFile.open(QIODevice::ReadOnly));
    const auto childPid = pidFile.readAll().trimmed().toLongLong();
    ASSERT_GT(childPid, 0);
    const auto group = process->processId();
    QElapsedTimer elapsed; elapsed.start(); runner->cancel();
    EXPECT_LT(elapsed.elapsed(), 100);
    EXPECT_TRUE(waitUntil([&] { return !process; }));
    EXPECT_TRUE(waitUntil([&] { return processGone(childPid); }, kProcessHangMs)) << "Python fixture child remained alive";
    EXPECT_TRUE(waitUntil([&] { return ::kill(-pid_t(group), 0) != 0; })) << "uv/Python process group remained alive";
    runner->run(2, "fixture", {directory.filePath("second-child.pid")});
    for (auto* child : qApp->findChildren<QProcess*>()) if (child->program() == "uv") process = child;
    ASSERT_TRUE(process);
    QFile secondPidFile(directory.filePath("second-child.pid"));
    ASSERT_TRUE(waitUntil([&] { return secondPidFile.exists() && secondPidFile.size() > 0; }, 15000));
    ASSERT_TRUE(secondPidFile.open(QIODevice::ReadOnly));
    const auto secondChildPid = secondPidFile.readAll().trimmed().toLongLong(); ASSERT_GT(secondChildPid, 0);
    const auto secondGroup = process->processId(); ASSERT_GT(secondGroup, 0);
    elapsed.restart(); runner.reset(); EXPECT_LT(elapsed.elapsed(), 100);
    EXPECT_TRUE(waitUntil([&] { return !process; }));
    EXPECT_TRUE(waitUntil([&] { return processGone(secondChildPid); }, kProcessHangMs));
    EXPECT_TRUE(waitUntil([&] { return ::kill(-pid_t(secondGroup), 0) != 0; }));
    EXPECT_EQ(completed.count(), 0);
    qputenv("PATH", oldPath);
#else
    GTEST_SKIP() << "Unix process-tree fixture; Windows job runtime requires a Windows runner";
#endif
}
TEST(ResearchProcess, LauncherExitStillReapsItsChild) {
#ifdef Q_OS_UNIX
    QTemporaryDir directory;
    QFile uv(directory.filePath("uv")); ASSERT_TRUE(uv.open(QIODevice::WriteOnly));
    uv.write("#!/bin/sh\nsleep 30 &\necho $! > \"$4\"\nexit 0\n"); uv.close();
    uv.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    const auto oldPath = qgetenv("PATH");
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); });
    qputenv("PATH", directory.path().toUtf8() + ':' + oldPath);
    ResearchProcess runner;
    QSignalSpy completed(&runner, &ResearchProcess::completed);
    runner.run(1, "fixture", {directory.filePath("child.pid")});
    ASSERT_TRUE(waitUntil([&] { return completed.count() == 1; }, kProcessHangMs)) << "uv wrapper never finished";
    QFile pidFile(directory.filePath("child.pid")); ASSERT_TRUE(pidFile.open(QIODevice::ReadOnly));
    const auto pid = pidFile.readAll().trimmed().toLongLong(); ASSERT_GT(pid, 0);
    EXPECT_TRUE(waitUntil([&] { return processGone(pid); }, kProcessHangMs)) << "Child survived its uv wrapper";
#else
    GTEST_SKIP() << "Unix process-tree fixture; Windows job runtime requires a Windows runner";
#endif
}
TEST(ResearchProcess, FailureEmitsOnceAndReentrantReplacementSurvives) {
#ifdef Q_OS_UNIX
    QTemporaryDir directory;
    QFile uv(directory.filePath("uv")); ASSERT_TRUE(uv.open(QIODevice::WriteOnly));
    uv.write("#!/bin/sh\nprintf 'fixture success\\n'\n"); uv.close();
    uv.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    const auto oldPath = qgetenv("PATH");
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); });
    // A missing executable causes errorOccurred without finished.
    qputenv("PATH", "/nonexistent-research-provider");
    ResearchProcess runner;
    QSignalSpy completed(&runner, &ResearchProcess::completed);
    QObject::connect(&runner, &ResearchProcess::completed, &runner,
        [&](quint64 id, const QByteArray&, const QString&) {
            if (id == 1) {
                qputenv("PATH", directory.path().toUtf8() + ':' + oldPath);
                runner.run(2, "fixture", {});
            }
        });
    runner.run(1, "fixture", {});
    EXPECT_TRUE(waitUntil([&] { return completed.count() >= 2; }));
    QTest::qWait(30);
    ASSERT_EQ(completed.count(), 2);
    EXPECT_EQ(completed[0][0].toULongLong(), 1);
    EXPECT_FALSE(completed[0][2].toString().isEmpty());
    EXPECT_EQ(completed[1][0].toULongLong(), 2);
    EXPECT_TRUE(completed[1][2].toString().isEmpty());
    EXPECT_TRUE(completed[1][1].toByteArray().contains("fixture success"));
    qputenv("PATH", oldPath);
#else
    GTEST_SKIP() << "Unix process-tree fixture; Windows job runtime requires a Windows runner";
#endif
}
TEST(ResearchProcess, OversizedFinalOutputIsAnErrorOnlyOnce) {
#ifdef Q_OS_UNIX
    QTemporaryDir directory;
    QFile uv(directory.filePath("uv")); ASSERT_TRUE(uv.open(QIODevice::WriteOnly));
    uv.write("#!/bin/sh\nhead -c 8388609 /dev/zero\n"); uv.close();
    uv.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    const auto oldPath = qgetenv("PATH");
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); }); qputenv("PATH", directory.path().toUtf8() + ':' + oldPath);
    ResearchProcess runner;
    QSignalSpy completed(&runner, &ResearchProcess::completed);
    runner.run(1, "fixture", {});
    EXPECT_TRUE(waitUntil([&] { return completed.count() > 0; }));
    QTest::qWait(30);
    ASSERT_EQ(completed.count(), 1);
    EXPECT_TRUE(completed[0][2].toString().contains("exceeded"));
    EXPECT_TRUE(completed[0][1].toByteArray().isEmpty());
    qputenv("PATH", oldPath);
#else
    GTEST_SKIP() << "Unix process-tree fixture; Windows job runtime requires a Windows runner";
#endif
}
TEST(ResearchProcess, OversizedStderrFailsOnceWithoutReturningPartialData) {
#ifdef Q_OS_UNIX
    QTemporaryDir directory;
    QFile uv(directory.filePath("uv")); ASSERT_TRUE(uv.open(QIODevice::WriteOnly));
    uv.write("#!/bin/sh\nhead -c 262145 /dev/zero >&2\n"); uv.close();
    uv.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    const auto oldPath = qgetenv("PATH");
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); });
    qputenv("PATH", directory.path().toUtf8() + ':' + oldPath);
    ResearchProcess runner;
    QSignalSpy completed(&runner, &ResearchProcess::completed);
    runner.run(1, "fixture", {});
    ASSERT_TRUE(waitUntil([&] { return completed.count() > 0; }));
    QTest::qWait(30);
    ASSERT_EQ(completed.count(), 1);
    EXPECT_TRUE(completed[0][2].toString().contains("exceeded"));
    EXPECT_TRUE(completed[0][1].toByteArray().isEmpty());
#else
    GTEST_SKIP() << "Unix process-tree fixture; Windows job runtime requires a Windows runner";
#endif
}
TEST(ResearchUi, VisualFixtures) {
    const QString output = qEnvironmentVariable("SENTINEL_RESEARCH_SHOTS");
    if (output.isEmpty()) GTEST_SKIP() << "Opt-in fixture screenshots require an authorized GUI host slot";
    ASSERT_TRUE(QDir().mkpath(output));
    FixtureProvider candlesProvider, secProvider, filingProvider;
    StockChartDock stock(nullptr, &candlesProvider, &secProvider);
    auto saveStock = [&](const QString& name, bool hover = false) {
        QTest::mouseMove(stock.qquickView(), QPoint(5, 5));
        QTest::qWait(150);
        if (hover) {
            emit stock.qquickView()->rootObject()->findChild<CandlestickBatched*>()->hoveredCandleChanged(0);
            QTest::qWait(25);
        }
        auto pixmap = stock.grab();
        const auto chart = stock.qquickView()->grabWindow();
        if (chart.isNull()) return false;
        QPainter painter(&pixmap);
        painter.drawImage(QRect(stock.qmlContainer()->mapTo(&stock, QPoint()), stock.qmlContainer()->size()), chart);
        painter.end();
        return pixmap.save(QDir(output).filePath(name + ".png"));
    };
    stock.resize(900, 520); stock.show(); stock.loadSymbol("AAPL", "Fixture · Apple");
    candlesProvider.reply(0, candles("AAPL"));
    secProvider.reply(0, "INSIDER_SIGNALS_DATA:{\"symbol\":\"AAPL\",\"daily_aggregates\":[]}\n");
    ASSERT_TRUE(saveStock("stock-populated-fixture"));
    ASSERT_TRUE(saveStock("stock-hover-date-fixture", true));
    stock.resize(480, 360); stock.loadSymbol("MSFT", "Fixture · Microsoft");
    ASSERT_TRUE(saveStock("stock-switch-loading-narrow-fixture"));
    candlesProvider.reply(1, {}, "Fixture: provider unavailable");
    secProvider.reply(1, {}, "Fixture: SEC unavailable");
    ASSERT_TRUE(saveStock("stock-error-narrow-fixture"));
    stock.loadSymbol("BTC-USD");
    ASSERT_TRUE(saveStock("stock-crypto-unavailable-narrow-fixture"));
    stock.hide();
    SecFilingDock sec(nullptr, &filingProvider);
    sec.resize(500, 620); sec.show();
    sec.onSymbolChanged("AAPL"); QMetaObject::invokeMethod(&sec, "fetchInsiderTransactions");
    filingProvider.reply(0, "TRANSACTIONS_DATA:[{\"date\":\"2026-09-30\",\"filer\":\"Fixture director\",\"type\":\"P\",\"shares\":1250,\"price\":null}]\n");
    QTest::qWait(100);
    ASSERT_TRUE(sec.grab().save(QDir(output).filePath("sec-populated-fixture.png")));
    QMetaObject::invokeMethod(&sec, "fetchFinancialSummary");
    filingProvider.reply(1, financials());
    sec.findChild<QSplitter*>()->setSizes({80, 80, 400}); QTest::qWait(100);
    ASSERT_TRUE(sec.grab().save(QDir(output).filePath("sec-financial-history-fixture.png")));
    sec.resize(340, 480); sec.onSymbolChanged("BTC-USD"); QTest::qWait(100);
    ASSERT_TRUE(sec.grab().save(QDir(output).filePath("sec-crypto-unavailable-narrow-fixture.png")));
}
int main(int argc, char** argv) {
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    if (qgetenv("QT_QPA_PLATFORM") == "offscreen") QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    QApplication app(argc, argv);
    QTemporaryDir settings;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    Q_INIT_RESOURCE(sentinel_svg_resources);
    Q_INIT_RESOURCE(sentinel_ui_fonts);
    ThemeManager::instance().initializeDefaults();
    ThemeManager::instance().applyTheme("dark", &app);
    FontManager::instance().initialize(&app);
    qmlRegisterType<CandlestickBatched>("Sentinel.Charts", 1, 0, "CandlestickBatched");
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
