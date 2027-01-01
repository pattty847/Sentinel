#include "ResearchFixture.hpp"
#include "widgets/SecFilingDock.hpp"
#include "widgets/SecFinancialOverview.hpp"
#include <QApplication>
#include <QClipboard>
#include <QDialog>
#include <QDir>
#include <QHeaderView>
#include <QJsonDocument>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTableWidget>
#include <QTest>
#include <algorithm>
#include <functional>
#include <gtest/gtest.h>
#include <utility>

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

using Points = std::function<QJsonArray(const QString& metric, const QJsonArray& points)>;
QJsonObject withPoints(QJsonObject body, const QString& cadence, const Points& change) {
    QJsonArray edited;
    for (const auto& entry : body["statements"].toArray()) {
        auto line = entry.toObject();
        line[cadence] = change(line["metric"].toString(), line[cadence].toArray());
        edited.append(line);
    }
    body["statements"] = edited;
    return body;
}

// Replaces the annual value of a metric at a date. A null value removes the observation.
QJsonObject withValue(const QJsonObject& body, const QString& metric, const QString& end, const QJsonValue& value) {
    return withPoints(body, "annual", [&](const QString& id, const QJsonArray& points) {
        QJsonArray result;
        for (const auto& entry : points) {
            auto point = entry.toObject();
            if (id == metric && point["periodEnd"].toString() == end) {
                if (value.isNull()) continue;
                point["value"] = value;
            }
            result.append(point);
        }
        return result;
    });
}

QJsonObject edgeFixture() {
    auto body = withValue(financialFixture(), "revenue", "2025-09-27", QJsonValue::Null);
    body = withValue(body, "net_income", "2026-09-26", QJsonValue::Null);
    body = withValue(body, "gross_profit", "2025-09-27", 0);
    body = withValue(body, "operating_income", "2026-09-26", -12600000);
    body = withValue(body, "capex", "2025-09-27", 0);
    return withValue(body, "capex", "2026-09-26", 0);
}

QJsonObject onePeriodFixture() {
    const auto last = [](const QString&, const QJsonArray& points) { return QJsonArray{points.last()}; };
    const auto none = [](const QString&, const QJsonArray&) { return QJsonArray{}; };
    return withPoints(withPoints(financialFixture(), "annual", last), "quarterly", none);
}

QJsonObject quarterlyFixture() {
    return withPoints(financialFixture(), "annual", [](const QString&, const QJsonArray&) { return QJsonArray{}; });
}

const QString totalResearch = "ResearchAndDevelopmentExpense";
const QString narrowerResearch = "ResearchAndDevelopmentExpenseExcludingAcquiredInProcessCost";
const QString excludesAcquired = "Excludes acquired in-process R&D cost";
const QString someExcludeAcquired = "Some sources exclude acquired in-process R&D cost";

// One source per concept, oldest first, as the provider lists them. A derived
// value selects its first input (the annual amount), a reported one its last filing.
QJsonObject researchPoint(const QString& end, int days, double value, const QStringList& concepts, bool derived = false) {
    const auto date = QDate::fromString(end, Qt::ISODate);
    QJsonArray sources;
    for (int i = 0; i < concepts.size(); ++i) {
        const auto accession = QString("0000000123-26-%1").arg(700 + i, 6, 10, QChar('0'));
        sources.append(QJsonObject{{"concept", concepts[i]}, {"taxonomy", "us-gaap"}, {"form", "10-K"},
            {"filed", date.addDays(30 + i).toString(Qt::ISODate)}, {"accessionNumber", accession},
            {"sourceUrl", "https://www.sec.gov/Archives/edgar/data/123/" + QString(accession).remove('-') + "/"}});
    }
    return {{"periodStart", date.addDays(-days).toString(Qt::ISODate)}, {"periodEnd", end},
        {"availableAt", date.addDays(30).toString(Qt::ISODate)}, {"unit", "USD"}, {"value", value},
        {"derived", derived}, {"reported", !derived}, {"sources", sources},
        {"derivation", derived ? QJsonValue("annual minus the three reported standalone quarters") : QJsonValue()},
        {"qualityFlags", derived ? QJsonArray{"derived_q4"} : QJsonArray{}},
        {"availabilitySource", sources.first()}, {"selectedSource", derived ? sources.first() : sources.last()}};
}

