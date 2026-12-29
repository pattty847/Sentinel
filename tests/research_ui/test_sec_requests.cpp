#include "ResearchFixture.hpp"
#include "config/AgentHostMode.hpp"
#include "widgets/SecContact.hpp"
#include "widgets/SecFilingDock.hpp"
#include "themes/ThemePalette.hpp"
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QPlainTextEdit>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <gtest/gtest.h>

namespace {
constexpr auto annualReports = R"(FILINGS_DATA:{"symbol":"AAPL","items":[{"filing_date":"2026-09-30","form":"10-K","primary_document_description":"Annual report"},{"filing_date":"2025-09-30","form":"10-K","primary_document_description":"Annual report"}],"metadata":{"daysBack":730,"retrievedAt":"2026-10-01T03:00:00+00:00","truncated":false,"warnings":[]}})";
}

TEST(SecResearch, WithoutAValidContactNoRequestCanStart) {
    const auto restore = qScopeGuard([] { qputenv(userAgentKey, fixtureContact); });
    for (const auto* contact : {"", "email@fixture.test", "Company", "Company edgar@",
                                "Company edgar@no-dot", "Name edgar@fixture.test\r\nOther: header"}) {
        qputenv(userAgentKey, contact);
        FixtureProvider provider;
        SecApiClient client(nullptr, &provider);
        QSignalSpy errors(&client, &SecApiClient::apiError);
        client.fetchFilings("AAPL", "10-K");
        client.fetchInsiderTransactions("AAPL");
        client.fetchFinancialSummary("AAPL");
        client.fetchInsiderSignals("AAPL");
        EXPECT_TRUE(provider.requests.isEmpty());
        ASSERT_EQ(errors.count(), 4);
        EXPECT_TRUE(errors[0][0].toString().contains("SEC Filing Viewer"));
        EXPECT_FALSE(errors[0][0].toString().contains("@"));
    }
}

TEST(SecResearch, FilingPageUsesProviderDatesAndNamesAndClearsOnFormChange) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    QMetaObject::invokeMethod(&dock, "fetchFilings");
    ASSERT_EQ(provider.requests.size(), 1);
    EXPECT_EQ(provider.requests.first().args, QStringList({"AAPL", "10-K"}));
    provider.reply(0, filingPage);
    const auto* model = dock.findChild<QTableView*>("secFilings")->model();
    ASSERT_EQ(model->rowCount(), 1);
    EXPECT_EQ(model->index(0, 0).data().toString(), "2026-09-30");
    EXPECT_EQ(model->index(0, 1).data().toString(), "10-K");
    EXPECT_EQ(model->index(0, 2).data().toString(), "Annual report");
    auto* status = dock.findChild<QLabel*>("secStatus");
    EXPECT_TRUE(status->text().contains("730 days"));
    EXPECT_TRUE(status->text().contains("2026-10-01 03:00:00 UTC"));
    auto* form = dock.findChild<QComboBox*>("secFormType");
    ASSERT_NE(form, nullptr);
    form->setCurrentText("10-Q");
    EXPECT_EQ(model->rowCount(), 0);
    QMetaObject::invokeMethod(&dock, "fetchFilings");
    form->setCurrentText("10-K");
    provider.reply(1, filingPage);
    EXPECT_EQ(model->rowCount(), 0);
}

