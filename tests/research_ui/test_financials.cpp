#include "ResearchFixture.hpp"
#include "widgets/SecFilingDock.hpp"
#include <QApplication>
#include <QClipboard>
#include <QDialog>
#include <QDir>
#include <QHeaderView>
#include <QJsonDocument>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QTableWidget>
#include <QTest>
#include <gtest/gtest.h>

namespace {
QJsonObject financialFixture() {
    // Fiscal year ends in September, and the quarter dates need not be calendar boundaries.
    const QStringList ends{"2021-09-25", "2022-09-24", "2023-09-30", "2024-09-28", "2025-09-27", "2026-09-26"};
    const QStringList quarterEnds{"2024-12-28", "2025-03-29", "2025-06-28", "2025-09-27",
                                   "2025-12-27", "2026-03-28", "2026-06-27", "2026-09-26"};
    QJsonArray series;
    auto add = [&](QString group, QString id, QString label, QString unit, QJsonArray values) {
        auto history = [&](const QStringList& dates, bool quarterly) {
            QJsonArray points;
            for (int i = 0; i < dates.size(); ++i) {
                const auto date = QDate::fromString(dates[i], Qt::ISODate);
                const auto value = values[i % values.size()];
                if (value.isNull()) continue;
                const bool derived = id == "fcf" || (quarterly && i == 3 && id == "revenue");
                const auto filed = date.addDays(30).toString(Qt::ISODate);
                const QJsonObject source{{"concept", id == "net_income" ? "NetIncomeLoss" : "FixtureConcept"},
                    {"taxonomy", "us-gaap"}, {"filed", filed}, {"form", quarterly ? "10-Q" : "10-K"},
                    {"accessionNumber", "0000000123-26-000019"}};
                points.append(QJsonObject{{"periodEnd", dates[i]},
                    {"periodStart", group == "balance" ? dates[i] : date.addDays(quarterly ? -90 : -364).toString(Qt::ISODate)},
                    {"availableAt", filed}, {"unit", unit}, {"value", value}, {"derived", derived},
                    {"reported", !derived}, {"sources", QJsonArray{source}},
                    {"derivation", id == "fcf" ? "Operating cash flow minus capital expenditure" : "Annual less Q1-Q3"},
                    {"qualityFlags", derived ? QJsonArray{"fixture_quality_note"} : QJsonArray{}}});
            }
            return points;
        };
        series.append(QJsonObject{{"metric", id}, {"group", group}, {"label", label}, {"unit", unit},
                                  {"annual", history(ends, false)}, {"quarterly", history(quarterEnds, true)}});
    };
    add("income", "revenue", "Revenue", "USD", {85000000, 97000000, 114800000, 112560000, 126500000, 151250000});
    add("income", "operating_income", "Operating income", "USD", {6300000, 7400000, 3200000, 9100000, 13400000, 12600000});
    add("income", "net_income", "Net income", "USD", {1700000, 0, -2300000, QJsonValue::Null, 8400000, 10550000});
    add("income", "diluted_eps", "Diluted EPS", "USD/shares", {0.7, 0, -0.9, 2.77, 3.12, 4.02});
    add("income", "diluted_shares", "Diluted shares", "shares", {3420000, 3310000, 2900000, 2840000, 2780000, 2720000});
    add("income", "cost_of_revenue", "Cost of revenue", "USD", {56000000, 62000000, 71400000, 69800000, 78100000, 88100000});
    add("income", "gross_profit", "Gross profit", "USD", {29000000, 35000000, 43400000, 42760000, 48400000, 63150000});
    add("income", "basic_eps", "Basic EPS", "USD/shares", {0.73, 0, -0.92, 2.82, 3.25, 4.19});
    add("balance", "total_assets", "Total assets", "USD", {55000000, 61000000, 72000000, 76000000, 83500000, 91100000});
    add("balance", "total_liabilities", "Total liabilities", "USD", {29000000, 23000000, 21500000, 24000000, 25100000, 24000000});
    add("balance", "current_assets", "Current assets", "USD", {35000000, 38000000, 45100000, 46400000, 48800000, 51300000});
    add("balance", "current_liabilities", "Current liabilities", "USD", {14000000, 13200000, 11500000, 12800000, 12000000, 11500000});
    add("balance", "stockholders_equity", "Equity", "USD", {26000000, 38000000, 50500000, 52000000, 58400000, 67100000});
    add("balance", "cash_equivalents", "Cash & equivalents", "USD", {3200000, 4600000, 6500000, 3270000, 8400000, 9850000});
    add("cash", "operating_cash_flow", "Operating cash flow", "USD", {6700000, 11300000, 8800000, 13200000, 10500000, 16600000});
    add("cash", "fcf", "Free cash flow", "USD", {5200000, 9200000, -5400000, 4700000, 8100000, 13400000});
    add("cash", "capex", "Capital expenditure", "USD", {1500000, 2100000, 14200000, 8500000, 2400000, 3200000});
    add("cash", "dep_amort", "Depreciation & amort.", "USD", {620000, 651000, 711000, 690000, 801000, 925000});
    add("cash", "sbc", "Stock compensation", "USD", {510000, 535000, 628000, 704000, 710000, 770000});
    return {{"ticker", "AAPL"}, {"entityName", "Fixture Industries"}, {"statements", series},
        {"assembledAt", "2026-10-27T19:20:00+00:00"},
        {"investing_cash_flow", QJsonObject{{"annual", QJsonArray{QJsonObject{
             {"value", -321000}, {"date", "2025-09-27"}, {"period", "2099Q3"}, {"form", "10-K"}}}}}}};
}

QByteArray payload(const QJsonObject& body) {
    return "FINANCIALS_DATA:" + QJsonDocument(body).toJson(QJsonDocument::Compact) + "\n";
}
}