// The usual fixture with an R&D line after gross profit, where the helper puts it.
QJsonObject researchFixture() {
    const QJsonArray annual{
        researchPoint("2021-09-25", 364, 5000000, {totalResearch}),
        researchPoint("2022-09-24", 364, 6100000, {narrowerResearch}),
        researchPoint("2023-09-30", 364, 0, {totalResearch}),
        researchPoint("2025-09-27", 364, 8200000, {narrowerResearch}),
        researchPoint("2026-09-26", 364, 9400000, {totalResearch})};
    const QJsonArray quarterly{
        researchPoint("2025-06-28", 90, 2100000, {totalResearch}),
        researchPoint("2025-09-27", 90, 1900000,
                      {narrowerResearch, narrowerResearch, narrowerResearch, narrowerResearch}, true),
        researchPoint("2025-12-27", 90, 2300000, {narrowerResearch, totalResearch}),
        researchPoint("2026-09-26", 90, 2600000,
                      {totalResearch, narrowerResearch, narrowerResearch, narrowerResearch}, true)};
    auto body = financialFixture();
    QJsonArray lines;
    for (const auto& line : body["statements"].toArray()) {
        lines.append(line);
        if (line.toObject()["metric"].toString() == "gross_profit")
            lines.append(QJsonObject{{"metric", "rnd_expense"}, {"group", "income"}, {"label", "R&D expense"},
                                     {"unit", "USD"}, {"annual", annual}, {"quarterly", quarterly}});
    }
    body["statements"] = lines;
    return body;
}

// Keeps the R&D line in one cadence only.
QJsonObject withoutResearch(const QJsonObject& body, const QString& cadence) {
    return withPoints(body, cadence, [](const QString& id, const QJsonArray& points) {
        return id == "rnd_expense" ? QJsonArray{} : points;
    });
}

enum Column { Metric, Prior, Latest, Change };

struct Summary {
    explicit Summary(const QJsonObject& body, QSize size = {620, 660}) : dock(nullptr, &provider) {
        dock.resize(size);
        dock.show();
        dock.findChild<QPushButton*>("secFetchFinancials")->click();
        provider.reply(0, payload(body));
        QCoreApplication::processEvents();
        table = dock.findChild<QTableWidget*>("secHighlights");
    }
    int row(const QString& metric) const {
        for (int row = 0; row < table->rowCount(); ++row)
            if (table->item(row, Metric)->data(Qt::UserRole).toString() == metric) return row;
        return -1;
    }
    QString text(const QString& metric, int column) const {
        const auto* item = table->item(row(metric), column);
        return item ? item->text() : QStringLiteral("no cell");
    }
    QString tip(const QString& metric, int column) const {
        const auto* item = table->item(row(metric), column);
        return item ? item->toolTip() : QStringLiteral("no cell");
    }
    void resize(int width, int height) {
        dock.resize(width, height);
        QCoreApplication::processEvents();
    }

    FixtureProvider provider;
    SecFilingDock dock;
    QTableWidget* table = nullptr;
};

// The owner's 924 px dock, tall enough to show every row. A real macOS window cannot be taller
// than the screen, so Cocoa uses a height that a 1080p display can give exactly.
QSize ownerDock() {
    return {924, QGuiApplication::platformName() == "cocoa" ? 900 : 1020};
}