TEST(SecResearch, DiagnosticsAreCompleteSelectableAndSeparateFromRecoveryAdvice) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.resize(340, 480);
    dock.show();
    QMetaObject::invokeMethod(&dock, "fetchFilings");
    const QString trace = QString(2000, 'x') + "\nend of diagnostic <plain text>";
    provider.reply(0, R"(ERROR_DATA:{"error":"Access denied (HTTP 403). Check your SEC contact.","details":"GET https://www.sec.gov/files/company_tickers.json"})",
                   "Research process failed (1)", trace);
    QCoreApplication::processEvents();
    auto* status = dock.findChild<QLabel*>("secStatus");
    EXPECT_TRUE(status->textInteractionFlags().testFlag(Qt::TextSelectableByMouse));
    EXPECT_TRUE(status->text().contains("403"));
    EXPECT_FALSE(status->text().contains("Research process"));
    auto* show = dock.findChild<QPushButton*>("secShowDetails");
    auto* copy = dock.findChild<QPushButton*>("secCopyDetails");
    auto* details = dock.findChild<QPlainTextEdit*>("secDetails");
    ASSERT_TRUE(show && copy && details);
    ASSERT_TRUE(show->isVisible() && copy->isVisible());
    show->click();
    EXPECT_TRUE(details->isVisible() && details->isReadOnly());
    EXPECT_EQ(dock.width(), 340);
    EXPECT_EQ(details->palette().color(QPalette::Text), theme::text());
    EXPECT_TRUE(details->toPlainText().contains(trace));
    EXPECT_TRUE(details->toPlainText().contains("company_tickers.json"));
    EXPECT_TRUE(details->toPlainText().contains("AAPL"));
    EXPECT_TRUE(details->toPlainText().contains("10-K"));
    if (QGuiApplication::platformName() == "offscreen") {
        details->selectAll();
        details->copy();
        EXPECT_EQ(QApplication::clipboard()->text(), details->toPlainText());
        QApplication::clipboard()->clear();
        show->click();
        EXPECT_FALSE(details->isVisible());
        copy->click();
        EXPECT_EQ(QApplication::clipboard()->text(), details->toPlainText());
    }
    dock.onSymbolChanged("MSFT");
    EXPECT_TRUE(details->toPlainText().isEmpty());
    EXPECT_FALSE(copy->isVisible() || show->isVisible());
}

TEST(SecResearch, LocalContactIsExplicitAndCanBeForgotten) {
    qunsetenv(userAgentKey);
    const auto restore = qScopeGuard([] { qputenv(userAgentKey, fixtureContact); });
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.resize(340, 480);
    dock.show();
    auto* setup = dock.findChild<QPushButton*>("secContact");
    auto* name = dock.findChild<QLineEdit*>("secContactName");
    auto* email = dock.findChild<QLineEdit*>("secContactEmail");
    auto* apply = dock.findChild<QPushButton*>("secApplyContact");
    auto* remember = dock.findChild<QCheckBox*>("secRememberContact");
    auto* forget = dock.findChild<QPushButton*>("secForgetContact");
    ASSERT_TRUE(setup && name && email && apply && remember && forget);
    setup->click();
    EXPECT_TRUE(name->isVisible() && email->isVisible());
    EXPECT_FALSE(remember->isChecked());
    name->setText("Fixture operator");
    email->setText("bad address");
    apply->click();
    EXPECT_TRUE(name->isVisible());
    EXPECT_TRUE(provider.requests.isEmpty());
    email->setText("edgar@fixture.test");
    QTest::keyClick(email, Qt::Key_Return);
    EXPECT_FALSE(email->isVisible());
    EXPECT_TRUE(provider.requests.isEmpty()) << "applying a contact must not initiate a fetch";
    QMetaObject::invokeMethod(&dock, "fetchFilings");
    ASSERT_EQ(provider.requests.size(), 1);
    EXPECT_FALSE(provider.requests[0].args.join(" ").contains("@"));
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelGUI");
    EXPECT_FALSE(settings.contains("sec/contact"));
    setup->click();
    remember->setChecked(true);
    apply->click();
    EXPECT_TRUE(settings.contains("sec/contact"));
    setup->click();
    forget->click();
    EXPECT_FALSE(settings.contains("sec/contact"));
    setup->click();
    name->undo();
    email->undo();
    EXPECT_TRUE(name->text().isEmpty() && email->text().isEmpty());
    QMetaObject::invokeMethod(&dock, "fetchFilings");
    EXPECT_EQ(provider.requests.size(), 1);
}