TEST(Financials, ComparePeriodsUsesDatesAndDistinguishesMissingZeroAndLoss) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.resize(340, 480);
    dock.show();
    dock.findChild<QPushButton*>("secFetchFinancials")->click();
    provider.reply(0, payload(financialFixture()));
    QCoreApplication::processEvents();
    auto* compare = dock.findChild<QPushButton*>("secComparePeriods");
    ASSERT_TRUE(compare && compare->isVisible());
    compare->click();
    QCoreApplication::processEvents();
    QPointer<QDialog> dialog = dock.findChild<QDialog*>("secStatements");
    ASSERT_TRUE(dialog && dialog->isVisible());
    auto* table = dialog->findChild<QTableWidget*>("statementTable");
    ASSERT_TRUE(table);
    ASSERT_EQ(table->columnCount(), 6);
    ASSERT_EQ(table->rowCount(), 8);
    EXPECT_EQ(table->verticalHeaderItem(2)->text(), "Net income");
    EXPECT_EQ(table->item(2, 1)->text(), "0");
    EXPECT_TRUE(table->item(2, 2)->text().contains("2.3"));
    EXPECT_EQ(table->item(2, 3)->text(), "—");
    table->setCurrentCell(2, 2);
    auto* readout = dialog->findChild<QLabel*>("statementExact");
    ASSERT_TRUE(readout);
    EXPECT_TRUE(readout->text().contains("2,300,000"));
    EXPECT_TRUE(readout->text().contains("2023-09-30"));
    QTest::keyClick(table, Qt::Key_Right);
    EXPECT_TRUE(readout->text().contains("2024-09-28"));
    EXPECT_TRUE(readout->text().contains("—"));
    dock.onSymbolChanged("MSFT");
    EXPECT_TRUE(!dialog || !dialog->isVisible());
    EXPECT_EQ(provider.requests.size(), 1);
}

TEST(Financials, RejectsWrongUnitsBeforeRendering) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.findChild<QPushButton*>("secFetchFinancials")->click();
    auto bad = payload(financialFixture());
    bad.replace("\"unit\":\"USD\",\"value\":85000000", "\"unit\":\"shares\",\"value\":85000000");
    provider.reply(0, bad);
    EXPECT_TRUE(dock.findChild<QLabel*>("secStatus")->text().contains("invalid", Qt::CaseInsensitive));
}