// Every shown word and number must fit its column, and the columns must fit beside the scrollbar.
void expectNothingClipped(const QTableWidget& table) {
    int total = 0;
    for (int column = 0; column < table.columnCount(); ++column) {
        if (table.isColumnHidden(column)) continue;
        const int width = table.columnWidth(column);
        total += width;
        const QFontMetrics headerMetrics(table.horizontalHeader()->font());
        for (const auto& line : table.horizontalHeaderItem(column)->text().split('\n'))
            EXPECT_LE(headerMetrics.horizontalAdvance(line) + 8, width) << line.toStdString();
        for (int row = 0; row < table.rowCount(); ++row) {
            const auto* item = table.item(row, column);
            ASSERT_TRUE(item);
            const QFontMetrics metrics(item->font().resolve(table.font()));
            EXPECT_LE(metrics.horizontalAdvance(item->text()) + 10, width) << item->text().toStdString();
        }
    }
    EXPECT_LE(total, table.viewport()->width());
    EXPECT_EQ(table.horizontalScrollBar()->maximum(), 0);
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

TEST(Financials, SummaryShowsSignedChangeBetweenTheTwoNamedDates) {
    Summary summary(financialFixture());
    auto* table = summary.table;
    ASSERT_TRUE(table);
    ASSERT_EQ(table->columnCount(), 4);
    EXPECT_EQ(table->horizontalHeaderItem(Metric)->text(), "Metric");
    ASSERT_EQ(table->horizontalHeaderItem(Prior)->text(), "Prior\n2025-09-27");
    EXPECT_EQ(table->horizontalHeaderItem(Latest)->text(), "Latest\n2026-09-26");
    EXPECT_TRUE(table->horizontalHeaderItem(Change)->text().startsWith("Change"));
    EXPECT_FALSE(table->horizontalHeader()->isHidden());
    for (int column = 0; column < 4; ++column) EXPECT_FALSE(table->isColumnHidden(column)) << column;

    EXPECT_EQ(summary.text("revenue", Prior), "126.5M");
    EXPECT_EQ(summary.text("revenue", Latest), "151.25M");
    EXPECT_EQ(summary.text("revenue", Change), "+24.75M");
    EXPECT_EQ(summary.text("operating_income", Change), "-800K");
    EXPECT_EQ(summary.text("diluted_shares", Change), "-60K");
    // Both free cash flow amounts are derived, so their difference is marked too.
    EXPECT_EQ(summary.text("fcf", Latest), "13.4M*");
    EXPECT_EQ(summary.text("fcf", Change), "+5.3M*");
    // 4.02 - 3.12 is 0.8999999999999999 in binary. The exact readout must not show that.
    EXPECT_EQ(summary.text("diluted_eps", Change), "+0.9");
    EXPECT_TRUE(summary.tip("diluted_eps", Change).contains("+0.9 USD/share"));
    EXPECT_TRUE(summary.tip("revenue", Change).contains("+24,750,000 USD"));
    EXPECT_TRUE(summary.tip("revenue", Prior).contains("2025-09-27 · 126,500,000 USD · Reported"));
    EXPECT_TRUE(summary.tip("fcf", Latest).contains("2026-09-26 · 13,400,000 USD · Derived"));
    EXPECT_TRUE(summary.tip("diluted_shares", Change).contains("-60,000 shares"));
    EXPECT_FALSE(summary.tip("diluted_shares", Change).contains("USD"));

    const auto weight = [&](int column) { return table->item(0, column)->font().weight(); };
    EXPECT_GT(weight(Latest), weight(Prior));
    EXPECT_GT(weight(Latest), weight(Change));
    // A rise in liabilities and a fall in income are not coloured as good or bad.
    EXPECT_EQ(table->item(summary.row("operating_income"), Change)->foreground(),
              table->item(summary.row("revenue"), Change)->foreground());
    EXPECT_EQ(summary.text("cash_equivalents", Metric), "Cash & equivalents");
    EXPECT_TRUE(summary.text("diluted_eps", Metric).contains("USD/share"));

    QStringList order;
    for (int row = 0; row < table->rowCount(); ++row) {
        order << table->item(row, Metric)->data(Qt::UserRole).toString();
        for (int column = 0; column < 4; ++column) {
            ASSERT_TRUE(table->item(row, column));
            EXPECT_FALSE(table->item(row, column)->data(Qt::AccessibleTextRole).toString().isEmpty());
            EXPECT_FALSE(table->item(row, column)->text().contains('%'));
        }
    }
    EXPECT_EQ(order, QStringList({"revenue", "cost_of_revenue", "gross_profit", "operating_income", "net_income",
        "diluted_eps", "basic_eps", "diluted_shares", "operating_cash_flow", "capex", "fcf", "dep_amort", "sbc",
        "cash_equivalents", "current_assets", "total_assets", "current_liabilities", "total_liabilities",
        "stockholders_equity"}));
}

TEST(Financials, SummaryNeverClipsValuesThroughAResizeRoundTrip) {
    Summary summary(financialFixture(), {340, 480});
    auto* table = summary.table;
    ASSERT_TRUE(table);
    ASSERT_TRUE(table->horizontalHeaderItem(Prior)->text().startsWith("Prior"));
    table->setCurrentCell(summary.row("fcf"), Latest);
    const QList<QSize> sizes{{340, 480}, {620, 660}, ownerDock(), {620, 660}, {340, 480}};
    for (const auto& size : sizes) {
        SCOPED_TRACE(size.width());
        summary.resize(size.width(), size.height());
        EXPECT_EQ(summary.dock.size(), size);
        if (size == ownerDock()) {
            EXPECT_EQ(table->verticalScrollBar()->maximum(), 0) << "every row fits";
        }
        EXPECT_FALSE(table->isColumnHidden(Latest));
        EXPECT_FALSE(table->isColumnHidden(Change));
        EXPECT_FALSE(table->horizontalHeader()->isHidden());
        if (size.width() == 340) {
            EXPECT_GT(table->verticalScrollBar()->maximum(), 0);
        } else {
            EXPECT_FALSE(table->isColumnHidden(Prior));
        }
        // With no Prior column, the Change header has to name the date it compares with.
        EXPECT_EQ(table->horizontalHeaderItem(Change)->text().contains("2025-09-27"), table->isColumnHidden(Prior));
        expectNothingClipped(*table);
        EXPECT_EQ(table->currentRow(), summary.row("fcf"));
    }
    // The prior amount stays available from the cells that remain in the narrow dock.
    for (int column : {int(Metric), int(Latest), int(Change)}) {
        EXPECT_TRUE(summary.tip("revenue", column).contains("2025-09-27 · 126,500,000 USD")) << column;
        EXPECT_TRUE(table->item(0, column)->data(Qt::AccessibleTextRole).toString().contains("126,500,000 USD")) << column;
    }

    // Change is given up before a number is clipped, and returns with the room.
    table->setCurrentCell(summary.row("fcf"), Change);
    table->setFixedWidth(240);
    QCoreApplication::processEvents();
    EXPECT_TRUE(table->isColumnHidden(Prior));
    EXPECT_TRUE(table->isColumnHidden(Change));
    EXPECT_FALSE(table->isColumnHidden(Latest));
    expectNothingClipped(*table);
    EXPECT_EQ(table->currentRow(), summary.row("fcf"));
    EXPECT_FALSE(table->isColumnHidden(table->currentColumn()));
    table->setMinimumWidth(0);
    table->setMaximumWidth(QWIDGETSIZE_MAX);
    summary.resize(620, 660);
    for (int column = 0; column < 4; ++column) EXPECT_FALSE(table->isColumnHidden(column)) << column;
    expectNothingClipped(*table);
}

// No row may be cut by the top or bottom edge of the table's visible area.
void expectWholeRows(const QTableWidget& table) {
    const int height = table.viewport()->height();
    const int top = table.rowAt(0), bottom = table.rowAt(height - 1);
    ASSERT_GE(top, 0);
    EXPECT_EQ(table.rowViewportPosition(top), 0);
    if (bottom >= 0) {
        EXPECT_EQ(table.rowViewportPosition(bottom) + table.rowHeight(bottom), height);
    }
}

TEST(Financials, SummaryShowsWholeRowsThroughResizesAndScrolling) {
    for (const auto& body : {financialFixture(), quarterlyFixture()}) {
        Summary summary(body, {340, 480});
        auto* table = summary.table;
        ASSERT_TRUE(table);
        const auto* legend = [&]() -> const QLabel* {
            for (const auto* label : summary.dock.findChildren<QLabel*>())
                if (label->text().contains("* derived")) return label;
            return nullptr;
        }();
        ASSERT_TRUE(legend);
        const int last = table->rowCount() - 1;
        const int row = table->rowHeight(0);
        EXPECT_EQ(row, 27);
        table->setCurrentCell(2, Latest);
        // The first state is the dock as it opens. The odd heights leave different spare pixels.
        const QList<QSize> sizes{{340, 480}, {620, 660}, ownerDock(), {340, 480}, {340, 487}, {340, 495}, {340, 480}};
        for (const auto& size : sizes) {
            SCOPED_TRACE(testing::Message() << size.width() << "x" << size.height());
            if (summary.dock.size() != size) summary.resize(size.width(), size.height());
            EXPECT_EQ(summary.dock.size(), size);
            if (size == ownerDock()) {
                EXPECT_EQ(table->verticalScrollBar()->maximum(), 0) << "every row fits";
            }
            expectWholeRows(*table);
            // Less than one row is given up, so another row would not have fitted.
            const int gap = legend->mapTo(&summary.dock, QPoint()).y()
                - table->mapTo(&summary.dock, QPoint(0, table->height())).y();
            EXPECT_GE(gap, 0);
            EXPECT_LT(gap, row + 6);

            table->scrollToBottom();
            QCoreApplication::processEvents();
            expectWholeRows(*table);
            EXPECT_GE(table->rowViewportPosition(last), 0);
            EXPECT_LE(table->rowViewportPosition(last) + row, table->viewport()->height());
            table->scrollToTop();
            QCoreApplication::processEvents();
            EXPECT_EQ(table->rowViewportPosition(0), 0);
            expectWholeRows(*table);
            EXPECT_EQ(table->currentRow(), 2);
        }
        ASSERT_GT(table->verticalScrollBar()->maximum(), 0);
        EXPECT_FALSE(table->verticalScrollBar()->isHidden());

        // The keyboard reaches the last row, which stays whole when the dock grows and shrinks.
        table->setFocus();
        while (table->currentRow() < last) {
            const int before = table->currentRow();
            QTest::keyClick(table, Qt::Key_Down);
            ASSERT_EQ(table->currentRow(), before + 1);
            expectWholeRows(*table);
        }
        EXPECT_EQ(table->rowViewportPosition(last) + row, table->viewport()->height());
        summary.resize(620, 660);
        expectWholeRows(*table);
        summary.resize(340, 480);
        expectWholeRows(*table);
        EXPECT_EQ(table->currentRow(), last);
    }
}

TEST(Financials, SummaryKeepsMissingZeroAndLossDistinct) {
    Summary summary(edgeFixture());
    ASSERT_TRUE(summary.table);
    ASSERT_TRUE(summary.table->horizontalHeaderItem(Prior)->text().startsWith("Prior"));
    // Revenue has a 2024 value, but no older value may stand in for the missing 2025 one.
    EXPECT_EQ(summary.text("revenue", Prior), "—");
    EXPECT_EQ(summary.text("revenue", Latest), "151.25M");
    EXPECT_EQ(summary.text("revenue", Change), "—");
    EXPECT_TRUE(summary.tip("revenue", Prior).contains("2025-09-27 · Unavailable"));
    EXPECT_TRUE(summary.tip("revenue", Change).contains("unavailable", Qt::CaseInsensitive));
    EXPECT_FALSE(summary.tip("revenue", Change).contains("2024"));
    EXPECT_EQ(summary.text("net_income", Prior), "8.4M");
    EXPECT_EQ(summary.text("net_income", Latest), "—");
    EXPECT_EQ(summary.text("net_income", Change), "—");
    EXPECT_EQ(summary.text("gross_profit", Prior), "0");
    EXPECT_EQ(summary.text("gross_profit", Change), "+63.15M");
    EXPECT_EQ(summary.text("capex", Latest), "0");
    EXPECT_EQ(summary.text("capex", Change), "0");
    EXPECT_EQ(summary.text("operating_income", Latest), "-12.6M");
    EXPECT_EQ(summary.text("operating_income", Change), "-26M");
    EXPECT_NE(summary.table->item(summary.row("operating_income"), Latest)->foreground(),
              summary.table->item(summary.row("cost_of_revenue"), Latest)->foreground());
    expectNothingClipped(*summary.table);
}

TEST(Financials, SummaryChangeIsNeverInfinite) {
    auto body = withValue(financialFixture(), "revenue", "2025-09-27", -1.7e308);
    body = withValue(body, "revenue", "2026-09-26", 1.7e308);
    QString error;
    const auto report = secFinancials::decode(body, error);
    ASSERT_TRUE(report) << error.toStdString();
    secFinancials::Overview view(*report);
    auto* table = view.findChild<QTableWidget*>("secHighlights");
    ASSERT_TRUE(table && table->item(0, Change));
    EXPECT_EQ(table->item(0, Change)->text(), "—");
    EXPECT_FALSE(table->item(0, Change)->toolTip().contains("inf "));
}

TEST(Financials, SummaryWithOnePeriodOrOnlyQuartersReadsSensibly) {
    {
        Summary single(onePeriodFixture(), {924, 700});
        ASSERT_TRUE(single.table);
        EXPECT_EQ(single.table->horizontalHeaderItem(Latest)->text(), "Latest\n2026-09-26");
        EXPECT_TRUE(single.table->isColumnHidden(Prior));
        EXPECT_TRUE(single.table->isColumnHidden(Change));
        EXPECT_FALSE(single.table->isColumnHidden(Latest));
        EXPECT_EQ(single.text("revenue", Latest), "151.25M");
        for (int column : {int(Metric), int(Latest)})
            EXPECT_FALSE(single.tip("revenue", column).contains("Prior")) << column;
        single.resize(340, 480);
        expectNothingClipped(*single.table);
    }
    Summary quarters(quarterlyFixture());
    ASSERT_TRUE(quarters.table);
    EXPECT_TRUE(quarters.table->accessibleName().contains("Quarterly · 2026-09-26"));
    ASSERT_EQ(quarters.table->horizontalHeaderItem(Prior)->text(), "Prior\n2026-06-27");
    EXPECT_EQ(quarters.table->horizontalHeaderItem(Latest)->text(), "Latest\n2026-09-26");
    EXPECT_EQ(quarters.text("revenue", Change), "+12M");
    EXPECT_EQ(quarters.text("net_income", Latest), "0");
    EXPECT_EQ(quarters.text("net_income", Change), "-1.7M");
}

TEST(Financials, SummaryOpensTheComparisonForTheSelectedMetric) {
    Summary summary(financialFixture(), {340, 480});
    auto* table = summary.table;
    ASSERT_TRUE(table);
    EXPECT_EQ(table->currentRow(), 0);
    table->setFocus();
    QTest::keyClick(table, Qt::Key_Down);
    EXPECT_EQ(table->currentRow(), 1);
    const auto metric = table->item(1, Metric)->data(Qt::UserRole).toString();
    EXPECT_EQ(metric, "cost_of_revenue");
    summary.dock.findChild<QPushButton*>("secComparePeriods")->click();
    auto* window = summary.dock.findChild<QDialog*>("secStatements");
    ASSERT_TRUE(window && window->isVisible());
    auto* title = window->findChild<QLabel*>("statementMetric");
    ASSERT_TRUE(title);
    EXPECT_TRUE(title->text().contains("Cost of revenue"));

    auto* equity = table->item(summary.row("stockholders_equity"), Latest);
    ASSERT_TRUE(equity);
    table->scrollToItem(equity);
    // For a widget, QTest::mouseDClick sends only the double-click event. An item view treats
    // that as a first press unless the same item was already pressed, so send the whole sequence.
    const auto target = table->visualItemRect(equity).center();
    QTest::mouseClick(table->viewport(), Qt::LeftButton, {}, target);
    EXPECT_EQ(table->currentRow(), equity->row());
    EXPECT_TRUE(title->text().contains("Cost of revenue")) << "one click only selects";
    QTest::mouseDClick(table->viewport(), Qt::LeftButton, {}, target);
    QTest::mouseRelease(table->viewport(), Qt::LeftButton, {}, target);
    EXPECT_EQ(table->currentRow(), equity->row());
    EXPECT_TRUE(title->text().contains("Equity"));
    EXPECT_EQ(summary.provider.requests.size(), 1);
}

TEST(Financials, SummaryReturnAndEnterOpenTheSelectedMetricOnce) {
    Summary summary(financialFixture(), {340, 480});
    auto* table = summary.table;
    ASSERT_TRUE(table);
    QSignalSpy activations(table, &QTableWidget::cellActivated);
    table->setFocus();
    QTest::keyClick(table, Qt::Key_Down);
    EXPECT_EQ(table->currentRow(), 1);
    EXPECT_FALSE(summary.dock.findChild<QDialog*>("secStatements")) << "arrows only select";

    QTest::keyClick(table, Qt::Key_Return);
    auto* window = summary.dock.findChild<QDialog*>("secStatements");
    ASSERT_TRUE(window && window->isVisible());
    auto* title = window->findChild<QLabel*>("statementMetric");
    ASSERT_TRUE(title);
    EXPECT_TRUE(title->text().contains("Cost of revenue"));
    EXPECT_EQ(activations.count(), 1);

    // The summary keeps working after the comparison is closed, here with the keypad.
    window->close();
    ASSERT_FALSE(window->isVisible());
    table->setFocus();
    QTest::keyClick(table, Qt::Key_Down);
    EXPECT_EQ(table->currentRow(), 2);
    EXPECT_FALSE(window->isVisible());
    QTest::keyClick(table, Qt::Key_Enter, Qt::KeypadModifier);
    EXPECT_TRUE(window->isVisible());
    EXPECT_TRUE(title->text().contains("Gross profit"));
    EXPECT_EQ(activations.count(), 2);

    // The same row opens again, and an open comparison follows a new choice.
    window->close();
    table->setFocus();
    QTest::keyClick(table, Qt::Key_Return);
    EXPECT_TRUE(window->isVisible());
    EXPECT_TRUE(title->text().contains("Gross profit"));
    EXPECT_EQ(activations.count(), 3);
    QTest::keyClick(table, Qt::Key_Down);
    EXPECT_TRUE(title->text().contains("Gross profit"));
    QTest::keyClick(table, Qt::Key_Return);
    EXPECT_TRUE(title->text().contains("Operating income"));
    EXPECT_EQ(activations.count(), 4);
#ifdef Q_OS_MACOS
    // Return with a command modifier is left to other shortcuts. Elsewhere Qt itself activates it.
    QTest::keyClick(table, Qt::Key_Return, Qt::ControlModifier);
    EXPECT_EQ(activations.count(), 4);
#endif
    EXPECT_EQ(summary.dock.findChildren<QDialog*>("secStatements").size(), 1);
    EXPECT_EQ(summary.provider.requests.size(), 1);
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

// The comparison window, opened from the summary's R&D row, or its first row without one.
struct ResearchComparison {
    explicit ResearchComparison(const QJsonObject& body) : summary(body) {
        summary.table->setCurrentCell(std::max(0, summary.row("rnd_expense")), Latest);
        summary.dock.findChild<QPushButton*>("secComparePeriods")->click();
        window = summary.dock.findChild<QDialog*>("secStatements");
        table = window->findChild<QTableWidget*>("statementTable");
        QCoreApplication::processEvents();
    }
    int row() const {
        for (int row = 0; row < table->rowCount(); ++row)
            if (table->verticalHeaderItem(row)->text() == "R&D expense") return row;
        return -1;
    }
    void quarterly() {
        window->findChild<QPushButton*>("statementQuarterly")->click();
        QCoreApplication::processEvents();
    }
    // Selects an R&D cell and returns the readout above the chart.
    QString detail(int column) {
        table->setCurrentCell(row(), column);
        return window->findChild<QLabel*>("statementExact")->text();
    }
    QString tip(int column) const { return table->item(row(), column)->toolTip(); }
    QString sources() const { return window->findChild<QPlainTextEdit*>("statementEvidence")->toPlainText(); }

    Summary summary;
    QDialog* window = nullptr;
    QTableWidget* table = nullptr;
};

TEST(Financials, ResearchExpenseFollowsGrossProfitInTheSummary) {
    Summary summary(researchFixture());
    ASSERT_TRUE(summary.table);
    const int row = summary.row("rnd_expense");
    ASSERT_GE(row, 0);
    EXPECT_EQ(row, summary.row("gross_profit") + 1);
    EXPECT_EQ(row, summary.row("operating_income") - 1);
    EXPECT_EQ(summary.text("rnd_expense", Metric), "R&D expense");
    EXPECT_EQ(summary.text("rnd_expense", Prior), "8.2M");
    EXPECT_EQ(summary.text("rnd_expense", Latest), "9.4M");
    EXPECT_EQ(summary.text("rnd_expense", Change), "+1.2M");
    // Only the prior amount is the narrower one. The change has to name it, as it compares the two.
    EXPECT_TRUE(summary.tip("rnd_expense", Prior).endsWith(excludesAcquired));
    EXPECT_TRUE(summary.tip("rnd_expense", Latest).section('\n', 0, 0).endsWith("Reported"));
    EXPECT_TRUE(summary.tip("rnd_expense", Change).contains(excludesAcquired));
    EXPECT_FALSE(summary.tip("gross_profit", Prior).contains("acquired"));
    expectNothingClipped(*summary.table);
    summary.resize(340, 480);
    expectNothingClipped(*summary.table);
}

TEST(Financials, ResearchExpenseShowsOnlyInCadencesThatReportIt) {
    {
        ResearchComparison both(researchFixture());
        ASSERT_GT(both.row(), 0);
        EXPECT_EQ(both.table->verticalHeaderItem(both.row() - 1)->text(), "Gross profit");
        EXPECT_EQ(both.table->currentRow(), both.row());
        both.quarterly();
        ASSERT_GT(both.row(), 0);
        EXPECT_EQ(both.table->verticalHeaderItem(both.row() - 1)->text(), "Gross profit");
        EXPECT_EQ(both.table->currentRow(), both.row()) << "the metric stays selected";
    }
    {
        ResearchComparison annual(withoutResearch(researchFixture(), "quarterly"));
        EXPECT_GT(annual.row(), 0);
        annual.quarterly();
        EXPECT_EQ(annual.row(), -1);
        EXPECT_EQ(annual.summary.provider.requests.size(), 1);
    }
    ResearchComparison quarterly(withoutResearch(researchFixture(), "annual"));
    EXPECT_EQ(quarterly.summary.row("rnd_expense"), -1);
    EXPECT_EQ(quarterly.row(), -1);
    quarterly.quarterly();
    EXPECT_GT(quarterly.row(), 0);
}

TEST(Financials, ResearchExpenseNamesTheNarrowerConceptWhereverItIsUsed) {
    ResearchComparison view(researchFixture());
    ASSERT_GT(view.row(), 0);
    EXPECT_TRUE(view.detail(1).contains(excludesAcquired));
    EXPECT_TRUE(view.tip(1).contains(excludesAcquired));
    EXPECT_TRUE(view.sources().contains("Reported\n" + excludesAcquired));
    EXPECT_TRUE(view.sources().contains("us-gaap." + narrowerResearch));
    EXPECT_TRUE(view.sources().contains("https://www.sec.gov/Archives/edgar/data/123/"));
    EXPECT_FALSE(view.detail(0).contains("acquired"));
    EXPECT_FALSE(view.tip(0).contains("acquired"));
    EXPECT_TRUE(view.sources().contains("us-gaap." + totalResearch));
    EXPECT_FALSE(view.sources().contains("acquired in-process"));

    view.quarterly();
    ASSERT_GT(view.row(), 0);
    ASSERT_EQ(view.table->columnCount(), 8);
    // A derived quarter whose inputs are all narrower.
    EXPECT_TRUE(view.detail(3).contains(excludesAcquired));
    EXPECT_TRUE(view.sources().contains(excludesAcquired));
    // The narrower filing came first, but a later one gives the same amount under the usual concept.
    EXPECT_FALSE(view.detail(4).contains("acquired"));
    EXPECT_FALSE(view.tip(4).contains("acquired"));
    EXPECT_EQ(view.sources().count(excludesAcquired), 1);
    EXPECT_GT(view.sources().indexOf(excludesAcquired), view.sources().indexOf("First available"));
    EXPECT_LT(view.sources().indexOf(excludesAcquired), view.sources().indexOf("Selected evidence"));
    // The usual annual amount less three narrower quarters.
    EXPECT_TRUE(view.detail(7).contains("Derived"));
    EXPECT_TRUE(view.detail(7).contains(someExcludeAcquired));
    EXPECT_TRUE(view.tip(7).contains(someExcludeAcquired));
    EXPECT_TRUE(view.sources().contains(someExcludeAcquired));
    EXPECT_EQ(view.sources().count(excludesAcquired), 3) << "one mark per narrower filing";

    // The longest readout wraps in the smallest window. The table still ends on a whole row.
    view.window->resize(view.window->minimumSize());
    QCoreApplication::processEvents();
    EXPECT_EQ(view.table->viewport()->height() % view.table->rowHeight(0), 0);
}

TEST(Financials, ResearchExpenseKeepsGapsZerosChartNavigationAndRawCopy) {
    ResearchComparison view(researchFixture());
    const int row = view.row();
    ASSERT_GT(row, 0);
    EXPECT_EQ(view.table->item(row, 2)->text(), "0");
    EXPECT_EQ(view.table->item(row, 3)->text(), "—");
    EXPECT_TRUE(view.detail(2).contains("0 USD"));
    EXPECT_TRUE(view.detail(2).contains("Reported"));
    EXPECT_TRUE(view.detail(3).contains("Unavailable"));
    EXPECT_TRUE(view.sources().contains("No observation is available for this period."));

    auto* chart = view.window->findChild<QWidget*>("statementChart");
    ASSERT_TRUE(chart);
    EXPECT_EQ(chart->accessibleName(), "R&D expense in USD by period end");
    const int x = view.table->viewport()->x() + view.table->columnViewportPosition(4) + view.table->columnWidth(4) / 2;
    QTest::mouseClick(chart, Qt::LeftButton, {}, QPoint(x, chart->height() / 2));
    EXPECT_EQ(view.table->currentRow(), row);
    EXPECT_EQ(view.table->currentColumn(), 4);
    EXPECT_TRUE(view.window->findChild<QLabel*>("statementExact")->text().contains("8,200,000 USD"));

    if (QGuiApplication::platformName() == "offscreen") {
        QTest::keyClick(view.table, Qt::Key_C, Qt::ControlModifier);
        EXPECT_EQ(QApplication::clipboard()->text(), "8200000");
        view.window->findChild<QPushButton*>("statementCopy")->click();
        const auto text = QApplication::clipboard()->text();
        EXPECT_TRUE(text.contains("R&D expense\tUSD\t5000000\t6100000\t0\t—\t8200000\t9400000"));
        EXPECT_TRUE(text.contains("R&D expense\t2025-09-27\tReported\t2025-10-27"));
    }
    view.quarterly();
    EXPECT_EQ(view.table->item(view.row(), 7)->text(), "2.6M*");
    EXPECT_EQ(view.summary.provider.requests.size(), 1);
}

TEST(Financials, RejectsResearchExpenseInAnotherUnit) {
    QString error;
    ASSERT_TRUE(secFinancials::decode(researchFixture(), error)) << error.toStdString();
    const auto foreign = withPoints(researchFixture(), "annual", [](const QString& id, QJsonArray points) {
        if (id != "rnd_expense") return points;
        auto point = points[0].toObject();
        point["unit"] = "EUR";
        points[0] = point;
        return points;
    });
    EXPECT_FALSE(secFinancials::decode(foreign, error));
    EXPECT_TRUE(error.contains("invalid"));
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
    dock.resize(924, 1020);
    ASSERT_TRUE(capture(dock, "overview-owner-width"));
    const QList<std::pair<QString, QJsonObject>> states{
        {"edges", edgeFixture()}, {"one-period", onePeriodFixture()}, {"quarterly", quarterlyFixture()}};
    for (const auto& [name, body] : states) {
        Summary summary(body, {340, 480});
        ASSERT_TRUE(capture(summary.dock, "overview-" + name + "-narrow"));
        summary.resize(620, 660);
        ASSERT_TRUE(capture(summary.dock, "overview-" + name + "-wide"));
    }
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