TEST(SecResearch, EnvironmentIsPrivateAndDiagnosticsRemoveBothHeaderFormats) {
    const auto restore = qScopeGuard([] { qputenv(userAgentKey, fixtureContact); });
    qputenv(userAgentKey, "Fixture operator/1.0 (edgar@fixture.test)");
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.show();
    dock.findChild<QPushButton*>("secContact")->click();
    EXPECT_FALSE(dock.findChild<QLineEdit*>("secContactEmail")->isVisible());
    EXPECT_TRUE(dock.findChild<QLineEdit*>("secContactEmail")->text().isEmpty());
    EXPECT_FALSE(dock.findChild<QPushButton*>("secApplyContact")->isVisible());
    dock.findChild<QPushButton*>("secContactBack")->click();
    dock.findChild<QPushButton*>("secFetchFilings")->click();
    ASSERT_EQ(provider.requests.size(), 1);
    EXPECT_EQ(provider.requests[0].contact, "Fixture operator/1.0 (edgar@fixture.test)");
    provider.reply(0, R"json(ERROR_DATA:{"error":"Check the SEC contact.","details":"Fixture operator/1.0 (edgar@fixture.test)"})json",
                   "Research process failed (1)", "Headers: Fixture operator/1.0 (edgar@fixture.test)");
    dock.findChild<QPushButton*>("secShowDetails")->click();
    const auto details = dock.findChild<QPlainTextEdit*>("secDetails")->toPlainText();
    EXPECT_FALSE(details.contains("Fixture operator"));
    EXPECT_FALSE(details.contains("@fixture.test"));
    EXPECT_TRUE(details.contains("Headers"));
    for (auto* label : dock.findChildren<QLabel*>()) EXPECT_FALSE(label->text().contains("@fixture.test"));
}

TEST(SecResearch, MalformedEnvironmentAllowsAnExplicitSessionFixWithoutUsingOrReplacingSavedData) {
    qunsetenv(userAgentKey);
    auto& contact = SecContact::instance();
    const auto reset = qScopeGuard([&] {
        contact.forget();
        qputenv(userAgentKey, fixtureContact);
    });
    ASSERT_TRUE(contact.apply("Saved operator", "saved@fixture.test", true).isEmpty());
    qputenv(userAgentKey, "invalid header");
    EXPECT_EQ(contact.current().source, SecContact::Source::InvalidEnvironment);
    EXPECT_FALSE(contact.current().ready());
    ASSERT_TRUE(contact.apply("Session operator", "session@fixture.test", false).isEmpty());
    EXPECT_EQ(contact.current().source, SecContact::Source::Session);
    EXPECT_FALSE(contact.apply("Session operator", "session@fixture.test", true).isEmpty());
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelGUI");
    EXPECT_EQ(settings.value("sec/contact").toString(), "Saved operator saved@fixture.test");
    FixtureProvider provider;
    SecApiClient client(nullptr, &provider);
    QSignalSpy results(&client, &SecApiClient::filingsReady);
    client.fetchFilings("AAPL", "10-K");
    ASSERT_EQ(provider.requests.size(), 1);
    EXPECT_EQ(provider.requests.first().contact, "Session operator session@fixture.test");
    EXPECT_TRUE(contact.forget().isEmpty());
    provider.reply(0, filingPage);
    EXPECT_TRUE(results.isEmpty());
    EXPECT_FALSE(client.pending());
    EXPECT_FALSE(client.isReady());
}

TEST(SecResearch, MetadataWarningsAndMissingDescriptionsAreRetainedWithoutFalseSuccess) {
    FixtureProvider provider;
    SecApiClient client(nullptr, &provider);
    QSignalSpy errors(&client, &SecApiClient::apiError);
    QSignalSpy updates(&client, &SecApiClient::statusUpdate);
    QList<SecApiClient::Filing> rows;
    QObject::connect(&client, &SecApiClient::filingsReady, &client, [&](const auto& values) { rows = values; });
    client.fetchFilings("AAPL", "10-K");
    provider.reply(0, QByteArray(filingPage).replace("Annual report", "")
                      .replace("false", "true").replace("[]", "[\"uneven_filing_arrays\"]"));
    ASSERT_EQ(rows.size(), 1);
    EXPECT_EQ(rows[0].description, "annual.htm");
    EXPECT_TRUE(client.diagnostics().contains("uneven_filing_arrays"));
    EXPECT_TRUE(client.diagnostics().contains("500"));
    EXPECT_TRUE(updates.last()[0].toString().contains("Partial"));
    for (const auto& invalid : {QByteArray(filingPage).replace("AAPL", "MSFT"),
                                QByteArray(filingPage).replace("2026-09-30", "bad date"),
                                QByteArray("FILINGS_DATA:{"), QByteArray("ERROR_DATA:not json")}) {
        client.fetchFilings("AAPL", "10-K");
        provider.reply(provider.requests.count() - 1, invalid);
        EXPECT_FALSE(client.retrievedAt().isValid());
    }
    EXPECT_EQ(errors.size(), 4);
}