TEST(Financials, OffscreenComparisons) {
    const auto output = qEnvironmentVariable("SENTINEL_FINANCIALS_SHOTS");
    if (output.isEmpty() || QGuiApplication::platformName() != "offscreen")
        GTEST_SKIP() << "Opt-in offscreen financial statement fixtures";
    ASSERT_TRUE(QDir().mkpath(output));
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    auto capture = [&](QWidget& view, const QString& name) {
        QCoreApplication::processEvents();
        return view.grab().save(QDir(output).filePath(name + ".png"));
    };
    dock.resize(340, 480);
    dock.show();
    dock.findChild<QPushButton*>("secFetchFinancials")->click();
    provider.reply(0, payload(financialFixture()));
    ASSERT_TRUE(capture(dock, "overview-narrow"));
    dock.resize(620, 660);
    ASSERT_TRUE(capture(dock, "overview-wide"));
    dock.findChild<QPushButton*>("secComparePeriods")->click();
    auto* window = dock.findChild<QDialog*>("secStatements");
    ASSERT_TRUE(window);
    auto* table = window->findChild<QTableWidget*>("statementTable");
    window->resize(1080, 695);
    ASSERT_TRUE(capture(*window, "annual-wide"));
    table->setCurrentCell(2, 2);
    ASSERT_TRUE(capture(*window, "loss-wide"));
    window->resize(815, 560);
    ASSERT_TRUE(capture(*window, "loss-narrow"));
    window->findChild<QPushButton*>("statementQuarterly")->click();
    ASSERT_TRUE(capture(*window, "quarterly-narrow"));
    window->findChild<QPushButton*>("statementTab_balance")->click();
    window->resize(1110, 710);
    ASSERT_TRUE(capture(*window, "balance-wide"));
    window->findChild<QPushButton*>("statementTab_cash")->click();
    table->setCurrentCell(1, 1);
    ASSERT_TRUE(capture(*window, "cash-wide"));
    window->findChild<QPushButton*>("statementSources")->click();
    ASSERT_TRUE(capture(*window, "sources-wide"));
    window->findChild<QPushButton*>("statementTab_latest")->click();
    ASSERT_TRUE(capture(*window, "latest"));
}