TEST(SecResearch, CancellationDiscardsLateDataAndReenablesActions) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.show();
    auto* fetch = dock.findChild<QPushButton*>("secFetchFilings");
    auto* cancel = dock.findChild<QPushButton*>("secCancel");
    fetch->click();
    ASSERT_EQ(provider.requests.size(), 1);
    EXPECT_FALSE(fetch->isEnabled());
    EXPECT_TRUE(cancel->isVisible());
    EXPECT_FALSE(dock.findChild<QLabel*>("secStatus")->text().contains("Unknown"));
    cancel->click();
    provider.reply(0, filingPage);
    EXPECT_EQ(dock.findChild<QTableView*>("secFilings")->model()->rowCount(), 0);
    EXPECT_TRUE(fetch->isEnabled());
    EXPECT_FALSE(cancel->isVisible());
    EXPECT_TRUE(dock.findChild<QLabel*>("secStatus")->text().contains("cancelled"));
    dock.findChild<QPushButton*>("secFetchInsiders")->click();
    dock.findChild<QComboBox*>("secFormType")->setCurrentText("10-Q");
    ASSERT_EQ(provider.requests.size(), 2);
    provider.reply(1, R"(TRANSACTIONS_DATA:[{"date":"2026-09-30","filer":"Fixture","type":"P","shares":1,"price":2}])");
    EXPECT_EQ(dock.findChild<QTableView*>("secTransactions")->model()->rowCount(), 1);
}

TEST(SecResearch, ActionsReflowAfterWideNarrowAndWideResizes) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.resize(620, 680);
    dock.show();
    auto* filings = dock.findChild<QPushButton*>("secFetchFilings");
    auto* financials = dock.findChild<QPushButton*>("secFetchFinancials");
    auto* insiders = dock.findChild<QPushButton*>("secFetchInsiders");
    for (const int width : {620, 340, 620, 340}) {
        dock.resize(width, 480);
        QCoreApplication::processEvents();
        EXPECT_EQ(dock.width(), width);
        EXPECT_EQ(financials->y() == filings->y(), width > 340);
        EXPECT_EQ(financials->y(), insiders->y());
        for (auto* button : {filings, financials, insiders, dock.findChild<QPushButton*>("secContact")}) {
            EXPECT_GE(button->width(), button->minimumSizeHint().width()) << button->objectName().toStdString();
            EXPECT_LE(button->mapTo(&dock, button->rect().topRight()).x(), width);
        }
    }
}

TEST(SecResearch, NarrowDockKeepsHintsReadableAndHeightStableThroughErrorsAndRetry) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    const QSize narrow(340, 480);
    dock.resize(narrow);
    dock.show();
    auto check = [&] {
        QCoreApplication::processEvents();
        EXPECT_EQ(dock.size(), narrow);
        for (const auto* name : {"secFilingsEmptyText", "secTransactionsEmptyText"}) {
            const auto* hint = dock.findChild<QLabel*>(name);
            ASSERT_NE(hint, nullptr);
            if (!hint->isVisible()) continue;
            EXPECT_GE(hint->height(), hint->heightForWidth(hint->width())) << name;
            EXPECT_TRUE(hint->parentWidget()->rect().contains(hint->geometry())) << name;
        }
    };
    auto* fetch = dock.findChild<QPushButton*>("secFetchFilings");
    check();
    fetch->click();
    check();
    provider.reply(0, R"(ERROR_DATA:{"error":"SEC denied access (HTTP 403). Check your SEC contact and wait before retrying."})");
    check();
    dock.findChild<QPushButton*>("secShowDetails")->click();
    check();
    fetch->click();
    provider.reply(1, annualReports);
    check();
    auto* table = dock.findChild<QTableView*>("secFilings");
    ASSERT_EQ(table->model()->rowCount(), 2);
    for (const auto& size : {narrow, QSize(620, 680), narrow}) {
        dock.resize(size);
        QCoreApplication::processEvents();
        EXPECT_TRUE(table->viewport()->rect().contains(table->visualRect(table->model()->index(1, 0))));
        EXPECT_TRUE(table->viewport()->rect().contains(table->visualRect(table->model()->index(1, 2))));
    }
    dock.onSymbolChanged("NVDA");
    check();
}

TEST(SecResearch, HostDoesNotReadPersonalContactOrSaveOutsideTheIsolatedSettings) {
    QTemporaryDir host;
    QSettings prior(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelGUI");
    const auto settingsRoot = QDir::cleanPath(QFileInfo(prior.fileName()).absolutePath() + "/..");
    QString error;
    const auto reset = qScopeGuard([&] {
        AgentHostMode::resetForTests();
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsRoot);
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settingsRoot);
    });
    ASSERT_TRUE(AgentHostMode::activate(host.path(), {}, &error));
    auto& contact = SecContact::instance();
    EXPECT_FALSE(contact.current().ready());
    EXPECT_TRUE(contact.apply("Scratch operator", "scratch@fixture.test", true).isEmpty());
    EXPECT_EQ(contact.current().source, SecContact::Source::Saved);
    QSettings isolated(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelGUI");
    EXPECT_TRUE(isolated.fileName().startsWith(QFileInfo(host.path()).canonicalFilePath() + '/'));
    EXPECT_TRUE(isolated.contains("sec/contact"));
    EXPECT_FALSE(prior.contains("sec/contact"));
#ifdef Q_OS_UNIX
    // The provider's data/edgar cache and database are relative to the helper's cwd.
    QDir scripts(host.filePath("scripts"));
    ASSERT_TRUE(scripts.mkpath(".venv/bin") && scripts.mkpath("sec"));
    QFile child(scripts.filePath(".venv/bin/python"));
    ASSERT_TRUE(child.open(QIODevice::WriteOnly));
    child.write("#!/bin/sh\nmkdir -p data/edgar && touch data/edgar/fixture\n");
    child.close();
    ASSERT_TRUE(child.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    ResearchProcess runner;
    QSignalSpy completed(&runner, &ResearchProcess::completed);
    runner.run(1, scripts.filePath("sec/fixture.py"), {"AAPL", "10-K"}, contact.current().userAgent);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !completed.isEmpty(); }, 15000));
    ASSERT_TRUE(completed.first().at(2).toString().isEmpty());
    EXPECT_TRUE(QDir(AgentHostMode::dataDir()).exists("data/edgar/fixture"));
    EXPECT_FALSE(scripts.exists("data/edgar/fixture"));
#endif
    EXPECT_TRUE(contact.forget().isEmpty());
}