TEST(Financials, PeriodMetricAndSourceNavigationRemainLocalAndCopyExactNumbers) {
    FixtureProvider provider;
    SecFilingDock dock(nullptr, &provider);
    dock.resize(340, 480);
    dock.show();
    dock.findChild<QPushButton*>("secFetchFinancials")->click();
    provider.reply(0, payload(financialFixture()));
    QCoreApplication::processEvents();
    ASSERT_EQ(dock.size(), QSize(340, 480));
    auto* highlights = dock.findChild<QTableWidget*>("secHighlights");
    ASSERT_TRUE(highlights);
    EXPECT_TRUE(highlights->isColumnHidden(2));
    dock.resize(620, 660);
    QCoreApplication::processEvents();
    EXPECT_FALSE(highlights->isColumnHidden(2));
    EXPECT_EQ(highlights->horizontalHeaderItem(2)->text(), "2025-09-27");
    EXPECT_EQ(highlights->horizontalHeaderItem(3)->text(), "2026-09-26");
    EXPECT_EQ(highlights->item(0, 2)->text(), "126.5M");
    EXPECT_EQ(highlights->item(0, 3)->text(), "151.25M");
    auto* open = dock.findChild<QPushButton*>("secComparePeriods");
    ASSERT_TRUE(open);
    open->click();
    auto* window = dock.findChild<QDialog*>("secStatements");
    ASSERT_TRUE(window);
    auto* table = window->findChild<QTableWidget*>("statementTable");
    auto* chart = window->findChild<QWidget*>("statementChart");
    auto* detail = window->findChild<QLabel*>("statementExact");
    auto* evidence = window->findChild<QPlainTextEdit*>("statementEvidence");
    ASSERT_TRUE(table && chart && detail && evidence);
    window->resize(815, 560);
    window->findChild<QPushButton*>("statementQuarterly")->click();
    QCoreApplication::processEvents();
    ASSERT_EQ(table->columnCount(), 8);
    ASSERT_GT(table->rowHeight(0), 0);
    EXPECT_EQ(table->viewport()->height() % table->rowHeight(0), 0);
    EXPECT_TRUE(window->findChild<QLabel*>("statementRowHelp")->isVisible());
    EXPECT_EQ(table->verticalHeaderItem(0)->data(Qt::UserRole).toString(), "USD");
    EXPECT_EQ(table->verticalHeaderItem(3)->data(Qt::UserRole).toString(), "USD/share");
    EXPECT_EQ(table->verticalHeaderItem(4)->data(Qt::UserRole).toString(), "shares");
    for (int col = 0; col < table->columnCount(); ++col) {
        for (int row = 0; row < table->rowCount(); ++row) {
            const auto text = table->item(row, col)->text();
            EXPECT_LE(table->fontMetrics().horizontalAdvance(text) + 8, table->columnWidth(col))
                << text.toStdString();
        }
    }
    EXPECT_EQ(table->currentColumn(), 7);
    EXPECT_TRUE(detail->text().contains("2026-09-26"));
    auto at = [&](int column) {
        return QPoint(table->viewport()->x() + table->columnViewportPosition(column) + table->columnWidth(column) / 2,
                      chart->height() / 2);
    };
    // Dispatch a local move because the offscreen platform need not move a
    // system cursor between overlapping top-level widgets.
    QMouseEvent move(QEvent::MouseMove, at(3), chart->mapToGlobal(at(3)), Qt::NoButton, {}, {});
    QApplication::sendEvent(chart, &move);
    EXPECT_EQ(table->currentColumn(), 3);
    EXPECT_TRUE(detail->text().contains("2025-09-27"));
    EXPECT_TRUE(detail->text().contains("Derived"));
    EXPECT_EQ(table->item(0, 3)->text(), "112.56M*");
    QTest::mouseClick(chart, Qt::LeftButton, {}, at(4));
    EXPECT_EQ(table->currentColumn(), 4);
    EXPECT_TRUE(detail->text().contains("Reported"));
    QTest::keyClick(table, Qt::Key_Down);
    EXPECT_EQ(table->currentRow(), 1);
    auto* header = table->verticalHeader();
    QTest::mouseClick(header->viewport(), Qt::LeftButton, {},
                      QPoint(35, header->sectionViewportPosition(2) + 5));
    EXPECT_EQ(table->currentRow(), 2);
    EXPECT_EQ(table->currentColumn(), 4);
    EXPECT_TRUE(window->findChild<QLabel*>("statementMetric")->text().contains("Net income"));
    table->setCurrentCell(3, 4);
    EXPECT_TRUE(detail->text().contains("USD/share"));
    table->setCurrentCell(4, 4);
    EXPECT_TRUE(detail->text().contains("shares"));
    EXPECT_FALSE(detail->text().contains("USD"));
    window->findChild<QPushButton*>("statementTab_cash")->click();
    table->setCurrentCell(1, 2);
    window->findChild<QPushButton*>("statementSources")->click();
    EXPECT_TRUE(evidence->isVisible() && evidence->isReadOnly());
    EXPECT_TRUE(evidence->toPlainText().contains("Operating cash flow minus capital expenditure"));
    EXPECT_TRUE(evidence->toPlainText().contains("0000000123-26-000019"));
    EXPECT_TRUE(evidence->toPlainText().contains("fixture quality note"));
    window->findChild<QPushButton*>("statementTab_income")->click();
    window->findChild<QPushButton*>("statementAnnual")->click();
    table->setCurrentCell(2, 2);
    EXPECT_FALSE(evidence->isVisible());
    if (QGuiApplication::platformName() == "offscreen") {
        QTest::keyClick(table, Qt::Key_C, Qt::ControlModifier);
        EXPECT_EQ(QApplication::clipboard()->text(), "-2300000");
        window->findChild<QPushButton*>("statementCopy")->click();
        const auto text = QApplication::clipboard()->text();
        EXPECT_TRUE(text.contains("Net income\tUSD\t1700000\t0\t-2300000\t—\t8400000\t10550000"));
        EXPECT_TRUE(text.contains("Diluted EPS\tUSD/shares"));
        EXPECT_TRUE(text.contains("2023-09-30\tReported"));
    }
    window->findChild<QPushButton*>("statementTab_latest")->click();
    auto* latest = window->findChild<QTableWidget*>("secLatestValues");
    ASSERT_EQ(latest->rowCount(), 1);
    EXPECT_EQ(latest->item(0, 1)->text(), "-321000");
    EXPECT_EQ(latest->item(0, 2)->text(), "2025-09-27");
    EXPECT_EQ(latest->item(0, 3)->text(), "Unknown");
    EXPECT_EQ(latest->item(0, 4)->text(), "10-K");
    EXPECT_EQ(provider.requests.size(), 1);
    dock.findChild<QPushButton*>("secFetchFilings")->click();
    EXPECT_TRUE(dock.findChild<QTableView*>("secFilings")->isVisible());
    EXPECT_TRUE(dock.findChild<QTableView*>("secTransactions")->isVisible());
    EXPECT_FALSE(dock.findChild<QDialog*>("secStatements"));
}