TEST(ResearchProcess, SecCancellationClosesStdinBeforeKillingTheChildAndScopesItsContact) {
#ifdef Q_OS_UNIX
    QTemporaryDir root;
    QDir dir(root.path());
    ASSERT_TRUE(dir.mkpath(".venv/bin") && dir.mkpath("sec"));
    QFile child(dir.filePath(".venv/bin/python"));
    ASSERT_TRUE(child.open(QIODevice::WriteOnly));
    child.write("#!/bin/sh\n"
                "test \"$SEC_API_USER_AGENT\" = 'Offline operator offline@fixture.test' || exit 10\n"
                "test \"$1\" = '-B' && test \"$5\" = '--watch-stdin' || exit 11\n"
                "case \"$*\" in *@*) exit 12 ;; esac\n"
                "echo ready > started\nread -r command || echo closed > closed\n"
                "if test \"$3\" = 'HUNG'; then exec sleep 30; fi\n");
    child.close();
    ASSERT_TRUE(child.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    ResearchProcess runner;
    QSignalSpy completed(&runner, &ResearchProcess::completed);
    runner.run(1, dir.filePath("sec/fixture.py"), {"AAPL", "10-K"}, "Offline operator offline@fixture.test");
    ASSERT_TRUE(QTest::qWaitFor([&] { return dir.exists("started") || completed.size(); }, 15000));
    ASSERT_TRUE(dir.exists("started"));
    EXPECT_EQ(qgetenv(userAgentKey), fixtureContact);
    runner.cancel();
    EXPECT_TRUE(QTest::qWaitFor([&] { return dir.exists("closed"); }, 15000));
    EXPECT_EQ(completed.size(), 0);

    // An interpreter that sees EOF but never unwinds must still be reaped.
    ASSERT_TRUE(dir.remove("started") && dir.remove("closed"));
    runner.run(2, dir.filePath("sec/fixture.py"), {"HUNG", "10-K"}, "Offline operator offline@fixture.test");
    ASSERT_TRUE(QTest::qWaitFor([&] { return dir.exists("started") || completed.size(); }, 15000));
    QPointer<QProcess> hung;
    for (auto* process : qApp->findChildren<QProcess*>())
        if (process->program() == child.fileName() && process->arguments().contains("HUNG")) hung = process;
    ASSERT_TRUE(hung);
    runner.cancel();
    EXPECT_TRUE(QTest::qWaitFor([&] { return dir.exists("closed"); }, 15000));
    EXPECT_TRUE(QTest::qWaitFor([&] { return !hung; }, 10000));
    EXPECT_EQ(completed.size(), 0);
#else
    GTEST_SKIP() << "Unix shell fixture";
#endif
}

TEST(SecResearch, OffscreenVisualFixtures) {
    const auto output = qEnvironmentVariable("SENTINEL_SEC_SHOTS");
    if (output.isEmpty() || QGuiApplication::platformName() != "offscreen")
        GTEST_SKIP() << "Opt-in offscreen SEC fixtures only";
    ASSERT_TRUE(QDir().mkpath(output));
    qunsetenv(userAgentKey);
    const auto restore = qScopeGuard([] {
        SecContact::instance().forget();
        qputenv(userAgentKey, fixtureContact);
    });
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.resize(340, 480);
    dock.show();
    auto save = [&](const QString& name) {
        QCoreApplication::processEvents();
        return dock.grab().save(QDir(output).filePath(name + ".png"));
    };
    ASSERT_TRUE(save("sec-unconfigured"));
    dock.findChild<QPushButton*>("secContact")->click();
    ASSERT_TRUE(save("sec-setup"));
    dock.findChild<QPushButton*>("secApplyContact")->click();
    ASSERT_TRUE(save("sec-setup-invalid"));
    dock.findChild<QLineEdit*>("secContactName")->setText("Fixture operator");
    dock.findChild<QLineEdit*>("secContactEmail")->setText("edgar@fixture.test");
    dock.findChild<QPushButton*>("secApplyContact")->click();
    dock.findChild<QPushButton*>("secFetchFilings")->click();
    ASSERT_EQ(provider.requests.size(), 1);
    ASSERT_TRUE(save("sec-loading"));
    provider.reply(0, R"(ERROR_DATA:{"error":"SEC denied access (HTTP 403). Check your SEC contact and wait before retrying.","details":"SecAccessDeniedError: SEC denied the request.\nGET https://www.sec.gov/files/company_tickers.json"})",
                   "Research process failed (1)", "ERROR HTTP 403 Forbidden");
    ASSERT_TRUE(save("sec-denied"));
    dock.findChild<QPushButton*>("secShowDetails")->click();
    ASSERT_TRUE(save("sec-diagnostic"));
    dock.findChild<QPushButton*>("secFetchFilings")->click();
    ASSERT_EQ(provider.requests.size(), 2);
    provider.reply(1, annualReports);
    ASSERT_TRUE(save("sec-annual-narrow"));
    dock.resize(620, 680);
    ASSERT_TRUE(save("sec-annual-wide"));
}
